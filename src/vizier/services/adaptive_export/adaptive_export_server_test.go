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
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"testing"
	"time"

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

func TestHandlerRefusesEveryTokenWhenItsOwnIsMissing(t *testing.T) {
	store := &fakeStore{}
	s := httptest.NewServer(newHandler(store, filepath.Join(t.TempDir(), "absent")))
	defer s.Close()
	req, err := http.NewRequest(http.MethodPost, s.URL+"/rows?table=events", bytes.NewReader([]byte("{}\n")))
	require.NoError(t, err)
	req.Header.Set("Authorization", "Bearer ")
	resp, err := s.Client().Do(req)
	require.NoError(t, err)
	defer resp.Body.Close()
	assert.Equal(t, http.StatusUnauthorized, resp.StatusCode)
	assert.Zero(t, store.calls)
}

func TestHandler(t *testing.T) {
	rows := []byte("{\"node\":\"node-1\"}\n")
	tests := []struct {
		name      string
		method    string
		path      string
		body      []byte
		token     string
		storeErr  error
		want      int
		wantCalls int
	}{
		{name: "rows are written", method: http.MethodPost, path: "/rows?table=events", body: rows, want: http.StatusNoContent, wantCalls: 1},
		{name: "no token", method: http.MethodPost, path: "/rows?table=events", body: rows, token: "none", want: http.StatusUnauthorized},
		{name: "another token", method: http.MethodPost, path: "/rows?table=events", body: rows, token: "Bearer other", want: http.StatusUnauthorized},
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
			tokenFile := filepath.Join(t.TempDir(), "token")
			require.NoError(t, os.WriteFile(tokenFile, []byte("secret\n"), 0o600))
			s := httptest.NewServer(newHandler(store, tokenFile))
			defer s.Close()
			req, err := http.NewRequest(tc.method, s.URL+tc.path, bytes.NewReader(tc.body))
			require.NoError(t, err)
			switch tc.token {
			case "":
				req.Header.Set("Authorization", "Bearer secret")
			case "none":
			default:
				req.Header.Set("Authorization", tc.token)
			}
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

func TestApplyUntilTriesAgainAfterAFailure(t *testing.T) {
	calls := 0
	err := applyUntil(context.Background(), time.Millisecond, func(context.Context) error {
		calls++
		if calls < 3 {
			return errors.New("lookup clickhouse: no such host")
		}
		return nil
	})
	require.NoError(t, err)
	assert.Equal(t, 3, calls)
}

func TestApplyUntilEndsWithTheLastErrorWhenItsTimeIsUp(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Millisecond)
	defer cancel()
	refused := errors.New("clickhouse answered 403 Forbidden")
	calls := 0
	err := applyUntil(ctx, time.Millisecond, func(context.Context) error {
		calls++
		return refused
	})
	assert.ErrorIs(t, err, refused)
	assert.Greater(t, calls, 1)
}

func TestTheStartupProbeAllowsTheSchemaItsTime(t *testing.T) {
	manifest, err := os.ReadFile(filepath.Join("..", "..", "..", "..", "k8s", "aedx", "adaptive_export.yaml"))
	require.NoError(t, err)
	probe := regexp.MustCompile(`(?s)startupProbe:.*?periodSeconds: (\d+)\n\s+failureThreshold: (\d+)\n`).FindSubmatch(manifest)
	require.Len(t, probe, 3, "the export has a startup probe with a period and a failure threshold")
	period, err := strconv.Atoi(string(probe[1]))
	require.NoError(t, err)
	failures, err := strconv.Atoi(string(probe[2]))
	require.NoError(t, err)
	assert.Greater(t, time.Duration(period*failures)*time.Second, prepareTimeout+preparePause)
}
