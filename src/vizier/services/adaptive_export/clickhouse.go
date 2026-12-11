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
	"crypto/tls"
	"crypto/x509"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"time"
)

const (
	defaultCertFile  = "/etc/ch-client/tls.crt"
	defaultKeyFile   = "/etc/ch-client/tls.key"
	defaultCAFile    = "/etc/ch-client/ca.crt"
	defaultSchemaDir = "/etc/adaptive-export/schema"
)

var (
	identifier         = regexp.MustCompile(`^[A-Za-z_][A-Za-z0-9_]*$`)
	errNotAnIdentifier = errors.New("not an identifier")
)

type clickHouse struct {
	client   *http.Client
	endpoint string
	database string
	user     string
}

func newClickHouse(getenv func(string) string) (*clickHouse, error) {
	endpoint, err := url.Parse(getenv("CLICKHOUSE_ENDPOINT"))
	if err != nil || endpoint.Scheme != "https" || endpoint.Host == "" {
		return nil, errors.New("CLICKHOUSE_ENDPOINT must be an https URL")
	}
	database := getenv("CLICKHOUSE_DATABASE")
	if !identifier.MatchString(database) {
		return nil, fmt.Errorf("CLICKHOUSE_DATABASE %q: %w", database, errNotAnIdentifier)
	}
	user := getenv("CLICKHOUSE_USER")
	if user == "" {
		return nil, errors.New("CLICKHOUSE_USER must name the certificate user")
	}
	certFile := orDefault(getenv("CLICKHOUSE_TLS_CERT_FILE"), defaultCertFile)
	keyFile := orDefault(getenv("CLICKHOUSE_TLS_KEY_FILE"), defaultKeyFile)
	if _, err := tls.LoadX509KeyPair(certFile, keyFile); err != nil {
		return nil, fmt.Errorf("client certificate: %w", err)
	}
	ca, err := os.ReadFile(orDefault(getenv("CLICKHOUSE_TLS_CA_FILE"), defaultCAFile))
	if err != nil {
		return nil, fmt.Errorf("certificate authority: %w", err)
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(ca) {
		return nil, errors.New("certificate authority: no certificate in the file")
	}
	transport := http.DefaultTransport.(*http.Transport).Clone()
	transport.TLSClientConfig = &tls.Config{
		MinVersion: tls.VersionTLS12,
		RootCAs:    roots,
		GetClientCertificate: func(*tls.CertificateRequestInfo) (*tls.Certificate, error) {
			cert, err := tls.LoadX509KeyPair(certFile, keyFile)
			return &cert, err
		},
	}
	return &clickHouse{
		client:   &http.Client{Timeout: 30 * time.Second, Transport: transport},
		endpoint: endpoint.Scheme + "://" + endpoint.Host,
		database: database,
		user:     user,
	}, nil
}

func orDefault(value string, fallback string) string {
	if value == "" {
		return fallback
	}
	return value
}

func (c *clickHouse) insert(ctx context.Context, table string, rows []byte) error {
	if !identifier.MatchString(table) {
		return fmt.Errorf("table %q: %w", table, errNotAnIdentifier)
	}
	query := fmt.Sprintf("INSERT INTO %s.%s SETTINGS async_insert=0 FORMAT JSONEachRow", c.database, table)
	return c.post(ctx, url.Values{"query": {query}}, rows)
}

func (c *clickHouse) prepare(ctx context.Context, dir string) error {
	files, err := filepath.Glob(filepath.Join(dir, "*.sql"))
	if err != nil {
		return err
	}
	for _, file := range files {
		statement, err := os.ReadFile(file)
		if err != nil {
			return err
		}
		if err := c.post(ctx, url.Values{"database": {c.database}}, statement); err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(file), err)
		}
	}
	return nil
}

func (c *clickHouse) post(ctx context.Context, params url.Values, body []byte) error {
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, c.endpoint+"/?"+params.Encode(), bytes.NewReader(body))
	if err != nil {
		return err
	}
	req.Header.Set("X-ClickHouse-User", c.user)
	req.Header.Set("X-ClickHouse-SSL-Certificate-Auth", "on")
	resp, err := c.client.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK || resp.Header.Get("X-ClickHouse-Exception-Code") != "" {
		reason, _ := io.ReadAll(io.LimitReader(resp.Body, 512))
		return fmt.Errorf("clickhouse answered %s: %s", resp.Status, bytes.TrimSpace(reason))
	}
	_, err = io.Copy(io.Discard, resp.Body)
	return err
}
