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

#include "src/stirling/source_connectors/perf_profiler/perf_profile_connector.h"

#include <sys/sysinfo.h>

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include "src/stirling/bpf_tools/macros.h"
#include "src/stirling/source_connectors/perf_profiler/symbolizers/java_symbolizer.h"

OBJ_STRVIEW(profiler_bcc_script, profiler);

DEFINE_bool(stirling_enable_perf_profiler,
            gflags::BoolFromEnv("PL_STIRLING_ENABLE_PERF_PROFILER", true),
            "Whether to attach continuous CPU stack-trace profiling probes and run "
            "symbolization sweeps in PerfProfileConnector (when false, the stack_traces "
            "table remains registered and empty without BPF attachment or symbolization).");
DEFINE_string(stirling_profiler_symbolizer, "bcc",
              "Choice of which symbolizer to use. Options: bcc, elf");
DEFINE_bool(stirling_profiler_cache_symbols, true, "Whether to cache symbols");
DEFINE_bool(stirling_profiler_release_user_symcaches_after_iter,
            gflags::BoolFromEnv("PL_STIRLING_PROFILER_RELEASE_USER_SYMCACHES_AFTER_ITER", true),
            "Release transient per-PID BCC ELF symbol tables after each profiler aggregation "
            "sweep when symbol caching is enabled.");
DEFINE_bool(stirling_profiler_release_kernel_symcache_after_iter,
            gflags::BoolFromEnv("PL_STIRLING_PROFILER_RELEASE_KERNEL_SYMCACHE_AFTER_ITER", true),
            "Release the transient BCC kernel symbol table after each profiler aggregation "
            "sweep when symbol caching is enabled.");
DEFINE_uint32(stirling_profiler_log_period_minutes, 10,
              "Number of minutes between profiler stats log printouts.");
DEFINE_uint32(stirling_profiler_table_update_period_seconds,
              gflags::Uint32FromEnv("PL_PROFILER_UPDATE_PERIOD", 30),
              "Number of seconds between profiler table updates.");
DEFINE_uint32(stirling_profiler_stack_trace_sample_period_ms, 11,
              "Number of milliseconds between stack trace samples.");

// Scaling factor is sized to avoid hash table collisions and timing variations.
DEFINE_double(stirling_profiler_stack_trace_size_factor, 3.0,
              "Scaling factor to apply to Profiler's eBPF stack trace map sizes");
DEFINE_uint32(stirling_profiler_max_stack_traces, 0,
              "Maximum number of unique stack trace entries per BPF stack trace map "
              "(0 = uncapped).");

// Scaling factor for perf buffer to account for timing variations.
// This factor is smaller than the stack trace scaling factor because there is no need to account
// for hash table collisions.
DEFINE_double(stirling_profiler_perf_buffer_size_factor, 1.2,
              "Scaling factor to apply to Profiler's eBPF perf buffer sizes");
DEFINE_int32(stirling_profiler_max_sweep_ms,
             gflags::Int32FromEnv("PL_STIRLING_PROFILER_MAX_SWEEP_MS", 200),
             "Maximum wall-clock milliseconds per TransferData slice spent symbolizing stack "
             "traces in PerfProfileConnector before yielding back to Stirling::RunCore() and "
             "continuing on a short follow-up tick (<= 0 disables slicing).");

