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
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

type fakeStore struct {
	err   error
	calls int
	table string
	rows  []byte
}

func (f *fakeStore) insert(_ context.Context, table string, rows []byte) error {
	f.calls++
	f.table, f.rows = table, rows
	return f.err
}

func TestHandler(t *testing.T) {
	rows := []byte("{\"node\":\"node-1\"}\n")
	tests := []struct {
		name      string
		method    string
		path      string
		body      []byte
		storeErr  error
		want      int
		wantCalls int
	}{
		{name: "rows are written", method: http.MethodPost, path: "/rows?table=events", body: rows, want: http.StatusNoContent, wantCalls: 1},
		{name: "rows cannot be read", method: http.MethodGet, path: "/rows?table=events", want: http.StatusMethodNotAllowed},
		{name: "table is not an identifier", method: http.MethodPost, path: "/rows?table=a.b", body: rows, storeErr: fmt.Errorf("table: %w", errNotAnIdentifier), want: http.StatusBadRequest, wantCalls: 1},
		{name: "store refuses", method: http.MethodPost, path: "/rows?table=events", body: rows, storeErr: errors.New("clickhouse answered 500"), want: http.StatusBadGateway, wantCalls: 1},
		{name: "rows over the limit", method: http.MethodPost, path: "/rows?table=events", body: bytes.Repeat([]byte("a"), maxRowsBytes+1), want: http.StatusRequestEntityTooLarge},
		{name: "healthz", method: http.MethodGet, path: "/healthz", want: http.StatusOK},
		{name: "unknown path", method: http.MethodGet, path: "/other", want: http.StatusNotFound},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			store := &fakeStore{err: tc.storeErr}
			s := httptest.NewServer(newHandler(store))
			defer s.Close()
			req, err := http.NewRequest(tc.method, s.URL+tc.path, bytes.NewReader(tc.body))
			require.NoError(t, err)
			resp, err := s.Client().Do(req)
			require.NoError(t, err)
			defer resp.Body.Close()
			assert.Equal(t, tc.want, resp.StatusCode)
			assert.Equal(t, tc.wantCalls, store.calls)
			if tc.want == http.StatusNoContent {
				assert.Equal(t, "events", store.table)
				assert.Equal(t, tc.body, store.rows)
			}
		})
	}
}
