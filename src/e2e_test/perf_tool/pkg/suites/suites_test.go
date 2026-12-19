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

package suites

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/stretchr/testify/assert"
	"github.com/stretchr/testify/require"

	pb "px.dev/pixie/src/e2e_test/perf_tool/experimentpb"
)

func TestProcessStormSuite(t *testing.T) {
	suiteFn, ok := ExperimentSuiteRegistry["process-storm"]
	require.True(t, ok, "process-storm suite must be registered")

	exps := suiteFn()
	exp, ok := exps["process-storm/16w"]
	require.True(t, ok, "process-storm/16w experiment must be present")
	require.NotNil(t, exp)

	assert.Contains(t, exp.Tags, "suite/process-storm")
	assert.Contains(t, exp.Tags, "workload/process-storm")

	require.Len(t, exp.WorkloadSpecs, 2)
	assert.Equal(t, "http_loadtest", exp.WorkloadSpecs[0].Name)
	assert.Equal(t, "process-storm", exp.WorkloadSpecs[1].Name)

	require.Len(t, exp.MetricSpecs, 5)

	// Verify TableStoreMetrics (3rd metric spec).
	tableSpec := exp.MetricSpecs[2].GetPxL()
	require.NotNil(t, tableSpec)
	assert.NotEmpty(t, tableSpec.Script)
	outputs := tableSpec.TableOutputs["*"].GetOutputs()
	require.Len(t, outputs, 4)

	expectedTableMetrics := map[string]string{
		"batches_expired": "table_batches_expired",
		"batches_added":   "table_batches_added",
		"bytes_added":     "table_bytes_added",
		"max_table_size":  "table_max_size_bytes",
	}
	for _, out := range outputs {
		sm := out.GetSingleMetric()
		require.NotNil(t, sm)
		assert.Equal(t, "timestamp", sm.TimestampCol)
		assert.Equal(t, []string{"node_name", "pod", "table_name"}, sm.TagCols)
		wantName, exists := expectedTableMetrics[sm.ValueCol]
		require.True(t, exists, "unexpected ValueCol %q", sm.ValueCol)
		assert.Equal(t, wantName, sm.MetricName)
	}

	// Verify PEMStormPromMetrics (5th metric spec).
	promSpec := exp.MetricSpecs[4].GetProm()
	require.NotNil(t, promSpec)
	assert.Equal(t, PEMNATSMetricsRecorderName, promSpec.Name)
	assert.Equal(t, int32(4222), promSpec.Port)
	assert.Equal(t, map[string]string{
		"proc_fork_events_lost":                          "proc_fork_events_lost",
		"proc_exit_events_lost":                          "proc_exit_events_lost",
		"cgroup_events_lost":                             "cgroup_events_lost",
		"proc_exit_cgroup_throttled":                     "proc_exit_cgroup_throttled",
		"proc_fork_cgroup_throttled":                     "proc_fork_cgroup_throttled",
		"table_batches_expired":                          "pem_prom_table_batches_expired",
		"mds_tracked_pids":                               "mds_tracked_pids",
		"mds_dead_pids":                                  "mds_dead_pids",
		"mds_pid_cap_evictions_total":                    "mds_pid_cap_evictions_total",
		"mds_tracked_cgroups":                            "mds_tracked_cgroups",
		"mds_cgroup_cap_evictions_total":                 "mds_cgroup_cap_evictions_total",
		"proc_exit_cached_cgroups":                       "proc_exit_cached_cgroups",
		"proc_exit_cgroup_cap_evictions_total":           "proc_exit_cgroup_cap_evictions_total",
		"profiler_symcache_entries":                      "profiler_symcache_entries",
		"profiler_symcache_cap_evictions_total":          "profiler_symcache_cap_evictions_total",
		"heap_inuse_bytes":                               "pem_prom_heap_inuse_bytes",
		"heap_free_bytes":                                "pem_prom_heap_free_bytes",
		"tcmalloc_pageheap_free_bytes":                   "tcmalloc_pageheap_free_bytes",
		"tcmalloc_pageheap_unmapped_bytes":               "tcmalloc_pageheap_unmapped_bytes",
		"pem_direct_query_requests_total":                "pem_direct_query_requests_total",
		"pem_direct_query_active_rpcs":                   "pem_direct_query_active_rpcs",
		"pem_direct_query_inproc_channels_created_total": "pem_direct_query_inproc_channels_created_total",
		"pem_broker_queries_in_flight":                   "pem_broker_queries_in_flight",
		"pem_broker_queries_queued_total":                "pem_broker_queries_queued_total",
		"dynamic_bpftrace_events_throttled_total":        "dynamic_bpftrace_events_throttled_total",
	}, promSpec.MetricNames)

	// Verify 50-min withheld-exit soak and 5m-storm + 30m-settle experiments are registered.
	soakExp, ok := exps["process-storm/soak-50m-withheld5pct"]
	require.True(t, ok)
	assert.Contains(t, soakExp.Tags, "parameter/withheld_exit_pct/5")

	settleExp, ok := exps["process-storm/storm-5m-1000rps-settle-30m"]
	require.True(t, ok)
	assert.Contains(t, settleExp.Tags, "parameter/exec_rate_per_sec/1000")
	var actionTypes []pb.ActionType
	for _, act := range settleExp.RunSpec.Actions {
		actionTypes = append(actionTypes, act.Type)
	}
	assert.Contains(t, actionTypes, pb.STOP_WORKLOADS)

	// Verify manifest exists on disk and contains expected namespace and env var.
	manifestPath := filepath.Join("manifests", "process_storm.yaml")
	data, err := os.ReadFile(manifestPath)
	require.NoError(t, err, "manifest %s must exist", manifestPath)
	content := string(data)
	assert.Contains(t, content, "px-process-storm")
	assert.Contains(t, content, "NUM_WORKERS")
	assert.Contains(t, content, "WITHHELD_EXIT_PCT")
}