namespace px {
namespace stirling {

PerfProfileConnector::PerfProfileConnector(std::string_view source_name)
    : BCCSourceConnector(source_name, kTables),
      stack_trace_sampling_period_(
          std::chrono::milliseconds{FLAGS_stirling_profiler_stack_trace_sample_period_ms}),
      sampling_period_(
          std::chrono::milliseconds{1000 * FLAGS_stirling_profiler_table_update_period_seconds}),
      push_period_(sampling_period_ / 2),
      profiler_state_overflow_gauge_(
          BuildGauge("perf_profiler_overflow_gauge",
                     "Overflow ratio, i.e. actual:expected number of stack traces.")),
      profiler_transfer_data_counter_(
          BuildCounter("perf_profiler_transfer_data_counter",
                       "Count of times perf profiler transfer data is invoked.")),
      profiler_state_overflow_counter_(
          BuildCounter("perf_profiler_overflow",
                       "Count of times the perf profiler overran CFG_OVERRUN_THRESHOLD")),
      profiler_state_map_read_error_counter_(
          BuildCounter("perf_profiler_map_read_error",
                       "Count of times the perf profiler encountered a map lookup error")),
      profiler_symcache_entries_gauge_(
          BuildGauge("profiler_symcache_entries",
                     "Current number of cached symbols across user and kernel symbolizers")),
      profiler_symcache_cap_evictions_counter_(
          BuildCounter("profiler_symcache_cap_evictions_total",
                       "Total threshold-triggered symbol cache evictions in PerfProfileConnector")),
      stats_log_interval_(std::chrono::minutes(FLAGS_stirling_profiler_log_period_minutes) /
                          sampling_period_) {
  constexpr auto kMaxSamplingPeriod = std::chrono::milliseconds{30000};
  DCHECK(sampling_period_ <= kMaxSamplingPeriod) << "Sampling period set too high.";
  DCHECK(sampling_period_ >= stack_trace_sampling_period_);
}

PerfProfileConnector::StackTraceMapParams PerfProfileConnector::ComputeStackTraceMapParams(
    int32_t expected_stack_traces, double overprovision_factor, uint32_t max_stack_traces) {
  const uint32_t expected_u32 = static_cast<uint32_t>(std::max(expected_stack_traces, 0));
  const uint32_t uncapped_stack_traces =
      std::max<uint32_t>(expected_u32, static_cast<uint32_t>(overprovision_factor * expected_u32));
  const uint32_t provisioned_stack_traces =
      (max_stack_traces > 0)
          ? std::max<uint32_t>(expected_u32, std::min(uncapped_stack_traces, max_stack_traces))
          : uncapped_stack_traces;
  const int32_t overrun_threshold = static_cast<int32_t>(
      (static_cast<int64_t>(expected_stack_traces) + provisioned_stack_traces) / 2);
  return {provisioned_stack_traces, overrun_threshold};
}

Status PerfProfileConnector::InitImpl() {
  sampling_freq_mgr_.set_period(sampling_period_);
  push_freq_mgr_.set_period(push_period_);

  if (!FLAGS_stirling_enable_perf_profiler) {
    LOG(INFO) << "PerfProfileConnector disabled via PL_STIRLING_ENABLE_PERF_PROFILER=false; "
                 "keeping stack_traces table empty.";
    return Status::OK();
  }

  const size_t ncpus = get_nprocs_conf();

  // Compute sizes of eBPF data structures:

  // Given the targeted "transfer period" and the "stack trace sample period",
  // we can find the number of entries required to be allocated in each of the maps,
  // i.e. the number of expected stack traces:
  const int32_t expected_stack_traces_per_cpu =
      IntRoundUpDivide(sampling_period_.count(), stack_trace_sampling_period_.count());

  // Because sampling occurs per-cpu, the total number of expected stack traces is:
  expected_stack_traces_ = ncpus * expected_stack_traces_per_cpu;

  // Include some margin to ensure that hash collisions and data races do not cause data drop:
  const StackTraceMapParams map_params = ComputeStackTraceMapParams(
      expected_stack_traces_, FLAGS_stirling_profiler_stack_trace_size_factor,
      FLAGS_stirling_profiler_max_stack_traces);
  const uint32_t provisioned_stack_traces = map_params.provisioned_stack_traces;
  const int32_t overrun_threshold = map_params.overrun_threshold;

  // Compute the size of the perf buffers.
  const double perf_buffer_overprovision_factor = FLAGS_stirling_profiler_perf_buffer_size_factor;
  const int32_t num_perf_buffer_entries =
      static_cast<int32_t>(perf_buffer_overprovision_factor * expected_stack_traces_per_cpu);

  // Perf buffer entries use the following struct:
  //      struct {
  //        struct perf_event_header {
  //          __u32   type;
  //          __u16   misc;
  //          __u16   size;
  //        } header;
  //        u32    size;        /* if PERF_SAMPLE_RAW */
  //        char  data[size];   /* if PERF_SAMPLE_RAW */
  //      };
  // The entire struct as a whole is 12-bytes + data[size].
  const int32_t perf_buffer_entry_size =
      sizeof(struct perf_event_header) + sizeof(uint32_t) + sizeof(stack_trace_key_t);
  const int32_t perf_buffer_size = perf_buffer_entry_size * num_perf_buffer_entries;

  const std::vector<std::string> defines = {
      absl::Substitute("-DCFG_STACK_TRACE_ENTRIES=$0", provisioned_stack_traces),
      absl::Substitute("-DCFG_OVERRUN_THRESHOLD=$0", overrun_threshold),
  };

  const auto probe_specs = MakeArray<bpf_tools::SamplingProbeSpec>(
      {"sample_call_stack", static_cast<uint64_t>(stack_trace_sampling_period_.count())});

  const auto perf_buffer_specs = MakeArray<bpf_tools::PerfBufferSpec>(
      {{kHistogramAName, HandleHistoEvent, HandleHistoALoss, this, perf_buffer_size},
       {kHistogramBName, HandleHistoEvent, HandleHistoBLoss, this, perf_buffer_size}});

  PX_RETURN_IF_ERROR(bcc_->InitBPFProgram(profiler_bcc_script, defines));
  PX_RETURN_IF_ERROR(bcc_->AttachSamplingProbes(probe_specs));
  PX_RETURN_IF_ERROR(bcc_->OpenPerfBuffers(perf_buffer_specs));

  stack_traces_a_ = WrappedBCCStackTable::Create(bcc_.get(), "stack_traces_a");
  stack_traces_b_ = WrappedBCCStackTable::Create(bcc_.get(), "stack_traces_b");

  profiler_state_ = WrappedBCCArrayTable<uint64_t>::Create(bcc_.get(), "profiler_state");

  LOG(INFO) << "PerfProfiler: Stack trace profiling sampling probe successfully deployed.";

  // Create a symbolizer for user symbols.
  if (FLAGS_stirling_profiler_symbolizer == "bcc") {
    PX_ASSIGN_OR_RETURN(u_symbolizer_, BCCSymbolizer::Create());
  } else if (FLAGS_stirling_profiler_symbolizer == "elf") {
    PX_ASSIGN_OR_RETURN(u_symbolizer_, ElfSymbolizer::Create());
  } else {
    return error::Internal("Unrecognized symbolizer $0", FLAGS_stirling_profiler_symbolizer);
  }

  // Create a symbolizer for kernel symbols.
  // Kernel symbolizer always uses BCC symbolizer.
  PX_ASSIGN_OR_RETURN(k_symbolizer_, BCCSymbolizer::Create());

  if (FLAGS_stirling_profiler_java_symbols) {
    LOG(INFO) << "PerfProfiler: Java symbolization enabled.";
    PX_ASSIGN_OR_RETURN(u_symbolizer_, JavaSymbolizer::Create(std::move(u_symbolizer_)));
  } else {
    LOG(INFO) << "PerfProfiler: Java symbolization disabled.";
  }

  if (FLAGS_stirling_profiler_cache_symbols) {
    // Add a caching layer on top of the existing symbolizer.
    PX_ASSIGN_OR_RETURN(u_symbolizer_, CachingSymbolizer::Create(std::move(u_symbolizer_)));
    PX_ASSIGN_OR_RETURN(k_symbolizer_, CachingSymbolizer::Create(std::move(k_symbolizer_)));
  }

  bpf_initialized_ = true;
  return Status::OK();
}

Status PerfProfileConnector::StopImpl() {
  active_stringifier_.reset();
  pending_symbolic_histo_.clear();
  pending_k_stack_ids_to_remove_.clear();
  pending_looked_up_upids_.clear();
  raw_histo_data_.clear();
  raw_histo_cursor_ = 0;
  active_stack_traces_ = nullptr;
  sweep_in_progress_ = false;

  if (!bpf_initialized_ || bcc_ == nullptr) {
    return Status::OK();
  }
  // Must call Close() after attach_uprobes_thread_ has joined,
  // otherwise the two threads will cause concurrent accesses to BCC,
  // that will cause races and undefined behavior.
  bcc_->Close();
  bpf_initialized_ = false;
  return Status::OK();
}

void PerfProfileConnector::AcceptStackTraceKey(stack_trace_key_t* data) {
  raw_histo_data_.push_back(*data);
}

void PerfProfileConnector::HandleHistoEvent(void* cb_cookie, void* data, int /*data_size*/) {
  DCHECK(cb_cookie != nullptr) << "Perf buffer callback not set-up properly. Missing cb_cookie.";
  auto* connector = static_cast<PerfProfileConnector*>(cb_cookie);
  auto* histo_key_ptr = static_cast<stack_trace_key_t*>(data);
  connector->AcceptStackTraceKey(histo_key_ptr);
}

void PerfProfileConnector::HandleHistoALoss(void* cb_cookie, uint64_t lost) {
  DCHECK(cb_cookie != nullptr) << "Perf buffer callback not set-up properly. Missing cb_cookie.";
  auto* connector = static_cast<PerfProfileConnector*>(cb_cookie);
  connector->stats_.Increment(StatKey::kLossHistoEvent, lost);
  connector->RecordPerfBufferEventsLost("perf_profiler", "histogram_a", lost);
}

void PerfProfileConnector::HandleHistoBLoss(void* cb_cookie, uint64_t lost) {
  DCHECK(cb_cookie != nullptr) << "Perf buffer callback not set-up properly. Missing cb_cookie.";
  auto* connector = static_cast<PerfProfileConnector*>(cb_cookie);
  connector->stats_.Increment(StatKey::kLossHistoEvent, lost);
  connector->RecordPerfBufferEventsLost("perf_profiler", "histogram_b", lost);
}

void PerfProfileConnector::CleanupSymbolizers(const absl::flat_hash_set<md::UPID>& deleted_upids) {
  for (const auto& md_upid : deleted_upids) {
    // Clean-up caches.
    struct upid_t upid;
    upid.pid = md_upid.pid();
    upid.start_time_ticks = md_upid.start_ts();
    u_symbolizer_->DeleteUPID(upid);
  }

  if (FLAGS_stirling_profiler_cache_symbols) {
    size_t evict_count = 0;

    evict_count = static_cast<CachingSymbolizer*>(u_symbolizer_.get())->PerformEvictions();
    if (evict_count > 0) {
      profiler_symcache_cap_evictions_counter_.Increment(static_cast<double>(evict_count));
    }
    VLOG(1) << absl::Substitute("PerfProfiler symbol cache: Evicted $0 user symbols.", evict_count);

    evict_count = static_cast<CachingSymbolizer*>(k_symbolizer_.get())->PerformEvictions();
    if (evict_count > 0) {
      profiler_symcache_cap_evictions_counter_.Increment(static_cast<double>(evict_count));
    }
    VLOG(1) << absl::Substitute("PerfProfiler symbol cache: Evicted $0 kernel symbols.",
                                evict_count);
  }
}

void PerfProfileConnector::BeginSweep(WrappedBCCStackTable* stack_traces,
                                      uint64_t sweep_timestamp_ns) {
  active_stack_traces_ = stack_traces;
  active_sweep_timestamp_ns_ = sweep_timestamp_ns;
  raw_histo_cursor_ = 0;
  active_cum_sum_count_ = 0;
  active_sweep_work_ms_ = 0;
  active_sweep_slices_ = 0;
  last_raw_keys_count_ = raw_histo_data_.size();
  last_symbolic_histo_count_ = 0;
  last_upids_looked_up_ = 0;
  last_symbolizers_created_ = 0;
  last_symbolizer_create_ms_ = 0;
  last_symbol_lookup_ms_ = 0;
  last_max_symbol_lookup_ms_ = 0;
  last_sweep_slices_ = 0;
  pending_symbolic_histo_.clear();
  pending_k_stack_ids_to_remove_.clear();
  pending_looked_up_upids_.clear();

  // Cause symbolizers to perform any necessary updates before we put them to work.
  u_symbolizer_->ResetSweepStats();
  u_symbolizer_->IterationPreTick();
  k_symbolizer_->IterationPreTick();

  // Create a new stringifier for this iteration of the continuous perf profiler.
  active_stringifier_ =
      std::make_unique<Stringifier>(u_symbolizer_.get(), k_symbolizer_.get(), active_stack_traces_);
  sweep_in_progress_ = true;
}

bool PerfProfileConnector::AdvanceSweepSlice(ConnectorContext* ctx, int32_t max_sweep_ms) {
  const auto slice_start = std::chrono::steady_clock::now();
  ++active_sweep_slices_;

  const uint32_t asid = ctx->GetASID();
  const auto slice_budget = std::chrono::milliseconds{max_sweep_ms};

  while (raw_histo_cursor_ < raw_histo_data_.size()) {
    const auto& stack_trace_key = raw_histo_data_[raw_histo_cursor_++];
    std::string stack_trace_str;

    const md::UPID upid(asid, stack_trace_key.upid.pid, stack_trace_key.upid.start_time_ticks);

    if (ctx->UPIDIsInContext(upid)) {
      pending_looked_up_upids_.insert(upid);
      // The stringifier clears stack-ids out of the stack traces table when it
      // first encounters them. If a stack-id is reused by a different stack-trace-key,
      // the stringifier returns its memoized stack trace string. Because the stack-ids
      // are not stable across profiler iterations, we create and destroy a stringifier
      // on each profiler iteration.
      stack_trace_str = active_stringifier_->FoldedStackTraceString(stack_trace_key);
    } else {
      // If we do not stringify this stack trace, we still need to clear
      // its entry from the stack traces table. It is safe to do so immediately
      // for the user stack-id, but we need to allow the kernel stack-id to remain
      // in the stack-traces table in case it gets used by a stack trace that we
      // have not yet encountered on this iteration, but will need to symbolize.
      if (stack_trace_key.user_stack_id >= 0) {
        active_stack_traces_->ClearStackID(stack_trace_key.user_stack_id);
      }
      if (stack_trace_key.kernel_stack_id >= 0) {
        pending_k_stack_ids_to_remove_.insert(stack_trace_key.kernel_stack_id);
      }
      stack_trace_str = std::string(profiler::kNotSymbolizedMessage);
    }

    profiler::SymbolicStackTrace symbolic_stack_trace = {upid, std::move(stack_trace_str)};
    ++pending_symbolic_histo_[symbolic_stack_trace];
    ++active_cum_sum_count_;

    if (max_sweep_ms > 0 && raw_histo_cursor_ < raw_histo_data_.size()) {
      if (std::chrono::steady_clock::now() - slice_start >= slice_budget) {
        break;
      }
    }
  }

  const auto slice_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - slice_start)
                            .count();
  active_sweep_work_ms_ += static_cast<uint64_t>(std::max<int64_t>(0, slice_ms));

