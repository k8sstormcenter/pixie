/*
 * Copyright 2018- The Pixie Authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"io"
	"io/fs"
	"math/big"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"testing/fstest"
	"time"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

type authority struct {
	cert *x509.Certificate
	key  *ecdsa.PrivateKey
	pem  []byte
}

func newAuthority(t *testing.T) *authority {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)
	tmpl := &x509.Certificate{
		SerialNumber:          big.NewInt(1),
		Subject:               pkix.Name{CommonName: "test-ca"},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(time.Hour),
		IsCA:                  true,
		KeyUsage:              x509.KeyUsageCertSign,
		BasicConstraintsValid: true,
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, tmpl, &key.PublicKey, key)
	require.NoError(t, err)
	cert, err := x509.ParseCertificate(der)
	require.NoError(t, err)
	return &authority{cert: cert, key: key, pem: pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})}
}

func (a *authority) issue(t *testing.T, commonName string) ([]byte, []byte) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	require.NoError(t, err)
	tmpl := &x509.Certificate{
		SerialNumber: big.NewInt(time.Now().UnixNano()),
		Subject:      pkix.Name{CommonName: commonName},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth, x509.ExtKeyUsageServerAuth},
		IPAddresses:  []net.IP{net.ParseIP("127.0.0.1")},
	}
	der, err := x509.CreateCertificate(rand.Reader, tmpl, a.cert, &key.PublicKey, a.key)
	require.NoError(t, err)
	keyDER, err := x509.MarshalECPrivateKey(key)
	require.NoError(t, err)
	return pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}),
		pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})
}

type request struct {
	commonName string
	query      string
	database   string
	user       string
	certAuth   string
	password   bool
	body       string
}

type fakeClickHouse struct {
	server   *httptest.Server
	requests []request
	status   int
	header   http.Header
}

func newFakeClickHouse(t *testing.T, ca *authority) *fakeClickHouse {
	f := &fakeClickHouse{status: http.StatusOK}
	f.server = httptest.NewUnstartedServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		body, err := io.ReadAll(r.Body)
		assert.NoError(t, err)
		_, _, password := r.BasicAuth()
		f.requests = append(f.requests, request{
			commonName: r.TLS.PeerCertificates[0].Subject.CommonName,
			query:      r.URL.Query().Get("query"),
			database:   r.URL.Query().Get("database"),
			user:       r.Header.Get("X-ClickHouse-User"),
			certAuth:   r.Header.Get("X-ClickHouse-SSL-Certificate-Auth"),
			password:   password || r.Header.Get("X-ClickHouse-Key") != "",
			body:       string(body),
		})
		for k, v := range f.header {
			w.Header()[k] = v
		}
		w.WriteHeader(f.status)
		_, _ = w.Write([]byte("Code: 60. DB::Exception: Table default.rows does not exist"))
	}))
	certPEM, keyPEM := ca.issue(t, "clickhouse")
	cert, err := tls.X509KeyPair(certPEM, keyPEM)
	require.NoError(t, err)
	clients := x509.NewCertPool()
	clients.AddCert(ca.cert)
	f.server.TLS = &tls.Config{
		Certificates: []tls.Certificate{cert},
		ClientAuth:   tls.RequireAndVerifyClientCert,
		ClientCAs:    clients,
		MinVersion:   tls.VersionTLS12,
	}
	f.server.StartTLS()
	t.Cleanup(f.server.Close)
	return f
}

type settings map[string]string

func (s settings) get(name string) string { return s[name] }

func writeClient(t *testing.T, ca *authority, dir string, commonName string) {
	certPEM, keyPEM := ca.issue(t, commonName)
	require.NoError(t, os.WriteFile(filepath.Join(dir, "tls.crt"), certPEM, 0o600))
	require.NoError(t, os.WriteFile(filepath.Join(dir, "tls.key"), keyPEM, 0o600))
}

func newSettings(t *testing.T, ca *authority, endpoint string) settings {
	dir := t.TempDir()
	writeClient(t, ca, dir, "writer")
	require.NoError(t, os.WriteFile(filepath.Join(dir, "ca.crt"), ca.pem, 0o600))
	return settings{
		"CLICKHOUSE_ENDPOINT":      endpoint,
		"CLICKHOUSE_DATABASE":      "default",
		"CLICKHOUSE_USER":          "adaptive_export",
		"CLICKHOUSE_TLS_CERT_FILE": filepath.Join(dir, "tls.crt"),
		"CLICKHOUSE_TLS_KEY_FILE":  filepath.Join(dir, "tls.key"),
		"CLICKHOUSE_TLS_CA_FILE":   filepath.Join(dir, "ca.crt"),
	}
}

func TestInsertLogsInWithTheClientCertificate(t *testing.T) {
	ca := newAuthority(t)
	f := newFakeClickHouse(t, ca)
	ch, err := newClickHouse(newSettings(t, ca, f.server.URL).get)
	require.NoError(t, err)

	rows := "{\"node\":\"node-1\",\"count\":18446744073709551615}\n{\"node\":\"node-2\",\"count\":2}\n"
	require.NoError(t, ch.insert(context.Background(), "rows", []byte(rows)))

	require.Len(t, f.requests, 1)
	got := f.requests[0]
	assert.Equal(t, "writer", got.commonName)
	assert.Equal(t, "INSERT INTO default.rows SETTINGS async_insert=0 FORMAT JSONEachRow", got.query)
	assert.Equal(t, "adaptive_export", got.user)
	assert.Equal(t, "on", got.certAuth)
	assert.False(t, got.password)
	assert.Equal(t, rows, got.body)
}

func TestInsertReadsARenewedCertificate(t *testing.T) {
	ca := newAuthority(t)
	f := newFakeClickHouse(t, ca)
	s := newSettings(t, ca, f.server.URL)
	ch, err := newClickHouse(s.get)
	require.NoError(t, err)
	require.NoError(t, ch.insert(context.Background(), "rows", []byte("{}\n")))

	writeClient(t, ca, filepath.Dir(s["CLICKHOUSE_TLS_CERT_FILE"]), "renewed")
	ch.client.CloseIdleConnections()
	require.NoError(t, ch.insert(context.Background(), "rows", []byte("{}\n")))

	require.Len(t, f.requests, 2)
	assert.Equal(t, "writer", f.requests[0].commonName)
	assert.Equal(t, "renewed", f.requests[1].commonName)
}

func TestInsertRefusesATableThatIsNotAnIdentifier(t *testing.T) {
	ca := newAuthority(t)
	f := newFakeClickHouse(t, ca)
	ch, err := newClickHouse(newSettings(t, ca, f.server.URL).get)
	require.NoError(t, err)

	for _, table := range []string{"", "rows; DROP TABLE rows", "other.rows", "`rows`", "rows FORMAT CSV", "1rows"} {
		assert.ErrorIs(t, ch.insert(context.Background(), table, []byte("{}\n")), errNotAnIdentifier, table)
	}
	assert.Empty(t, f.requests)
}

func TestInsertReportsWhatClickHouseRefuses(t *testing.T) {
	tests := []struct {
		name   string
		status int
		header http.Header
	}{
		{name: "error status", status: http.StatusNotFound},
		{name: "exception header on a 200", status: http.StatusOK, header: http.Header{"X-Clickhouse-Exception-Code": {"60"}}},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			ca := newAuthority(t)
			f := newFakeClickHouse(t, ca)
			f.status, f.header = tc.status, tc.header
			ch, err := newClickHouse(newSettings(t, ca, f.server.URL).get)
			require.NoError(t, err)

			err = ch.insert(context.Background(), "rows", []byte("{}\n"))
			require.Error(t, err)
			assert.NotErrorIs(t, err, errNotAnIdentifier)
			assert.Contains(t, err.Error(), "does not exist")
		})
	}
}

func TestPrepareAppliesEverySchemaFileInNameOrder(t *testing.T) {
	ca := newAuthority(t)
	f := newFakeClickHouse(t, ca)
	ch, err := newClickHouse(newSettings(t, ca, f.server.URL).get)
	require.NoError(t, err)
	schema := fstest.MapFS{
		"20_second.sql": {Data: []byte("CREATE TABLE IF NOT EXISTS second (a UInt8) ENGINE = Memory")},
		"10_first.sql":  {Data: []byte("CREATE TABLE IF NOT EXISTS first (a UInt8) ENGINE = Memory")},
		"notes.txt":     {Data: []byte("not a statement")},
	}

	require.NoError(t, ch.prepare(context.Background(), schema))

	require.Len(t, f.requests, 2)
	assert.Equal(t, "CREATE TABLE IF NOT EXISTS first (a UInt8) ENGINE = Memory", f.requests[0].body)
	assert.Equal(t, "CREATE TABLE IF NOT EXISTS second (a UInt8) ENGINE = Memory", f.requests[1].body)
	for _, got := range f.requests {
		assert.Equal(t, "default", got.database)
		assert.Equal(t, "", got.query)
		assert.Equal(t, "writer", got.commonName)
		assert.Equal(t, "adaptive_export", got.user)
		assert.Equal(t, "on", got.certAuth)
		assert.False(t, got.password)
	}
}

func TestPrepareNamesTheFileClickHouseRefuses(t *testing.T) {
	ca := newAuthority(t)
	f := newFakeClickHouse(t, ca)
	f.status = http.StatusInternalServerError
	ch, err := newClickHouse(newSettings(t, ca, f.server.URL).get)
	require.NoError(t, err)
	schema := fstest.MapFS{
		"10_first.sql":  {Data: []byte("CREATE")},
		"20_second.sql": {Data: []byte("CREATE")},
	}

	err = ch.prepare(context.Background(), schema)
	require.Error(t, err)
	assert.Contains(t, err.Error(), "10_first.sql")
	assert.Len(t, f.requests, 1)
}

func TestShippedSchemaCreatesTheAlertTableAndTheBasicPixieTables(t *testing.T) {
	ca := newAuthority(t)
	f := newFakeClickHouse(t, ca)
	ch, err := newClickHouse(newSettings(t, ca, f.server.URL).get)
	require.NoError(t, err)

	schema, err := fs.Sub(shipped, schemaDir)
	require.NoError(t, err)
	require.NoError(t, ch.prepare(context.Background(), schema))

	var tables []string
	for _, got := range f.requests {
		statement := strings.Fields(got.body)
		require.Greater(t, len(statement), 6)
		assert.Equal(t, []string{"CREATE", "TABLE", "IF", "NOT", "EXISTS"}, statement[:5])
		assert.NotContains(t, statement[5], ".")
		assert.NotContains(t, got.body, ";")
		tables = append(tables, statement[5])
	}
	assert.Equal(t, []string{"conn_stats", "dns_events", "http_events", "sample_alerts"}, tables)
}

func TestNewClickHouseRefusesAnInsecureSetup(t *testing.T) {
	ca := newAuthority(t)
	other := newAuthority(t)
	f := newFakeClickHouse(t, ca)
	missing := filepath.Join(t.TempDir(), "missing")
	tests := []struct {
		name    string
		setting string
		value   string
	}{
		{name: "endpoint without TLS", setting: "CLICKHOUSE_ENDPOINT", value: "http://clickhouse:8123"},
		{name: "no endpoint", setting: "CLICKHOUSE_ENDPOINT", value: ""},
		{name: "no user", setting: "CLICKHOUSE_USER", value: ""},
		{name: "no database", setting: "CLICKHOUSE_DATABASE", value: ""},
		{name: "database that is not an identifier", setting: "CLICKHOUSE_DATABASE", value: "a.b"},
		{name: "no certificate", setting: "CLICKHOUSE_TLS_CERT_FILE", value: missing},
		{name: "no key", setting: "CLICKHOUSE_TLS_KEY_FILE", value: missing},
		{name: "no authority", setting: "CLICKHOUSE_TLS_CA_FILE", value: missing},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			s := newSettings(t, ca, f.server.URL)
			s[tc.setting] = tc.value
			_, err := newClickHouse(s.get)
			assert.Error(t, err)
		})
	}

	t.Run("server of another authority", func(t *testing.T) {
		s := newSettings(t, ca, f.server.URL)
		require.NoError(t, os.WriteFile(s["CLICKHOUSE_TLS_CA_FILE"], other.pem, 0o600))
		ch, err := newClickHouse(s.get)
		require.NoError(t, err)
		assert.Error(t, ch.insert(context.Background(), "rows", []byte("{}\n")))
		assert.Empty(t, f.requests)
	})
}
