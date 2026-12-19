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

// LeakKPIDimension enumerates the four required KPI dimensions per PEM memory/leak site.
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

// ProcessStormLeakKPIs returns the canonical KPI table covering every PEM leak/retention site:
//   - M1: AgentMetadataState::pids_by_upid_ (+ parent_upids_ / process_cids_)
//   - M2: PerfProfileConnector BCCSymbolizer & CachingSymbolizer
//   - M4: tcmalloc pageheap_free + DirectQueryServer sink + Carnot AggNode window pools
//   - M5a: AgentMetadataState::cids_by_cgroup_id_
//   - M5b: ProcExitConnector::cgroup_paths_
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
	}
}
