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
	"time"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

func TestCustomExportRuleScenarios(t *testing.T) {
	t.Run("multi-alert rule and fan-out to custom table", func(t *testing.T) {
		now := time.Date(2026, 12, 14, 9, 0, 0, 0, time.UTC)
		k := rulesAt(t, `{"rules": [
			{"table": "sample_alerts"},
			{"alerts": ["R0001", "R0002"], "table": "http_events", "window": "5m", "every": "1m",
			 "script": "http {{.Namespace}}/{{.Pod}} {{.From}}..{{.To}}"},
			{"alerts": ["R0001"], "table": "pgsql_events", "window": "2m", "every": "30s",
			 "script": "pgsql {{.Namespace}}/{{.Pod}} -{{.Lookback}}s"}
		]}`, &now)

		p := &fakePEM{rows: map[string][]byte{
			"http payments/api-1 " + itoa(now.Add(-5*time.Minute).UnixNano()) + ".." + itoa(now.UnixNano()): []byte("{\"req_path\":\"/pay\"}\n"),
			"pgsql payments/api-1 -121s": []byte("{\"req\":\"SELECT 1\"}\n"),
		}}
		w := &fakeWriter{}

		// R0001 fans out to sample_alerts, http_events, and custom table pgsql_events.
		require.NoError(t, handle(context.Background(), k, p, w, alert{
			Rule: "R0001", Namespace: "payments", Pod: "api-1", Time: now.UnixNano(), Row: []byte(`{"rule_id":"R0001"}`),
		}))
		assert.Equal(t, []written{
			{table: "sample_alerts", rows: "{\"rule_id\":\"R0001\"}\n"},
			{table: "http_events", rows: "{\"req_path\":\"/pay\"}\n"},
			{table: "pgsql_events", rows: "{\"req\":\"SELECT 1\"}\n"},
		}, w.written)

		// Unrelated alert R0099 only hits the catch-all sample_alerts rule.
		w.written = nil
		require.NoError(t, handle(context.Background(), k, p, w, alert{
			Rule: "R0099", Namespace: "payments", Pod: "api-1", Time: now.UnixNano(), Row: []byte(`{"rule_id":"R0099"}`),
		}))
		assert.Equal(t, []written{
			{table: "sample_alerts", rows: "{\"rule_id\":\"R0099\"}\n"},
		}, w.written)
	})

	t.Run("catch-all PxL rule runs for every alert ID", func(t *testing.T) {
		now := time.Date(2026, 12, 14, 9, 0, 0, 0, time.UTC)
		k := rulesAt(t, `{"rules": [
			{"table": "sample_alerts"},
			{"table": "tls_events", "window": "1m", "every": "30s",
			 "script": "tls {{.Namespace}}/{{.Pod}}"}
		]}`, &now)

		p := &fakePEM{rows: map[string][]byte{
			"tls default/worker-1": []byte("{\"tls_version\":\"TLS 1.3\"}\n"),
		}}
		w := &fakeWriter{}

		require.NoError(t, handle(context.Background(), k, p, w, alert{
			Rule: "R0042", Namespace: "default", Pod: "worker-1", Time: now.UnixNano(), Row: []byte(`{"rule_id":"R0042"}`),
		}))
		assert.Equal(t, []written{
			{table: "sample_alerts", rows: "{\"rule_id\":\"R0042\"}\n"},
			{table: "tls_events", rows: "{\"tls_version\":\"TLS 1.3\"}\n"},
		}, w.written)
	})

	t.Run("two rules on the same alert throttle independently", func(t *testing.T) {
		now := time.Date(2026, 12, 14, 9, 0, 0, 0, time.UTC)
		k := rulesAt(t, `{"rules": [
			{"alerts": ["R0001"], "table": "http_errors", "window": "1m", "every": "10s", "script": "http {{.Pod}}"},
			{"alerts": ["R0001"], "table": "conn_stats", "window": "5m", "every": "5m", "script": "conn {{.Pod}}"}
		]}`, &now)

		p := &fakePEM{rows: map[string][]byte{
			"http web-1": []byte("{\"resp_status\":500}\n"),
			"conn web-1": []byte("{\"bytes_sent\":42}\n"),
		}}
		w := &fakeWriter{}

		// First alert triggers both rules.
		require.NoError(t, handle(context.Background(), k, p, w, alert{Rule: "R0001", Namespace: "demo", Pod: "web-1", Time: now.UnixNano()}))
		assert.Len(t, w.written, 2)

		// 15s later: http_errors (every 10s) fires again, conn_stats (every 5m) is throttled.
		now = now.Add(15 * time.Second)
		w.written = nil
		require.NoError(t, handle(context.Background(), k, p, w, alert{Rule: "R0001", Namespace: "demo", Pod: "web-1", Time: now.UnixNano()}))
		assert.Equal(t, []written{
			{table: "http_errors", rows: "{\"resp_status\":500}\n"},
		}, w.written)
	})

	t.Run("custom rule writes over HTTP with bearer token to adaptive-export", func(t *testing.T) {
		now := time.Date(2026, 12, 14, 9, 0, 0, 0, time.UTC)
		k := rulesAt(t, `{"rules": [
			{"alerts": ["R0001"], "table": "custom_http_errors", "window": "1m", "every": "1m",
			 "script": "filtered {{.Namespace}}/{{.Pod}}"}
		]}`, &now)

		tokenFile := filepath.Join(t.TempDir(), "token")
		require.NoError(t, os.WriteFile(tokenFile, []byte("test-rows-token\n"), 0o600))

		var gotTable, gotAuth, gotBody string
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			gotTable = r.URL.Query().Get("table")
			gotAuth = r.Header.Get("Authorization")
			body, _ := io.ReadAll(r.Body)
			gotBody = string(body)
			w.WriteHeader(http.StatusNoContent)
		}))
		defer srv.Close()

		p := &fakePEM{rows: map[string][]byte{
			"filtered demo/web-1": []byte("{\"resp_status\":503,\"req_path\":\"/admin\"}\n"),
		}}
		e := &adaptiveExport{client: srv.Client(), url: srv.URL + "/rows", tokenFile: tokenFile}

		require.NoError(t, handle(context.Background(), k, p, e, alert{
			Rule: "R0001", Namespace: "demo", Pod: "web-1", Time: now.UnixNano(),
		}))
		assert.Equal(t, "custom_http_errors", gotTable)
		assert.Equal(t, "Bearer test-rows-token", gotAuth)
		assert.Equal(t, "{\"resp_status\":503,\"req_path\":\"/admin\"}\n", gotBody)
	})
}
