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
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func testToken(t *testing.T) string {
	path := filepath.Join(t.TempDir(), "token")
	require.NoError(t, os.WriteFile(path, []byte("secret\n"), 0o600))
	return path
}

func TestWrite(t *testing.T) {
	var method, table, body, sent string
	s := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		b, err := io.ReadAll(r.Body)
		assert.NoError(t, err)
		method, table, body, sent = r.Method, r.URL.Query().Get("table"), string(b), r.Header.Get("Authorization")
		w.WriteHeader(http.StatusNoContent)
	}))
	defer s.Close()

	e := &adaptiveExport{client: s.Client(), url: s.URL + "/rows", tokenFile: testToken(t)}
	require.NoError(t, e.write(context.Background(), "http events", []byte("{\"latency\":1}\n")))
	assert.Equal(t, http.MethodPost, method)
	assert.Equal(t, "http events", table)
	assert.Equal(t, "{\"latency\":1}\n", body)
	assert.Equal(t, "Bearer secret", sent)
}

func TestWriteNeedsItsToken(t *testing.T) {
	e := &adaptiveExport{client: http.DefaultClient, url: "http://127.0.0.1:1/rows", tokenFile: filepath.Join(t.TempDir(), "absent")}
	err := e.write(context.Background(), "alerts", []byte("{}\n"))
	require.Error(t, err)
	assert.NotErrorIs(t, err, errUnreachable)
}

func TestWriteReportsARefusal(t *testing.T) {
	s := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusBadGateway)
	}))
	defer s.Close()

	e := &adaptiveExport{client: s.Client(), url: s.URL + "/rows", tokenFile: testToken(t)}
	err := e.write(context.Background(), "alerts", []byte("{}\n"))
	require.Error(t, err)
	assert.NotErrorIs(t, err, errUnreachable)
}

func TestWriteReportsAnUnreachableExport(t *testing.T) {
	s := httptest.NewServer(http.NotFoundHandler())
	s.Close()

	e := &adaptiveExport{client: s.Client(), url: s.URL + "/rows", tokenFile: testToken(t)}
	assert.ErrorIs(t, e.write(context.Background(), "alerts", []byte("{}\n")), errUnreachable)
}
