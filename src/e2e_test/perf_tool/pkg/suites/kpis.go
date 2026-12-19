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

// LeakKPIDimension enumerates the KPI dimensions tracked across PEM memory/leak and TableStore aging sites.
type LeakKPIDimension string

const (
	// KPIDimEntriesNow tracks current live entries in the site's map/pool.
	KPIDimEntriesNow LeakKPIDimension = "entries_now"
	// KPIDimSoakBytesPerMinSlope tracks linear bytes/min slope across a 50-min soak with 5% withheld exits.
	KPIDimSoakBytesPerMinSlope LeakKPIDimension = "soak_50m_withheld5pct_bytes_per_min_slope"
	// KPIDimPostStorm30mRSSDelta tracks RSS(T_storm_end+30m) - RSS(pre_storm) after a 5-min 1,000 exec/s storm.
	KPIDimPostStorm30mRSSDelta LeakKPIDimension = "post_storm_30m_rss_delta_bytes"
	// KPIDimCapForcedEvictions tracks total last-resort cap-forced evictions on the site.
	KPIDimCapForcedEvictions LeakKPIDimension = "cap_forced_evictions_total"
	// KPIDimInprocChannelsCreated tracks cumulative in-process gRPC channels created on PEM DirectQueryServer.
	KPIDimInprocChannelsCreated LeakKPIDimension = "inproc_channels_created_total"
	// KPIDimBatchesExpiredDelta tracks TableStore row-batch expirations after reaching max_table_size cap.
	KPIDimBatchesExpiredDelta LeakKPIDimension = "batches_expired_delta"
	// KPIDimPostCapArrowPoolSlope tracks post-cap OLS bytes/min slope of Arrow/TableStore pool bytes.
	KPIDimPostCapArrowPoolSlope LeakKPIDimension = "post_cap_arrow_pool_slope_bytes_per_min"
	// KPIDimPostCapRSSAnonSlope tracks post-cap OLS bytes/min slope of PEM anonymous RSS.
	KPIDimPostCapRSSAnonSlope LeakKPIDimension = "post_cap_rss_anon_slope_bytes_per_min"
	// KPIDimEventsThrottledTotal tracks total events throttled by connector rate caps to bound TableStore pressure.
	KPIDimEventsThrottledTotal LeakKPIDimension = "events_throttled_total"
)

// LeakKPIRow defines a single PEM leak/retention KPI row (definition + telemetry source).
// GateThreshold is intentionally nil here: numeric gate values are populated externally by
// Buildagent from the first 3 calibration runs of the fixed build, never hardcoded by the author.
type LeakKPIRow struct {
	Name          string
	Site          string
	Dimension     LeakKPIDimension
	Unit          string
	Definition    string
	Source        string
	Experiment    string
	GateThreshold *float64
}

