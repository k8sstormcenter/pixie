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
	"errors"
	"fmt"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"
)

type fakeEngine map[string][]export

func (f fakeEngine) decide(a alert) []export {
	return f[a.Rule]
}

func TestSampleRuleExportsEveryAlert(t *testing.T) {
	assert.Equal(t, []export{{Table: "sample_alerts"}}, sampleRule{}.decide(alert{Rule: "R0002", Namespace: "demo", Pod: "web-1"}))
	assert.Equal(t, []export{{Table: "sample_alerts"}}, sampleRule{}.decide(alert{}))
}

func TestSampleRuleAsksThePEMForTheHTTPTrafficOfThePodWithAnUnexpectedProcess(t *testing.T) {
	got := sampleRule{}.decide(alert{Rule: "R0001", Namespace: "demo", Pod: "web-1"})
	require.Len(t, got, 2)
	assert.Equal(t, export{Table: "sample_alerts"}, got[0])
	assert.Equal(t, "http_events", got[1].Table)
	assert.Contains(t, got[1].PxL, "px.DataFrame(table='http_events', start_time='-5m')")
	assert.Contains(t, got[1].PxL, "df = df[df.pod == 'demo/web-1']")
	assert.NotContains(t, got[1].PxL, "%")
}

func TestSampleRuleAsksNothingForAPodItCannotName(t *testing.T) {
	for _, a := range []alert{
		{Rule: "R0001"},
		{Rule: "R0001", Namespace: "demo"},
		{Rule: "R0001", Namespace: "demo", Pod: "web'\nimport os"},
		{Rule: "R0001", Namespace: "de mo", Pod: "web-1"},
	} {
		assert.Equal(t, []export{{Table: "sample_alerts"}}, sampleRule{}.decide(a))
	}
}

func TestSampleRuleWritesTheAlertAndTheQueriedRows(t *testing.T) {
	requests := "{\"req_path\":\"/\"}\n"
	a := alert{Rule: "R0001", Namespace: "demo", Pod: "web-1", Row: []byte(`{"seq":2}`)}
	query := sampleRule{}.decide(a)[1].PxL
	p := &fakePEM{rows: map[string][]byte{query: []byte(requests)}}
	w := &fakeWriter{}
	require.NoError(t, handle(context.Background(), sampleRule{}, p, w, alert{Rule: "R0002", Row: []byte(`{"seq":1}`)}))
	assert.Empty(t, p.queries)
	require.NoError(t, handle(context.Background(), sampleRule{}, p, w, a))
	assert.Equal(t, []string{query}, p.queries)
	assert.Equal(t, []written{
		{table: "sample_alerts", rows: "{\"seq\":1}\n"},
		{table: "sample_alerts", rows: "{\"seq\":2}\n"},
		{table: "http_events", rows: requests},
	}, w.written)
}

type fakePEM struct {
	rows    map[string][]byte
	err     error
	queries []string
}

func (f *fakePEM) query(_ context.Context, pxl string) ([]byte, error) {
	f.queries = append(f.queries, pxl)
	return f.rows[pxl], f.err
}

type written struct {
	table string
	rows  string
}

type fakeWriter struct {
	err     map[string]error
	written []written
}

func (f *fakeWriter) write(_ context.Context, table string, rows []byte) error {
	if err := f.err[table]; err != nil {
		return err
	}
	f.written = append(f.written, written{table: table, rows: string(rows)})
	return nil
}

func TestHandle(t *testing.T) {
	a := alert{Rule: "R0001", Row: []byte(`{"rule_id":"R0001"}`)}
	k := fakeEngine{
		"R0001": {{Table: "alerts"}, {Table: "http_events", PxL: "http"}, {Table: "dns_events", PxL: "dns"}},
	}
	httpRows := "{\"latency\":1}\n{\"latency\":2}\n"

	t.Run("the alert and the rows its rule asks for are written", func(t *testing.T) {
		p := &fakePEM{rows: map[string][]byte{"http": []byte(httpRows)}}
		w := &fakeWriter{}
		require.NoError(t, handle(context.Background(), k, p, w, a))
		assert.Equal(t, []string{"http", "dns"}, p.queries)
		assert.Equal(t, []written{{table: "alerts", rows: "{\"rule_id\":\"R0001\"}\n"}, {table: "http_events", rows: httpRows}}, w.written)
	})

	t.Run("an alert no rule names is dropped", func(t *testing.T) {
		p := &fakePEM{}
		w := &fakeWriter{}
		require.NoError(t, handle(context.Background(), k, p, w, alert{Rule: "R0002", Row: []byte(`{}`)}))
		assert.Empty(t, p.queries)
		assert.Empty(t, w.written)
	})

	t.Run("one failing export does not stop the others", func(t *testing.T) {
		p := &fakePEM{rows: map[string][]byte{"http": []byte(httpRows)}}
		w := &fakeWriter{err: map[string]error{"alerts": errors.New("refused")}}
		assert.Error(t, handle(context.Background(), k, p, w, a))
		assert.Equal(t, []written{{table: "http_events", rows: httpRows}}, w.written)
	})

	t.Run("a failing query is reported and nothing is written for it", func(t *testing.T) {
		p := &fakePEM{err: errors.New("unreachable")}
		w := &fakeWriter{}
		assert.Error(t, handle(context.Background(), k, p, w, a))
		assert.Equal(t, []written{{table: "alerts", rows: "{\"rule_id\":\"R0001\"}\n"}}, w.written)
	})
}

func TestDeliverHoldsTheAlertOnlyWhileTheExportIsUnreachable(t *testing.T) {
	a := alert{Rule: "R0001", Row: []byte(`{}`)}
	k := fakeEngine{"R0001": {{Table: "alerts"}, {Table: "http_events", PxL: "http"}}}

	unreachable := &fakeWriter{err: map[string]error{"alerts": fmt.Errorf("%w: refused", errUnreachable)}}
	assert.ErrorIs(t, deliverTo(k, &fakePEM{}, unreachable)(context.Background(), a), errUnreachable)

	refusing := &fakeWriter{err: map[string]error{"alerts": errors.New("answered 502")}}
	assert.NoError(t, deliverTo(k, &fakePEM{}, refusing)(context.Background(), a))

	assert.NoError(t, deliverTo(k, &fakePEM{err: errors.New("no PEM")}, &fakeWriter{})(context.Background(), a))
}