  if (raw_histo_cursor_ < raw_histo_data_.size()) {
    return false;
  }

  const Symbolizer::SymbolizerSweepStats u_sweep_stats = u_symbolizer_->GetSweepStats();
  last_upids_looked_up_ = pending_looked_up_upids_.size();
  last_symbolizers_created_ = u_sweep_stats.symbolizers_created;
  last_symbolizer_create_ms_ = u_sweep_stats.create_ns / 1'000'000ULL;
  last_symbol_lookup_ms_ = u_sweep_stats.lookup_ns / 1'000'000ULL;
  last_max_symbol_lookup_ms_ = u_sweep_stats.max_lookup_ns / 1'000'000ULL;
  last_sweep_slices_ = active_sweep_slices_;

  if (FLAGS_stirling_profiler_cache_symbols) {
    if (FLAGS_stirling_profiler_release_user_symcaches_after_iter) {
      u_symbolizer_->IterationPostTick();
    }
    if (FLAGS_stirling_profiler_release_kernel_symcache_after_iter) {
      k_symbolizer_->IterationPostTick();
    }
  }

  // Clear any kernel stack-ids, that were potentially not already cleared,
  // out of the stack traces table.
  for (const int k_stack_id : pending_k_stack_ids_to_remove_) {
    active_stack_traces_->ClearStackID(k_stack_id);
  }

