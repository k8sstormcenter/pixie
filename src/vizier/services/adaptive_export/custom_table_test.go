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
	"bytes"
	"context"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
	"testing/fstest"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func TestCustomTableWriteThroughHandlerToCertClickHouse(t *testing.T) {
	ca := newAuthority(t)
	fakeCH := newFakeClickHouse(t, ca)
	defer fakeCH.server.Close()

	certDir := t.TempDir()
	certPEM, keyPEM := ca.issue(t, "adaptive_export")
	require.NoError(t, os.WriteFile(filepath.Join(certDir, "tls.crt"), certPEM, 0o600))
	require.NoError(t, os.WriteFile(filepath.Join(certDir, "tls.key"), keyPEM, 0o600))
	require.NoError(t, os.WriteFile(filepath.Join(certDir, "ca.crt"), ca.pem, 0o600))

	env := map[string]string{
		"CLICKHOUSE_ENDPOINT":      fakeCH.server.URL,
		"CLICKHOUSE_DATABASE":      "forensic_db",
		"CLICKHOUSE_USER":          "adaptive_export",
		"CLICKHOUSE_TLS_CERT_FILE": filepath.Join(certDir, "tls.crt"),
		"CLICKHOUSE_TLS_KEY_FILE":  filepath.Join(certDir, "tls.key"),
		"CLICKHOUSE_TLS_CA_FILE":   filepath.Join(certDir, "ca.crt"),
	}
	ch, err := newClickHouse(func(k string) string { return env[k] })
	require.NoError(t, err)

	// Prepare a user-defined table DDL, then POST rows through /rows?table=<custom>.
	customSchema := fstest.MapFS{
		"custom_http_errors.sql": {Data: []byte("CREATE TABLE IF NOT EXISTS custom_http_errors (req_path String, resp_status Int64) ENGINE = MergeTree ORDER BY req_path")},
	}
	require.NoError(t, ch.prepare(context.Background(), customSchema))

	tokenFile := filepath.Join(t.TempDir(), "token")
	require.NoError(t, os.WriteFile(tokenFile, []byte("rows-secret\n"), 0o600))
	apiSrv := httptest.NewServer(newHandler(ch, tokenFile))
	defer apiSrv.Close()

	payload := "{\"req_path\":\"/admin\",\"resp_status\":403}\n"
	req, err := http.NewRequest(http.MethodPost, apiSrv.URL+"/rows?table=custom_http_errors", bytes.NewReader([]byte(payload)))
	require.NoError(t, err)
	req.Header.Set("Authorization", "Bearer rows-secret")
	resp, err := apiSrv.Client().Do(req)
	require.NoError(t, err)
	defer resp.Body.Close()

	assert.Equal(t, http.StatusNoContent, resp.StatusCode)
	require.Len(t, fakeCH.requests, 2)
	assert.Equal(t, "adaptive_export", fakeCH.requests[0].commonName)
	assert.Equal(t, "on", fakeCH.requests[0].certAuth)
	assert.False(t, fakeCH.requests[0].password)
	assert.Contains(t, fakeCH.requests[0].body, "CREATE TABLE IF NOT EXISTS custom_http_errors")

	assert.Equal(t, "adaptive_export", fakeCH.requests[1].commonName)
	assert.Equal(t, "INSERT INTO forensic_db.custom_http_errors SETTINGS async_insert=0 FORMAT JSONEachRow", fakeCH.requests[1].query)
	assert.Equal(t, payload, fakeCH.requests[1].body)
}
