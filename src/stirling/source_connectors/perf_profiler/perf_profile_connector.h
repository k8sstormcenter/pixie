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

#pragma once

#include <gtest/gtest_prod.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "src/common/metrics/metrics.h"
#include "src/shared/types/types.h"
#include "src/stirling/bpf_tools/bcc_wrapper.h"
#include "src/stirling/core/source_connector.h"
#include "src/stirling/core/types.h"
#include "src/stirling/source_connectors/perf_profiler/bcc_bpf_intf/stack_event.h"
#include "src/stirling/source_connectors/perf_profiler/shared/types.h"
#include "src/stirling/source_connectors/perf_profiler/stack_trace_id_cache.h"
#include "src/stirling/source_connectors/perf_profiler/stack_traces_table.h"
#include "src/stirling/source_connectors/perf_profiler/stringifier.h"
#include "src/stirling/source_connectors/perf_profiler/symbolizers/bcc_symbolizer.h"
#include "src/stirling/source_connectors/perf_profiler/symbolizers/caching_symbolizer.h"
#include "src/stirling/source_connectors/perf_profiler/symbolizers/elf_symbolizer.h"
#include "src/stirling/upid/upid.h"
#include "src/stirling/utils/stat_counter.h"

DECLARE_bool(stirling_enable_perf_profiler);
DECLARE_bool(stirling_profiler_release_user_symcaches_after_iter);
DECLARE_uint32(stirling_profiler_max_stack_traces);
DECLARE_int32(stirling_profiler_max_sweep_ms);

namespace px {
namespace stirling {

using bpf_tools::WrappedBCCArrayTable;
using bpf_tools::WrappedBCCStackTable;

namespace profiler {
static constexpr std::string_view kNotSymbolizedMessage = "<not symbolized>";
}  // namespace profiler

class PerfProfileConnector : public BCCSourceConnector {
 public:
  static constexpr std::string_view kName = "perf_profiler";
  static constexpr auto kTables = MakeArray(kStackTraceTable);
  static constexpr uint32_t kPerfProfileTableNum = TableNum(kTables, kStackTraceTable);

  static std::unique_ptr<PerfProfileConnector> Create(std::string_view name) {
    return std::unique_ptr<PerfProfileConnector>(new PerfProfileConnector(name));
  }

  struct StackTraceMapParams {
    uint32_t provisioned_stack_traces = 0;
    int32_t overrun_threshold = 0;
  };

  static StackTraceMapParams ComputeStackTraceMapParams(int32_t expected_stack_traces,
                                                        double overprovision_factor,
                                                        uint32_t max_stack_traces);

  Status InitImpl() override;
  Status StopImpl() override;
  void TransferDataImpl(ConnectorContext* ctx) override;
  bool HasPendingTransferWork() const override { return sweep_in_progress_; }

  std::chrono::milliseconds SamplingPeriod() const { return sampling_period_; }
  std::chrono::milliseconds StackTraceSamplingPeriod() const {
    return stack_trace_sampling_period_;
  }

  enum class StatKey {
    kBPFMapSwitchoverEvent,
    kCumulativeSumOfAllStackTraces,
    kLossHistoEvent,
  };

  utils::StatCounter<StatKey> stats() const { return stats_; }

 private:
  FRIEND_TEST(PerfProfileConnectorTest, AggregateStackTracesRecordsSweepStats);
  FRIEND_TEST(PerfProfileConnectorTest, TimeSlicedSweepYieldsContinuesAndMatchesUnslicedSweep);
  FRIEND_TEST(PerfProfileConnectorTest, StopMidSweepResetsContinuationStateCleanly);

  // The time interval between stack trace samples, i.e. the sample rate used inside of BPF.
  const std::chrono::milliseconds stack_trace_sampling_period_;

  // Push period is set to 1/2 of the sample period such that we push each new
  // sample when it becomes available. This is a UX decision so that the user
  // gets fresh profiler data every 30 seconds (or worst case w/in 45 seconds).
  const std::chrono::milliseconds sampling_period_;
  const std::chrono::milliseconds push_period_;

  // StackTraceHisto: SymbolicStackTrace => observation-count
  using StackTraceHisto = absl::flat_hash_map<profiler::SymbolicStackTrace, uint64_t>;

  // RawHistoData: a list of stack trace keys that will need to be histogrammed.
  using RawHistoData = std::vector<stack_trace_key_t>;