  active_stringifier_.reset();
  pending_k_stack_ids_to_remove_.clear();
  pending_looked_up_upids_.clear();
  raw_histo_data_.clear();
  raw_histo_cursor_ = 0;
  last_symbolic_histo_count_ = pending_symbolic_histo_.size();

  VLOG(1) << "PerfProfileConnector::AggregateStackTraces(): cum_sum_count: "
          << active_cum_sum_count_;
  stats_.Increment(StatKey::kCumulativeSumOfAllStackTraces, active_cum_sum_count_);
  return true;
}

PerfProfileConnector::StackTraceHisto PerfProfileConnector::AggregateStackTraces(
    ConnectorContext* ctx, WrappedBCCStackTable* stack_traces) {
  BeginSweep(stack_traces, /*sweep_timestamp_ns=*/0);
  const bool finished = AdvanceSweepSlice(ctx, /*max_sweep_ms=*/0);
  DCHECK(finished);
  StackTraceHisto symbolic_histogram = std::move(pending_symbolic_histo_);
  pending_symbolic_histo_.clear();
  active_stack_traces_ = nullptr;
  sweep_in_progress_ = false;
  return symbolic_histogram;
}

void PerfProfileConnector::EmitSweepRecords(DataTable* data_table) {
  constexpr size_t kMaxSymbolSize = 512;
  constexpr size_t kMaxStackDepth = 64;
  constexpr size_t kMaxStackTraceSize = kMaxStackDepth * kMaxSymbolSize;

  constexpr auto kAgeTickPeriod = std::chrono::minutes(5);
  const int64_t sweeps_per_age_tick = std::max<int64_t>(1, kAgeTickPeriod / sampling_period_);
  if ((++completed_sweeps_count_) % static_cast<uint64_t>(sweeps_per_age_tick) == 0) {
    stack_trace_ids_.AgeTick();
  }

  for (const auto& [key, count] : pending_symbolic_histo_) {
    DataTable::RecordBuilder<&kStackTraceTable> r(data_table, active_sweep_timestamp_ns_);

    r.Append<r.ColIndex("time_")>(active_sweep_timestamp_ns_);
    r.Append<r.ColIndex("upid")>(key.upid.value());
    r.Append<r.ColIndex("stack_trace_id")>(stack_trace_ids_.Lookup(key));
    r.Append<r.ColIndex("stack_trace")>(key.stack_trace_str, kMaxStackTraceSize);
    r.Append<r.ColIndex("count")>(count);
  }
  pending_symbolic_histo_.clear();
  active_stack_traces_ = nullptr;
  sweep_in_progress_ = false;
}

void PerfProfileConnector::ProcessBPFStackTraces(ConnectorContext* ctx, DataTable* data_table) {
  if (!sweep_in_progress_) {
    // Choose the maps to consume.
    const bool using_map_set_a = transfer_count_ % 2 == 0;
    auto& stack_traces = using_map_set_a ? stack_traces_a_ : stack_traces_b_;
    const auto& perfbuf_name = using_map_set_a ? kHistogramAName : kHistogramBName;
    active_sample_count_idx_ = using_map_set_a ? kSampleCountAIdx : kSampleCountBIdx;

    const auto setup_start = std::chrono::steady_clock::now();

    // Read out the perf buffer that contains the histogram for this iteration.
    // TODO(jps): change PollPerfBuffer() to use std::chrono.
    constexpr int kPollTimeoutMS = 0;
    const auto poll_status = bcc_->PollPerfBuffer(perfbuf_name, kPollTimeoutMS);
    LOG_IF(ERROR, !poll_status.ok()) << poll_status.msg();

    ++transfer_count_;

    // Tell BPF to switch to the other map set immediately; continuation slices read/clear
    // active_stack_traces_ without incrementing transfer_count_ again until sweep completion.
    const auto map_status = profiler_state_->SetValue(kTransferCountIdx, transfer_count_);
    LOG_IF(ERROR, !map_status.ok()) << "Error writing transfer_count_: " << map_status.msg();

    active_num_stack_traces_sampled_ =
        profiler_state_->GetValue(active_sample_count_idx_).ValueOr(0);
    CheckProfilerState(active_num_stack_traces_sampled_);

    // Reset the sample count for the consumed map set in BPF.
    PX_UNUSED(profiler_state_->SetValue(active_sample_count_idx_, 0));

    BeginSweep(stack_traces.get(), AdjustedSteadyClockNowNS());
    const auto setup_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - setup_start)
                              .count();
    active_sweep_work_ms_ += static_cast<uint64_t>(std::max<int64_t>(0, setup_ms));
  }