func TestProcessStormLeakKPIs(t *testing.T) {
	kpis := ProcessStormLeakKPIs()
	require.Len(t, kpis, 28)

	byName := make(map[string]LeakKPIRow, len(kpis))
	dimsPerSite := make(map[string]map[LeakKPIDimension]bool)
	for _, row := range kpis {
		require.NotEmpty(t, row.Name)
		_, dup := byName[row.Name]
		require.False(t, dup, "duplicate KPI name %s", row.Name)
		byName[row.Name] = row
		require.NotEmpty(t, row.Site)
		require.NotEmpty(t, row.Unit)
		require.NotEmpty(t, row.Definition)
		require.NotEmpty(t, row.Source)
		require.NotEmpty(t, row.Experiment)
		assert.Nil(t, row.GateThreshold, "gate threshold for %s must come from Buildagent, not hardcoded", row.Name)

		if dimsPerSite[row.Site] == nil {
			dimsPerSite[row.Site] = make(map[LeakKPIDimension]bool)
		}
		require.False(t, dimsPerSite[row.Site][row.Dimension], "duplicate dimension %s for site %s", row.Dimension, row.Site)
		dimsPerSite[row.Site][row.Dimension] = true
	}

	classicSites := []string{
		"M1_mds_pids_by_upid",
		"M2_profiler_symcaches",
		"M4_tcmalloc_pageheap_and_query_pools",
		"M5a_mds_cids_by_cgroup_id",
		"M5b_proc_exit_cgroup_paths",
	}
	for _, site := range classicSites {
		require.Contains(t, dimsPerSite, site)
		assert.True(t, dimsPerSite[site][KPIDimEntriesNow])
		assert.True(t, dimsPerSite[site][KPIDimSoakBytesPerMinSlope])
		assert.True(t, dimsPerSite[site][KPIDimPostStorm30mRSSDelta])
		assert.True(t, dimsPerSite[site][KPIDimCapForcedEvictions])
	}

	// Verify M6 gRPC channel & transport KPIs.
	require.Contains(t, dimsPerSite, "M6_pem_grpc_inproc_and_transport")
	assert.Len(t, dimsPerSite["M6_pem_grpc_inproc_and_transport"], 4)
	assert.Contains(t, byName["pem_m6_grpc_inproc_channels_created_total"].Source, "pem-nats-metrics:pem_direct_query_inproc_channels_created_total")
	assert.Contains(t, byName["pem_m6_grpc_active_rpcs_now"].Source, "pem-nats-metrics:pem_direct_query_active_rpcs")
	assert.Equal(t, "process-storm/soak-50m-withheld5pct", byName["pem_m6_grpc_soak_bytes_per_min_slope"].Experiment)
	assert.Equal(t, "process-storm/storm-5m-1000rps-settle-30m", byName["pem_m6_grpc_post_storm_30m_rss_delta_bytes"].Experiment)

	// Verify Controlled TableStore Aging-Out KPIs.
	require.Contains(t, dimsPerSite, "TS_arrow_controlled_aging_out")
	assert.Len(t, dimsPerSite["TS_arrow_controlled_aging_out"], 4)
	assert.Contains(t, byName["pem_ts_aging_batches_expired_delta"].Source, "pem-nats-metrics:pem_prom_table_batches_expired")
	assert.Equal(t, "TS_arrow_controlled_aging_out", byName["pem_ts_aging_post_cap_arrow_pool_slope_bytes_per_min"].Site)
	assert.Equal(t, "TS_arrow_controlled_aging_out", byName["pem_ts_aging_post_cap_rss_anon_slope_bytes_per_min"].Site)
	assert.Contains(t, byName["pem_ts_aging_dynamic_bpftrace_throttled_total"].Source, "pem-nats-metrics:dynamic_bpftrace_events_throttled_total")
}
