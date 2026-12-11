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
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

const testRules = `{"rules": [
	{"table": "alerts"},
	{"alerts": ["R0001"], "table": "http_events", "window": "5m", "every": "1m",
	 "script": "{{.Namespace}}/{{.Pod}} {{.From}} {{.To}} {{.Lookback}}"}
]}`

func rulesAt(t *testing.T, content string, at *time.Time) *rules {
	k, err := parseRules([]byte(content))
	require.NoError(t, err)
	k.now = func() time.Time { return *at }
	return k
}

func TestShippedRulesAreReadable(t *testing.T) {
	k, err := loadRules(filepath.Join("..", "..", "..", "..", "k8s", "aedx", "rules.json"))
	require.NoError(t, err)
	now := time.Date(2026, 12, 11, 8, 0, 0, 0, time.UTC)
	k.now = func() time.Time { return now }

	tables := map[string][]string{}
	for _, id := range []string{"R0001", "R0005", "R0011", "R0002"} {
		for _, x := range k.decide(alert{Rule: id, Namespace: "demo", Pod: "web-1", Time: now.UnixNano()}) {
			tables[id] = append(tables[id], x.Table)
			if x.PxL != "" {
				assert.Contains(t, x.PxL, "px.DataFrame(table='"+x.Table+"', start_time='-301s')")
				assert.Contains(t, x.PxL, "df = df[df.pod == 'demo/web-1']")
				assert.NotContains(t, x.PxL, "{{")
			}
		}
	}
	assert.Equal(t, map[string][]string{
		"R0001": {"sample_alerts", "http_events"},
		"R0005": {"sample_alerts", "dns_events"},
		"R0011": {"sample_alerts", "conn_stats"},
		"R0002": {"sample_alerts"},
	}, tables)
}

func TestShippedScriptsNameTheColumnsOfTheirTables(t *testing.T) {
	content, err := os.ReadFile(filepath.Join("..", "..", "..", "..", "k8s", "aedx", "rules.json"))
	require.NoError(t, err)
	var file struct {
		Rules []rule `json:"rules"`
	}
	require.NoError(t, json.Unmarshal(content, &file))
	for _, r := range file.Rules {
		if r.Script == "" {
			continue
		}
		schema, err := os.ReadFile(filepath.Join("..", "adaptive_export", "schema", r.Table+".sql"))
		require.NoError(t, err)
		selected := r.Script[strings.LastIndex(r.Script, "df[[")+4 : strings.LastIndex(r.Script, "]]")]
		for _, column := range strings.Split(selected, ",") {
			column = strings.Trim(strings.TrimSpace(column), "'")
			assert.Contains(t, string(schema), "\n    "+column+" ", "%s.%s", r.Table, column)
		}
	}
}

func TestRulesWindowIsAroundTheAlertNotAroundNow(t *testing.T) {
	now := time.Date(2026, 12, 11, 8, 0, 0, 0, time.UTC)
	k := rulesAt(t, testRules, &now)

	live := now.Add(-2 * time.Second).UnixNano()
	got := k.decide(alert{Rule: "R0001", Namespace: "demo", Pod: "web-1", Time: live})
	require.Len(t, got, 2)
	assert.Equal(t, export{Table: "alerts"}, got[0])
	assert.Equal(t, "demo/web-1 "+itoa(live-int64(5*time.Minute))+" "+itoa(now.UnixNano())+" 303", got[1].PxL)

	old := now.Add(-30 * time.Minute).UnixNano()
	got = k.decide(alert{Rule: "R0001", Namespace: "demo", Pod: "web-2", Time: old})
	require.Len(t, got, 2)
	assert.Equal(t, "demo/web-2 "+itoa(old-int64(5*time.Minute))+" "+itoa(old+int64(5*time.Minute))+" 2101", got[1].PxL)

	got = k.decide(alert{Rule: "R0001", Namespace: "demo", Pod: "web-3", Time: now.Add(-3 * time.Hour).UnixNano()})
	assert.Equal(t, []export{{Table: "alerts"}}, got)
}

func itoa(v int64) string {
	b, _ := json.Marshal(v)
	return string(b)
}

func TestRulesAskOncePerPodAndIntervalAndThenCoverTheGap(t *testing.T) {
	now := time.Date(2026, 12, 11, 8, 0, 0, 0, time.UTC)
	k := rulesAt(t, strings.Replace(testRules, `"window": "5m"`, `"window": "10s"`, 1), &now)
	fire := func(pod string) []export {
		return k.decide(alert{Rule: "R0001", Namespace: "demo", Pod: pod, Time: now.UnixNano()})
	}

	first := fire("web-1")
	require.Len(t, first, 2)
	assert.Len(t, fire("web-1"), 2, "a query that was not settled is asked again")
	k.settle(first[1])
	covered := now.UnixNano()

	now = now.Add(20 * time.Second)
	assert.Equal(t, []export{{Table: "alerts"}}, fire("web-1"))
	assert.Len(t, fire("web-2"), 2, "another pod is not held back")

	now = now.Add(50 * time.Second)
	next := fire("web-1")
	require.Len(t, next, 2)
	assert.Equal(t, "demo/web-1 "+itoa(covered)+" "+itoa(now.UnixNano())+" 71", next[1].PxL)
}

func TestRulesAskNothingForAPodTheyCannotName(t *testing.T) {
	now := time.Now()
	k := rulesAt(t, testRules, &now)
	for _, a := range []alert{
		{Rule: "R0001"},
		{Rule: "R0001", Namespace: "demo"},
		{Rule: "R0001", Namespace: "demo", Pod: "web'\nimport os"},
		{Rule: "R0001", Namespace: "de mo", Pod: "web-1"},
	} {
		assert.Equal(t, []export{{Table: "alerts"}}, k.decide(a))
	}
}

func TestParseRulesRefusesWhatItCannotRun(t *testing.T) {
	for name, content := range map[string]string{
		"not JSON":             `rules:`,
		"no rules":             `{"rules": []}`,
		"unknown field":        `{"rules": [{"table": "alerts", "pxl": "import px"}]}`,
		"table":                `{"rules": [{"table": "a.b"}]}`,
		"window":               `{"rules": [{"table": "t", "script": "x", "window": "soon"}]}`,
		"window too long":      `{"rules": [{"table": "t", "script": "x", "window": "2h"}]}`,
		"every":                `{"rules": [{"table": "t", "script": "x", "every": "-1m"}]}`,
		"window without query": `{"rules": [{"table": "t", "window": "5m"}]}`,
		"script syntax":        `{"rules": [{"table": "t", "script": "{{.Pod"}]}`,
		"script value":         `{"rules": [{"table": "t", "script": "{{.Node}}"}]}`,
	} {
		_, err := parseRules([]byte(content))
		assert.Error(t, err, name)
	}
}

func TestHandleSettlesOnlyWhatWasWritten(t *testing.T) {
	now := time.Date(2026, 12, 11, 8, 0, 0, 0, time.UTC)
	k := rulesAt(t, testRules, &now)
	a := alert{Rule: "R0001", Namespace: "demo", Pod: "web-1", Time: now.UnixNano(), Row: []byte(`{}`)}

	assert.Error(t, handle(context.Background(), k, &fakePEM{err: assert.AnError}, &fakeWriter{}, a))
	p := &fakePEM{}
	require.NoError(t, handle(context.Background(), k, p, &fakeWriter{}, a))
	assert.Len(t, p.queries, 1)
	require.NoError(t, handle(context.Background(), k, p, &fakeWriter{}, a))
	assert.Len(t, p.queries, 1)
}