  if (!AdvanceSweepSlice(ctx, FLAGS_stirling_profiler_max_sweep_ms)) {
    constexpr auto kContinuationPeriod = std::chrono::milliseconds{10};
    sampling_freq_mgr_.set_period(kContinuationPeriod);
    return;
  }

  sampling_freq_mgr_.set_period(sampling_period_);
  EmitSweepRecords(data_table);
}

void PerfProfileConnector::CheckProfilerState(const uint64_t num_stack_traces) {
  const uint64_t error_code =
      profiler_state_->GetValue(kErrorStatusIdx).ValueOr(kPerfProfilerStatusOk);

  // Set max overflow count non-zero because, during pem startup, the profiler transfer data
  // method can get starved; i.e. we do expect a few overflow count errors during bringup.
  constexpr int64_t max_overflow_error_count = 10;
  constexpr int64_t max_map_read_error_count = 0;
  DCHECK_LE(profiler_state_overflow_counter_.Value(), max_overflow_error_count);
  DCHECK_LE(profiler_state_map_read_error_counter_.Value(), max_map_read_error_count);

  switch (error_code) {
    case kOverflowError: {
      // overflow_ratio is actual:expected. That is, the actual number of stack traces sampled
      // vs. the expected number of stack traces. We keep its max value in the gauge.
      const double overflow_ratio =
          static_cast<double>(num_stack_traces) / static_cast<double>(expected_stack_traces_);
      if (overflow_ratio > profiler_state_overflow_gauge_.Value()) {
        profiler_state_overflow_gauge_.Set(overflow_ratio);
      }

      // Compute the increment to profiler_transfer_data_counter_ such that the counter value is
      // equal to the total number of transfer data invocations.
      const double current_transfer_counter = profiler_transfer_data_counter_.Value();
      const double transfer_count_increment = transfer_count_ - current_transfer_counter;

      // Track the total number of overflows and the total number of transfer data invocations.
      profiler_transfer_data_counter_.Increment(transfer_count_increment);
      profiler_state_overflow_counter_.Increment();
      break;
    }
    case kMapReadFailureError: {
      profiler_state_map_read_error_counter_.Increment();
      break;
    }
  }
  // Reset the BPF map to its default value so that each occurrence
  // can be detected.
  if (error_code != kPerfProfilerStatusOk) {
    PX_UNUSED(profiler_state_->SetValue(kErrorStatusIdx, kPerfProfilerStatusOk));
  }
}