  explicit PerfProfileConnector(std::string_view source_name);

  void ProcessBPFStackTraces(ConnectorContext* ctx, DataTable* data_table);

  void BeginSweep(WrappedBCCStackTable* stack_traces, uint64_t sweep_timestamp_ns);
  bool AdvanceSweepSlice(ConnectorContext* ctx, int32_t max_sweep_ms);
  void EmitSweepRecords(DataTable* data_table);

  StackTraceHisto AggregateStackTraces(ConnectorContext* ctx, WrappedBCCStackTable* stack_traces);

  void CleanupSymbolizers(const absl::flat_hash_set<md::UPID>& deleted_upids);

  void PrintStats() const;
  void CheckProfilerState(const uint64_t num_stack_traces);

  // data structures shared with BPF:
  std::unique_ptr<WrappedBCCStackTable> stack_traces_a_;
  std::unique_ptr<WrappedBCCStackTable> stack_traces_b_;

  std::unique_ptr<WrappedBCCArrayTable<uint64_t>> profiler_state_;
  prometheus::Gauge& profiler_state_overflow_gauge_;
  prometheus::Counter& profiler_transfer_data_counter_;
  prometheus::Counter& profiler_state_overflow_counter_;
  prometheus::Counter& profiler_state_map_read_error_counter_;
  prometheus::Gauge& profiler_symcache_entries_gauge_;
  prometheus::Counter& profiler_symcache_cap_evictions_counter_;

  // Expected number of stack traces sampled per transfer data invocation.
  int32_t expected_stack_traces_;

  // Number of iterations, where each iteration is drains the information collected in BPF.
  uint64_t transfer_count_ = 0;

  // Tracks unique stack trace ids, for the lifetime of Stirling:
  StackTraceIDCache stack_trace_ids_;

  // The raw histogram from BPF; it is populated on each iteration by a call to PollPerfBuffer().
  RawHistoData raw_histo_data_;
  size_t last_raw_keys_count_ = 0;
  size_t last_symbolic_histo_count_ = 0;
  size_t last_upids_looked_up_ = 0;
  uint64_t last_symbolizers_created_ = 0;
  uint64_t last_symbolizer_create_ms_ = 0;
  uint64_t last_symbol_lookup_ms_ = 0;
  uint64_t last_max_symbol_lookup_ms_ = 0;
  uint32_t last_sweep_slices_ = 0;
  uint64_t completed_sweeps_count_ = 0;
  bool bpf_initialized_ = false;

  // Incremental sweep continuation state when FLAGS_stirling_profiler_max_sweep_ms > 0.
  bool sweep_in_progress_ = false;
  WrappedBCCStackTable* active_stack_traces_ = nullptr;
  uint32_t active_sample_count_idx_ = 0;
  uint64_t active_num_stack_traces_sampled_ = 0;
  uint64_t active_sweep_timestamp_ns_ = 0;
  size_t raw_histo_cursor_ = 0;
  uint64_t active_cum_sum_count_ = 0;
  uint64_t active_sweep_work_ms_ = 0;
  uint32_t active_sweep_slices_ = 0;
  StackTraceHisto pending_symbolic_histo_;
  absl::flat_hash_set<int> pending_k_stack_ids_to_remove_;
  absl::flat_hash_set<md::UPID> pending_looked_up_upids_;
  std::unique_ptr<Stringifier> active_stringifier_;

  // For converting stack trace addresses to symbols.
  std::unique_ptr<Symbolizer> k_symbolizer_;
  std::unique_ptr<Symbolizer> u_symbolizer_;

  // Keeps track of processes. Used to find destroyed processes on which to perform clean-up.
  // TODO(oazizi): Investigate ways of sharing across source_connectors.
  ProcTracker proc_tracker_;

  static void HandleHistoEvent(void* cb_cookie, void* data, int /*data_size*/);
  static void HandleHistoALoss(void* cb_cookie, uint64_t lost);
  static void HandleHistoBLoss(void* cb_cookie, uint64_t lost);

  // Called by HandleHistoEvent() to add the stack-trace-key to raw_histo_data_.
  void AcceptStackTraceKey(stack_trace_key_t* data);

  const uint32_t stats_log_interval_;
  utils::StatCounter<StatKey> stats_;
};

}  // namespace stirling
}  // namespace px