// ProcessStormLeakKPIs returns the canonical KPI table covering every PEM leak/retention and TableStore aging site:
//   - M1: AgentMetadataState::pids_by_upid_ (+ parent_upids_ / process_cids_)
//   - M2: PerfProfileConnector BCCSymbolizer & CachingSymbolizer
//   - M4: tcmalloc pageheap_free + DirectQueryServer sink + Carnot AggNode window pools
//   - M5a: AgentMetadataState::cids_by_cgroup_id_
//   - M5b: ProcExitConnector::cgroup_paths_
//   - M6: PEM DirectQueryServer / LocalGRPCResultSinkServer in-process gRPC channel & transport pools
//   - TS: Controlled TableStore Arrow batch aging-out & dynamic bpftrace rate-cap throttling
func ProcessStormLeakKPIs() []LeakKPIRow {
	const (
		soakExp   = "process-storm/soak-50m-withheld5pct"
		settleExp = "process-storm/storm-5m-1000rps-settle-30m"
	)
	return []LeakKPIRow{
		// M1: AgentMetadataState::pids_by_upid_
		{
			Name:       "pem_m1_mds_pids_entries_now",
			Site:       "M1_mds_pids_by_upid",
			Dimension:  KPIDimEntriesNow,
			Unit:       "entries",
			Definition: "Current live + retained stopped UPIDs in AgentMetadataState::pids_by_upid_",
			Source:     "pem-nats-metrics:mds_tracked_pids (companion: mds_dead_pids)",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m1_mds_pids_soak_bytes_per_min_slope",
			Site:       "M1_mds_pids_by_upid",
			Dimension:  KPIDimSoakBytesPerMinSlope,
			Unit:       "bytes/min",
			Definition: "OLS slope of non-TableStore tcmalloc heap_allocated_bytes over T+10m..T+50m during 200 exec/s soak with 5% withheld exits",
			Source:     "HeapMetrics:heap_allocated_bytes + pem-nats-metrics:mds_tracked_pids",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m1_mds_pids_post_storm_30m_rss_delta_bytes",
			Site:       "M1_mds_pids_by_upid",
			Dimension:  KPIDimPostStorm30mRSSDelta,
			Unit:       "bytes",
			Definition: "PEM non-TableStore RSS (rss - table_size) at T+30m after 5-min 1,000 exec/s storm minus pre_storm_baseline RSS",
			Source:     "ProcessStatsMetrics:rss - HeapMetrics:table_size (verified with mds_tracked_pids)",
			Experiment: settleExp,
		},
		{
			Name:       "pem_m1_mds_pids_cap_forced_evictions_total",
			Site:       "M1_mds_pids_by_upid",
			Dimension:  KPIDimCapForcedEvictions,
			Unit:       "evictions",
			Definition: "Total stopped UPIDs evicted by mds_max_dead_pids backstop cap before TTL/liveness expiry",
			Source:     "pem-nats-metrics:mds_pid_cap_evictions_total",
			Experiment: soakExp,
		},

		// M2: PerfProfileConnector BCCSymbolizer & CachingSymbolizer
		{
			Name:       "pem_m2_profiler_symcache_entries_now",
			Site:       "M2_profiler_symcaches",
			Dimension:  KPIDimEntriesNow,
			Unit:       "entries",
			Definition: "Current cached symbol entries across PerfProfileConnector user and kernel CachingSymbolizers",
			Source:     "pem-nats-metrics:profiler_symcache_entries",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m2_profiler_symcache_soak_bytes_per_min_slope",
			Site:       "M2_profiler_symcaches",
			Dimension:  KPIDimSoakBytesPerMinSlope,
			Unit:       "bytes/min",
			Definition: "OLS slope of PEM heap_allocated_bytes attributable to symbolizer caches over T+10m..T+50m with 5% withheld exits",
			Source:     "HeapMetrics:heap_allocated_bytes + pem-nats-metrics:profiler_symcache_entries",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m2_profiler_symcache_post_storm_30m_rss_delta_bytes",
			Site:       "M2_profiler_symcaches",
			Dimension:  KPIDimPostStorm30mRSSDelta,
			Unit:       "bytes",
			Definition: "PEM RSS delta at T+30m post 5-min 1,000 exec/s storm minus pre_storm_baseline RSS after IterationPostTick symcache release",
			Source:     "ProcessStatsMetrics:rss - HeapMetrics:table_size + pem-nats-metrics:profiler_symcache_entries",
			Experiment: settleExp,
		},
		{
			Name:       "pem_m2_profiler_symcache_cap_forced_evictions_total",
			Site:       "M2_profiler_symcaches",
			Dimension:  KPIDimCapForcedEvictions,
			Unit:       "evictions",
			Definition: "Total symbol cache entries evicted due to stirling_profiler_cache_eviction_threshold",
			Source:     "pem-nats-metrics:profiler_symcache_cap_evictions_total",
			Experiment: soakExp,
		},

		// M4: tcmalloc pageheap_free + DirectQuery sink + Carnot AggNode window pools
		{
			Name:       "pem_m4_pageheap_free_bytes_now",
			Site:       "M4_tcmalloc_pageheap_and_query_pools",
			Dimension:  KPIDimEntriesNow,
			Unit:       "bytes",
			Definition: "Current mapped-but-free bytes in tcmalloc pageheap (released every 60s on TableStore compaction)",
			Source:     "pem-nats-metrics:tcmalloc_pageheap_free_bytes (companion: tcmalloc_pageheap_unmapped_bytes)",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m4_pageheap_and_pools_soak_bytes_per_min_slope",
			Site:       "M4_tcmalloc_pageheap_and_query_pools",
			Dimension:  KPIDimSoakBytesPerMinSlope,
			Unit:       "bytes/min",
			Definition: "OLS slope of (heap_size_bytes - table_size) over T+10m..T+50m during 50-min soak with streaming queries and 5% withheld exits",
			Source:     "HeapMetrics:heap_size_bytes + HeapMetrics:heap_free_bytes - HeapMetrics:table_size",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m4_pageheap_and_pools_post_storm_30m_rss_delta_bytes",
			Site:       "M4_tcmalloc_pageheap_and_query_pools",
			Dimension:  KPIDimPostStorm30mRSSDelta,
			Unit:       "bytes",
			Definition: "PEM RSS at T+30m after 5-min 1,000 exec/s storm minus pre_storm_baseline RSS following 60s ReleaseFreeMemory compactions",
			Source:     "ProcessStatsMetrics:rss - HeapMetrics:table_size + pem-nats-metrics:tcmalloc_pageheap_free_bytes",
			Experiment: settleExp,
		},
		{
			Name:       "pem_m4_table_store_cap_expirations_total",
			Site:       "M4_tcmalloc_pageheap_and_query_pools",
			Dimension:  KPIDimCapForcedEvictions,
			Unit:       "batches",
			Definition: "Total TableStore cold/hot batches expired at max_table_size cap triggering compaction + ReleaseFreeMemory",
			Source:     "pem-nats-metrics:pem_prom_table_batches_expired",
			Experiment: soakExp,
		},

		// M5a: AgentMetadataState::cids_by_cgroup_id_
		{
			Name:       "pem_m5a_mds_cgroups_entries_now",
			Site:       "M5a_mds_cids_by_cgroup_id",
			Dimension:  KPIDimEntriesNow,
			Unit:       "entries",
			Definition: "Current container cgroup IDs tracked in AgentMetadataState::cids_by_cgroup_id_",
			Source:     "pem-nats-metrics:mds_tracked_cgroups",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m5a_mds_cgroups_soak_bytes_per_min_slope",
			Site:       "M5a_mds_cids_by_cgroup_id",
			Dimension:  KPIDimSoakBytesPerMinSlope,
			Unit:       "bytes/min",
			Definition: "OLS slope of PEM heap_allocated_bytes over T+10m..T+50m under cgroup churn with 5% withheld exits",
			Source:     "HeapMetrics:heap_allocated_bytes + pem-nats-metrics:mds_tracked_cgroups",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m5a_mds_cgroups_post_storm_30m_rss_delta_bytes",
			Site:       "M5a_mds_cids_by_cgroup_id",
			Dimension:  KPIDimPostStorm30mRSSDelta,
			Unit:       "bytes",
			Definition: "PEM non-TableStore RSS delta at T+30m after 5-min 1,000 exec/s storm minus pre_storm_baseline RSS",
			Source:     "ProcessStatsMetrics:rss - HeapMetrics:table_size + pem-nats-metrics:mds_tracked_cgroups",
			Experiment: settleExp,
		},
		{
			Name:       "pem_m5a_mds_cgroups_cap_forced_evictions_total",
			Site:       "M5a_mds_cids_by_cgroup_id",
			Dimension:  KPIDimCapForcedEvictions,
			Unit:       "evictions",
			Definition: "Last-resort cap-forced evictions from AgentMetadataState::cids_by_cgroup_id_ (must be 0 when existence check frees dead cgroups)",
			Source:     "pem-nats-metrics:mds_cgroup_cap_evictions_total",
			Experiment: soakExp,
		},

		// M5b: ProcExitConnector::cgroup_paths_
		{
			Name:       "pem_m5b_proc_exit_cgroups_entries_now",
			Site:       "M5b_proc_exit_cgroup_paths",
			Dimension:  KPIDimEntriesNow,
			Unit:       "entries",
			Definition: "Current tracked cgroup paths in ProcExitConnector::cgroup_paths_",
			Source:     "pem-nats-metrics:proc_exit_cached_cgroups",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m5b_proc_exit_cgroups_soak_bytes_per_min_slope",
			Site:       "M5b_proc_exit_cgroup_paths",
			Dimension:  KPIDimSoakBytesPerMinSlope,
			Unit:       "bytes/min",
			Definition: "OLS slope of PEM heap_allocated_bytes over T+10m..T+50m with 5% withheld exits/rmdir events",
			Source:     "HeapMetrics:heap_allocated_bytes + pem-nats-metrics:proc_exit_cached_cgroups",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m5b_proc_exit_cgroups_post_storm_30m_rss_delta_bytes",
			Site:       "M5b_proc_exit_cgroup_paths",
			Dimension:  KPIDimPostStorm30mRSSDelta,
			Unit:       "bytes",
			Definition: "PEM non-TableStore RSS delta at T+30m after 5-min 1,000 exec/s storm minus pre_storm_baseline RSS",
			Source:     "ProcessStatsMetrics:rss - HeapMetrics:table_size + pem-nats-metrics:proc_exit_cached_cgroups",
			Experiment: settleExp,
		},
		{
			Name:       "pem_m5b_proc_exit_cgroups_cap_forced_evictions_total",
			Site:       "M5b_proc_exit_cgroup_paths",
			Dimension:  KPIDimCapForcedEvictions,
			Unit:       "evictions",
			Definition: "Last-resort cap-forced evictions from ProcExitConnector::cgroup_paths_ (must never evict live non-empty cgroups)",
			Source:     "pem-nats-metrics:proc_exit_cgroup_cap_evictions_total",
			Experiment: soakExp,
		},

		// M6: PEM DirectQueryServer / LocalGRPCResultSinkServer in-process gRPC channel & transport pools
		{
			Name:       "pem_m6_grpc_inproc_channels_created_total",
			Site:       "M6_pem_grpc_inproc_and_transport",
			Dimension:  KPIDimInprocChannelsCreated,
			Unit:       "channels",
			Definition: "Total in-process ResultSink gRPC channels created on PEM DirectQueryServer / LocalGRPCResultSinkServer (singleton reuse keeps count constant)",
			Source:     "pem-nats-metrics:pem_direct_query_inproc_channels_created_total",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m6_grpc_active_rpcs_now",
			Site:       "M6_pem_grpc_inproc_and_transport",
			Dimension:  KPIDimEntriesNow,
			Unit:       "rpcs",
			Definition: "Current in-flight direct-query ExecuteScript RPCs on PEM (must settle to 0 at idle without leaked streams)",
			Source:     "pem-nats-metrics:pem_direct_query_active_rpcs (companion: pem_direct_query_requests_total, pem_broker_queries_in_flight, pem_broker_queries_queued_total)",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m6_grpc_soak_bytes_per_min_slope",
			Site:       "M6_pem_grpc_inproc_and_transport",
			Dimension:  KPIDimSoakBytesPerMinSlope,
			Unit:       "bytes/min",
			Definition: "OLS slope of PEM non-TableStore heap_allocated_bytes over T+10m..T+50m under continuous direct/broker query load and 5% withheld exits",
			Source:     "HeapMetrics:heap_allocated_bytes + pem-nats-metrics:pem_direct_query_inproc_channels_created_total",
			Experiment: soakExp,
		},
		{
			Name:       "pem_m6_grpc_post_storm_30m_rss_delta_bytes",
			Site:       "M6_pem_grpc_inproc_and_transport",
			Dimension:  KPIDimPostStorm30mRSSDelta,
			Unit:       "bytes",
			Definition: "PEM non-TableStore RSS delta at T+30m after 5-min 1,000 exec/s storm and query burst minus pre_storm_baseline RSS",
			Source:     "ProcessStatsMetrics:rss - HeapMetrics:table_size + pem-nats-metrics:pem_direct_query_active_rpcs",
			Experiment: settleExp,
		},

		// Controlled TableStore Aging-Out: Arrow batch ring expiration & dynamic bpftrace rate-cap throttling
		{
			Name:       "pem_ts_aging_batches_expired_delta",
			Site:       "TS_arrow_controlled_aging_out",
			Dimension:  KPIDimBatchesExpiredDelta,
			Unit:       "batches",
			Definition: "Delta of TableStore hot/cold Arrow batches aged out once table_size reaches steady-state max_table_size cap",
			Source:     "pem-nats-metrics:pem_prom_table_batches_expired (companion: TableStoreMetrics:table_batches_expired)",
			Experiment: soakExp,
		},
		{
			Name:       "pem_ts_aging_post_cap_arrow_pool_slope_bytes_per_min",
			Site:       "TS_arrow_controlled_aging_out",
			Dimension:  KPIDimPostCapArrowPoolSlope,
			Unit:       "bytes/min",
			Definition: "OLS slope of PEM Arrow/TableStore allocated bytes (table_size and heap_inuse_bytes) over T+10m..T+50m after TableStore hits max_table_size cap",
			Source:     "HeapMetrics:table_size + pem-nats-metrics:pem_prom_heap_inuse_bytes",
			Experiment: soakExp,
		},
		{
			Name:       "pem_ts_aging_post_cap_rss_anon_slope_bytes_per_min",
			Site:       "TS_arrow_controlled_aging_out",
			Dimension:  KPIDimPostCapRSSAnonSlope,
			Unit:       "bytes/min",
			Definition: "OLS slope of PEM anonymous resident memory (rss) over T+10m..T+50m after TableStore reaches max_table_size cap and periodic compaction",
			Source:     "ProcessStatsMetrics:rss + pem-nats-metrics:tcmalloc_pageheap_free_bytes",
			Experiment: soakExp,
		},
		{
			Name:       "pem_ts_aging_dynamic_bpftrace_throttled_total",
			Site:       "TS_arrow_controlled_aging_out",
			Dimension:  KPIDimEventsThrottledTotal,
			Unit:       "events",
			Definition: "Total dynamic bpftrace events throttled by per-connector rate cap to bound high-volume tracepoint TableStore pressure",
			Source:     "pem-nats-metrics:dynamic_bpftrace_events_throttled_total",
			Experiment: soakExp,
		},
	}
}