void PerfProfileConnector::TransferDataImpl(ConnectorContext* ctx) {
  if (!FLAGS_stirling_enable_perf_profiler || !bpf_initialized_) {
    return;
  }

  DCHECK_EQ(data_tables_.size(), 1U);

  auto* data_table = data_tables_[0];

  if (data_table == nullptr) {
    return;
  }

  ProcessBPFStackTraces(ctx, data_table);
  if (sweep_in_progress_) {
    return;
  }

  // Cleanup the symbolizer so we don't leak memory.
  proc_tracker_.Update(ctx->GetUPIDs());
  CleanupSymbolizers(proc_tracker_.deleted_upids());

  if (FLAGS_stirling_profiler_cache_symbols) {
    const auto* u_sym = static_cast<const CachingSymbolizer*>(u_symbolizer_.get());
    const auto* k_sym = static_cast<const CachingSymbolizer*>(k_symbolizer_.get());
    profiler_symcache_entries_gauge_.Set(
        static_cast<double>(u_sym->GetNumberOfSymbolsCached() + k_sym->GetNumberOfSymbolsCached()));
  }

  stats_.Increment(StatKey::kBPFMapSwitchoverEvent, 1);

  LOG(INFO) << absl::Substitute(
      "PerfProfileConnector sweep finished in $0 ms (slices=$1, raw_keys=$2, "
      "symbolic_stacks=$3, upids_looked_up=$4, symbolizers_created=$5, create_ms=$6, "
      "lookup_ms=$7, max_lookup_ms=$8, release_user_symcaches=$9)",
      active_sweep_work_ms_, last_sweep_slices_, last_raw_keys_count_, last_symbolic_histo_count_,
      last_upids_looked_up_, last_symbolizers_created_, last_symbolizer_create_ms_,
      last_symbol_lookup_ms_, last_max_symbol_lookup_ms_,
      FLAGS_stirling_profiler_release_user_symcaches_after_iter);

  if (completed_sweeps_count_ % std::max<uint32_t>(1U, stats_log_interval_) == 0) {
    PrintStats();
  }
}

void PerfProfileConnector::PrintStats() const {
  LOG(INFO) << "PerfProfileConnector statistics: " << stats_.Print();
  if (FLAGS_stirling_profiler_cache_symbols) {
    auto u_symbolizer = static_cast<CachingSymbolizer*>(u_symbolizer_.get());
    auto k_symbolizer = static_cast<CachingSymbolizer*>(k_symbolizer_.get());
    const uint64_t u_hits = u_symbolizer->stat_hits();
    const uint64_t k_hits = k_symbolizer->stat_hits();
    const uint64_t u_accesses = u_symbolizer->stat_accesses();
    const uint64_t k_accesses = k_symbolizer->stat_accesses();
    const uint64_t u_num_symbols = u_symbolizer->GetNumberOfSymbolsCached();
    const uint64_t k_num_symbols = k_symbolizer->GetNumberOfSymbolsCached();
    const double u_hit_rate =
        u_accesses == 0 ? 0 : 100.0 * static_cast<double>(u_hits) / static_cast<double>(u_accesses);
    const double k_hit_rate =
        k_accesses == 0 ? 0 : 100.0 * static_cast<double>(k_hits) / static_cast<double>(k_accesses);
    LOG(INFO) << absl::Substitute(
        "PerfProfileConnector u_symbolizer num_symbols_cached=$0 hits=$1 accesses=$2 hit_rate=$3",
        u_num_symbols, u_hits, u_accesses, u_hit_rate);
    LOG(INFO) << absl::Substitute(
        "PerfProfileConnector k_symbolizer num_symbols_cached=$0 hits=$1 accesses=$2 hit_rate=$3",
        k_num_symbols, k_hits, k_accesses, k_hit_rate);
  }
}

}  // namespace stirling
}  // namespace px
