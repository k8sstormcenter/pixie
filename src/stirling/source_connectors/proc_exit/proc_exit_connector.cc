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

#include "src/stirling/source_connectors/proc_exit/proc_exit_connector.h"

#include <signal.h>

#include <cstring>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/strip.h>

#include "src/common/base/base.h"
#include "src/common/metrics/metrics.h"
#include "src/common/system/config.h"
#include "src/stirling/bpf_tools/bcc_wrapper.h"
#include "src/stirling/bpf_tools/macros.h"
#include "src/stirling/bpf_tools/utils.h"
#include "src/stirling/source_connectors/proc_exit/bcc_bpf_intf/proc_exit.h"
#include "src/stirling/utils/detect_application.h"
#include "src/stirling/utils/proc_tracker.h"

DEFINE_bool(stirling_proc_storm_breaker_enabled,
            gflags::BoolFromEnv("PL_STIRLING_PROC_STORM_BREAKER_ENABLED", true),
            "Enable in-BPF per-cgroup process storm breaker before perf_submit.");
DEFINE_uint64(stirling_proc_storm_two_factor_per_min,
              gflags::Uint64FromEnv("PL_STIRLING_PROC_STORM_TWO_FACTOR_PER_MIN",
                                    PROC_STORM_DEFAULT_TWO_FACTOR_PER_MIN),
              "Per-cgroup 60s fork+exec threshold when distinct binaries <= 4.");
DEFINE_uint64(stirling_proc_storm_hard_cap_per_min,
              gflags::Uint64FromEnv("PL_STIRLING_PROC_STORM_HARD_CAP_PER_MIN",
                                    PROC_STORM_DEFAULT_HARD_CAP_PER_MIN),
              "Per-cgroup 60s unconditional fork+exec storm cap regardless of binary diversity.");
DEFINE_uint64(stirling_proc_storm_sample_modulo,
              gflags::Uint64FromEnv("PL_STIRLING_PROC_STORM_SAMPLE_MODULO",
                                    PROC_STORM_DEFAULT_SAMPLE_MODULO),
              "Sample 1-in-N fork and exit events when a cgroup trips the storm breaker.");

OBJ_STRVIEW(proc_exit_trace_bcc_script, proc_exit_trace);

namespace px {
namespace stirling {
namespace proc_exit_tracer {

constexpr uint32_t kPerfBufferPerCPUSizeBytes = 128 * 1024;
constexpr uint32_t kForkPerfBufferPerCPUSizeBytes = 1024 * 1024;
constexpr uint32_t kCgroupPerfBufferPerCPUSizeBytes = 256 * 1024;

const auto kTracepointSpecs = MakeArray<bpf_tools::TracepointSpec>({
    {std::string("sched:sched_process_exec"), std::string("tracepoint__sched__sched_process_exec")},
    {std::string("sched:sched_process_exit"), std::string("tracepoint__sched__sched_process_exit")},
    {std::string("task:task_newtask"), std::string("tracepoint__task__task_newtask")},
    {std::string("cgroup:cgroup_mkdir"), std::string("tracepoint__cgroup__cgroup_mkdir")},
    {std::string("cgroup:cgroup_rmdir"), std::string("tracepoint__cgroup__cgroup_rmdir")},
});

const auto kProbeSpecs = MakeArray<bpf_tools::KProbeSpec>({
    {"wake_up_new_task", bpf_tools::BPFProbeAttachType::kEntry, "probe_wake_up_new_task",
     /*is_syscall*/ false},
});

void HandleProcExitEvent(void* cb_cookie, void* data, int /*data_size*/) {
  auto* connector = reinterpret_cast<ProcExitConnector*>(cb_cookie);
  auto* event = reinterpret_cast<struct proc_exit_event_t*>(data);
  connector->AcceptProcExitEvent(*event);
}

void HandleProcForkEvent(void* cb_cookie, void* data, int /*data_size*/) {
  auto* connector = reinterpret_cast<ProcExitConnector*>(cb_cookie);
  auto* event = reinterpret_cast<struct proc_fork_event_t*>(data);
  connector->AcceptProcForkEvent(*event);
}

void HandleCgroupEvent(void* cb_cookie, void* data, int /*data_size*/) {
  auto* connector = reinterpret_cast<ProcExitConnector*>(cb_cookie);
  auto* event = reinterpret_cast<struct cgroup_event_t*>(data);
  connector->AcceptCgroupEvent(*event);
}

void HandleCgroupEventLoss(void* cb_cookie, uint64_t lost) {
  DCHECK(cb_cookie != nullptr);
  static_cast<ProcExitConnector*>(cb_cookie)->AcceptCgroupEventLoss(lost);
}

void HandleProcExitEventLoss(void* cb_cookie, uint64_t lost) {
  DCHECK(cb_cookie != nullptr);
  static_cast<ProcExitConnector*>(cb_cookie)->AcceptProcExitEventLoss(lost);
}

void HandleProcForkEventLoss(void* cb_cookie, uint64_t lost) {
  auto* connector = reinterpret_cast<ProcExitConnector*>(cb_cookie);
  connector->AcceptProcForkEventLoss(lost);
}

// Use char array to meet the user's interface, which expects std::string.
constexpr char kJavaProcCrashedCounter[] = "java_proc_crashed";
constexpr char kJavaProcCrashedWithProfilerCounter[] = "java_proc_crashed_with_profiler";
constexpr char kJavaProcCrashedWithoutProfilerCounter[] = "java_proc_crashed_without_profiler";
constexpr char kProcExitEventLossCounter[] = "proc_exit_events_lost";
constexpr char kProcForkEventsLostCounter[] = "proc_fork_events_lost";
constexpr char kCgroupEventLossCounter[] = "cgroup_events_lost";
constexpr char kProcExitCgroupThrottledCounter[] = "proc_exit_cgroup_throttled";
constexpr char kProcForkCgroupThrottledCounter[] = "proc_fork_cgroup_throttled";
constexpr char kProcExitCachedCgroupsGauge[] = "proc_exit_cached_cgroups";
constexpr char kProcExitCgroupCapEvictionsCounter[] = "proc_exit_cgroup_cap_evictions_total";

ProcExitConnector::ProcExitConnector(std::string_view name)
    : BCCSourceConnector(name, kTables),
      cgroup_root_path_(system::Config::GetInstance().sysfs_path() / "cgroup"),
      java_proc_crashed_counter_(
          BuildCounter(kJavaProcCrashedCounter, "Count of the crashed Java processes")),
      java_proc_crashed_with_profiler_counter_(BuildCounter(
          kJavaProcCrashedWithProfilerCounter,
          "Count of the crashed Java processes that also had profiler agent attached")),
      java_proc_crashed_without_profiler_counter_(
          BuildCounter(kJavaProcCrashedWithoutProfilerCounter,
                       "Count of the crashed Java processes that hadn't attached profiler agent")),
      proc_exit_event_loss_counter_(BuildCounter(
          kProcExitEventLossCounter, "Count of kernel perf buffer lost proc_exit events")),
      proc_fork_events_lost_counter_(
          BuildCounter(kProcForkEventsLostCounter, "Count of the lost process creation events")),
      cgroup_event_loss_counter_(
          BuildCounter(kCgroupEventLossCounter, "Count of kernel perf buffer lost cgroup events")),
      proc_exit_cgroup_throttled_family_(BuildCounterFamily(
          kProcExitCgroupThrottledCounter, "Count of proc_exit events throttled in-BPF by cgroup")),
      proc_fork_cgroup_throttled_family_(BuildCounterFamily(
          kProcForkCgroupThrottledCounter, "Count of proc_fork events throttled in-BPF by cgroup")),
      proc_exit_cached_cgroups_gauge_(
          BuildGauge(kProcExitCachedCgroupsGauge,
                     "Current number of tracked cgroup paths in ProcExitConnector")),
      cgroup_cap_evictions_counter_(BuildCounter(
          kProcExitCgroupCapEvictionsCounter,
          "Count of last-resort cap evictions from ProcExitConnector::cgroup_paths_")) {}

void ProcExitConnector::AcceptProcExitEvent(const struct proc_exit_event_t& event) {
  events_.push_back(event);
}

void ProcExitConnector::AcceptProcForkEvent(const struct proc_fork_event_t& event) {
  fork_events_.push_back(event);
}

void ProcExitConnector::AcceptCgroupEvent(const struct cgroup_event_t& event) {
  cgroup_events_.push_back(event);
}

void ProcExitConnector::AcceptProcExitEventLoss(uint64_t lost) {
  proc_exit_event_loss_counter_.Increment(static_cast<double>(lost));
  RecordPerfBufferEventsLost("proc_exit_tracer", "proc_exit_events", lost);
}

void ProcExitConnector::AcceptProcForkEventLoss(uint64_t lost) {
  proc_fork_events_lost_counter_.Increment(lost);
  RecordPerfBufferEventsLost("proc_exit_tracer", "proc_fork_events", lost);
}

void ProcExitConnector::AcceptCgroupEventLoss(uint64_t lost) {
  cgroup_event_loss_counter_.Increment(static_cast<double>(lost));
  RecordPerfBufferEventsLost("proc_exit_tracer", "cgroup_events", lost);
}

Status ProcExitConnector::InitImpl() {
  sampling_freq_mgr_.set_period(kSamplingPeriod);
  push_freq_mgr_.set_period(kPushPeriod);

  PX_RETURN_IF_ERROR(bcc_->InitBPFProgram(proc_exit_trace_bcc_script));

  auto control_table = bpf_tools::WrappedBCCPerCPUArrayTable<uint64_t>::Create(
      bcc_.get(), kProcExitControlValuesArrayName);
  // Writes exit_code_offset to BPF array. Note that the other offsets are injected into BCC code
  // through macros.
  const auto& offset_opt = bpf_tools::BCCWrapper::task_struct_offsets_opt();
  if (offset_opt.has_value()) {
    LOG(INFO) << absl::Substitute(
        "Writing exit_code's offset to BPF array: offset=$0 bpf_array=$1 index=$2",
        offset_opt.value().exit_code_offset, kProcExitControlValuesArrayName,
        TASK_STRUCT_EXIT_CODE_OFFSET_INDEX);
    PX_RETURN_IF_ERROR(control_table->SetValues(TASK_STRUCT_EXIT_CODE_OFFSET_INDEX,
                                                offset_opt.value().exit_code_offset));
  }
  PX_RETURN_IF_ERROR(control_table->SetValues(PROC_STORM_TWO_FACTOR_THRESHOLD_INDEX,
                                              FLAGS_stirling_proc_storm_two_factor_per_min));
  PX_RETURN_IF_ERROR(control_table->SetValues(PROC_STORM_HARD_CAP_THRESHOLD_INDEX,
                                              FLAGS_stirling_proc_storm_hard_cap_per_min));
  PX_RETURN_IF_ERROR(control_table->SetValues(PROC_STORM_SAMPLE_MODULO_INDEX,
                                              FLAGS_stirling_proc_storm_sample_modulo));
  PX_RETURN_IF_ERROR(control_table->SetValues(
      PROC_STORM_BREAKER_ENABLED_INDEX, FLAGS_stirling_proc_storm_breaker_enabled ? 1ULL : 0ULL));

  cgroup_storm_map_ = bpf_tools::WrappedBCCMap<uint64_t, struct cgroup_storm_state_t>::Create(
      bcc_.get(), kCgroupStormMapName);

  const auto perf_buffer_specs = MakeArray<bpf_tools::PerfBufferSpec>({
      {"proc_exit_events", HandleProcExitEvent, HandleProcExitEventLoss, this,
       kPerfBufferPerCPUSizeBytes, bpf_tools::PerfBufferSizeCategory::kControl},
      {"proc_fork_events", HandleProcForkEvent, HandleProcForkEventLoss, this,
       kForkPerfBufferPerCPUSizeBytes, bpf_tools::PerfBufferSizeCategory::kControl},
      {"cgroup_events", HandleCgroupEvent, HandleCgroupEventLoss, this,
       kCgroupPerfBufferPerCPUSizeBytes, bpf_tools::PerfBufferSizeCategory::kControl},
  });

  PX_RETURN_IF_ERROR(bcc_->AttachTracepoints(kTracepointSpecs));
  PX_RETURN_IF_ERROR(bcc_->AttachKProbes(kProbeSpecs));
  PX_RETURN_IF_ERROR(bcc_->OpenPerfBuffers(perf_buffer_specs));

  return Status::OK();
}

namespace {

uint8_t GetExitSignal(uint32_t exit_code) { return exit_code & 0x7F; }

template <typename MapType>
void CompactCgroupMapIfSparse(MapType* map) {
  if (map->empty()) {
    MapType().swap(*map);
    return;
  }
  if (map->bucket_count() > 64 && map->size() * 4 < map->bucket_count()) {
    map->rehash(map->size());
  }
}

template <typename VecType>
void ClearStagingVector(VecType* vec) {
  if (vec->capacity() > 64) {
    VecType().swap(*vec);
  } else {
    vec->clear();
  }
}

bool HasAnyPositivePID(const std::filesystem::path& procs_file) {
  std::ifstream ifs(procs_file);
  if (!ifs.is_open()) {
    return false;
  }
  std::string line;
  while (std::getline(ifs, line)) {
    std::string_view trimmed = absl::StripAsciiWhitespace(line);
    if (trimmed.empty()) {
      continue;
    }
    int64_t pid = 0;
    if (absl::SimpleAtoi(trimmed, &pid) && pid > 0) {
      return true;
    }
  }
  return false;
}

}  // namespace

void ProcExitConnector::SyncCgroupStormMetrics() {
  if (cgroup_storm_map_ == nullptr) {
    return;
  }
  UpdateCgroupStormMetrics(cgroup_storm_map_->GetTableOffline(/*clear_table=*/false));
}

void ProcExitConnector::UpdateCgroupStormMetrics(
    const std::vector<std::pair<uint64_t, struct cgroup_storm_state_t>>& entries) {
  for (const auto& [cgroup_id, state] : entries) {
    if (state.throttled_exits == 0 && state.throttled_forks == 0 &&
        !cgroup_storm_tracking_.contains(cgroup_id)) {
      continue;
    }

    auto& track = cgroup_storm_tracking_[cgroup_id];
    if (track.label.empty()) {
      auto path_it = cgroup_paths_.find(cgroup_id);
      if (path_it != cgroup_paths_.end() && !path_it->second.path.empty()) {
        track.label = path_it->second.path;
      } else {
        track.label = absl::StrCat(cgroup_id);
      }
    }

    const uint64_t exit_delta = (state.throttled_exits >= track.last_bpf_throttled_exits)
                                    ? (state.throttled_exits - track.last_bpf_throttled_exits)
                                    : state.throttled_exits;
    const uint64_t fork_delta = (state.throttled_forks >= track.last_bpf_throttled_forks)
                                    ? (state.throttled_forks - track.last_bpf_throttled_forks)
                                    : state.throttled_forks;
    track.last_bpf_throttled_exits = state.throttled_exits;
    track.last_bpf_throttled_forks = state.throttled_forks;

    if (exit_delta > 0) {
      track.total_throttled_exits += exit_delta;
      auto& counter = proc_exit_cgroup_throttled_family_.Add({{"cgroup", track.label}});
      track.exit_counter = &counter;
      counter.Increment(static_cast<double>(exit_delta));
    }
    if (fork_delta > 0) {
      track.total_throttled_forks += fork_delta;
      auto& counter = proc_fork_cgroup_throttled_family_.Add({{"cgroup", track.label}});
      track.fork_counter = &counter;
      counter.Increment(static_cast<double>(fork_delta));
    }
  }

  if (max_tracked_storm_cgroups_ > 0 &&
      cgroup_storm_tracking_.size() > max_tracked_storm_cgroups_) {
    absl::flat_hash_set<uint64_t> active_cgroups;
    active_cgroups.reserve(entries.size());
    for (const auto& [cgroup_id, _] : entries) {
      active_cgroups.insert(cgroup_id);
    }
    std::vector<prometheus::Counter*> evicted_exit_counters;
    std::vector<prometheus::Counter*> evicted_fork_counters;
    for (auto it = cgroup_storm_tracking_.begin(); it != cgroup_storm_tracking_.end();) {
      if (!active_cgroups.contains(it->first)) {
        if (it->second.exit_counter != nullptr) {
          evicted_exit_counters.push_back(it->second.exit_counter);
        }
        if (it->second.fork_counter != nullptr) {
          evicted_fork_counters.push_back(it->second.fork_counter);
        }
        cgroup_storm_tracking_.erase(it++);
      } else {
        ++it;
      }
    }
    if (!evicted_exit_counters.empty() || !evicted_fork_counters.empty()) {
      absl::flat_hash_set<prometheus::Counter*> seen_exit_counters;
      absl::flat_hash_set<prometheus::Counter*> seen_fork_counters;
      for (const auto& [_, track] : cgroup_storm_tracking_) {
        if (track.exit_counter != nullptr) {
          seen_exit_counters.insert(track.exit_counter);
        }
        if (track.fork_counter != nullptr) {
          seen_fork_counters.insert(track.fork_counter);
        }
      }
      for (prometheus::Counter* counter : evicted_exit_counters) {
        if (seen_exit_counters.insert(counter).second) {
          proc_exit_cgroup_throttled_family_.Remove(counter);
        }
      }
      for (prometheus::Counter* counter : evicted_fork_counters) {
        if (seen_fork_counters.insert(counter).second) {
          proc_fork_cgroup_throttled_family_.Remove(counter);
        }
      }
    }
    CompactCgroupMapIfSparse(&cgroup_storm_tracking_);
  }
}

uint64_t ProcExitConnector::ThrottledExitCountForCgroup(uint64_t cgroup_id) const {
  auto it = cgroup_storm_tracking_.find(cgroup_id);
  return it == cgroup_storm_tracking_.end() ? 0 : it->second.total_throttled_exits;
}

uint64_t ProcExitConnector::ThrottledForkCountForCgroup(uint64_t cgroup_id) const {
  auto it = cgroup_storm_tracking_.find(cgroup_id);
  return it == cgroup_storm_tracking_.end() ? 0 : it->second.total_throttled_forks;
}

std::string ProcExitConnector::CgroupLabel(uint64_t cgroup_id) const {
  auto track_it = cgroup_storm_tracking_.find(cgroup_id);
  if (track_it != cgroup_storm_tracking_.end() && !track_it->second.label.empty()) {
    return track_it->second.label;
  }
  auto path_it = cgroup_paths_.find(cgroup_id);
  if (path_it != cgroup_paths_.end() && !path_it->second.path.empty()) {
    return path_it->second.path;
  }
  return absl::StrCat(cgroup_id);
}

ProcExitConnector::CgroupDirState ProcExitConnector::CheckCgroupPathState(
    std::string_view rel_path) const {
  if (rel_path.empty()) {
    return CgroupDirState::kUnverifiable;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(cgroup_root_path_, ec)) {
    return CgroupDirState::kUnverifiable;
  }
  const std::string_view stripped = absl::StripPrefix(rel_path, "/");
  const std::filesystem::path candidates[] = {
      cgroup_root_path_ / stripped,
      cgroup_root_path_ / "pids" / stripped,
      cgroup_root_path_ / "cpu" / stripped,
      cgroup_root_path_ / "cpu,cpuacct" / stripped,
  };
  bool any_dir_exists = false;
  for (const auto& dir : candidates) {
    ec.clear();
    if (!std::filesystem::is_directory(dir, ec)) {
      continue;
    }
    any_dir_exists = true;
    if (HasAnyPositivePID(dir / "cgroup.procs") || HasAnyPositivePID(dir / "tasks")) {
      return CgroupDirState::kLiveNonEmpty;
    }
  }
  if (!any_dir_exists) {
    return CgroupDirState::kDeadOrEmpty;
  }
  return CgroupDirState::kDeadOrEmpty;
}

size_t ProcExitConnector::PruneDeadCgroups() {
  size_t pruned = 0;
  for (auto iter = cgroup_paths_.begin(); iter != cgroup_paths_.end();) {
    if (CheckCgroupPathState(iter->second.path) == CgroupDirState::kDeadOrEmpty) {
      cgroup_paths_.erase(iter++);
      ++pruned;
    } else {
      ++iter;
    }
  }

  if (max_tracked_cgroups_ > 0 && cgroup_paths_.size() > max_tracked_cgroups_) {
    for (auto order_it = cgroup_path_order_.begin();
         order_it != cgroup_path_order_.end() && cgroup_paths_.size() > max_tracked_cgroups_;
         ++order_it) {
      const auto [evict_id, evict_seq] = *order_it;
      auto it = cgroup_paths_.find(evict_id);
      if (it == cgroup_paths_.end() || it->second.seq != evict_seq) {
        continue;
      }
      if (CheckCgroupPathState(it->second.path) == CgroupDirState::kLiveNonEmpty) {
        continue;
      }
      cgroup_paths_.erase(it);
      cgroup_cap_evictions_counter_.Increment();
      ++pruned;
    }
  }

  std::deque<std::pair<uint64_t, uint64_t>> live_order;
  for (const auto& [id, seq] : cgroup_path_order_) {
    auto it = cgroup_paths_.find(id);
    if (it != cgroup_paths_.end() && it->second.seq == seq) {
      live_order.emplace_back(id, seq);
    }
  }
  live_order.shrink_to_fit();
  cgroup_path_order_.swap(live_order);
  CompactCgroupMapIfSparse(&cgroup_paths_);
  proc_exit_cached_cgroups_gauge_.Set(static_cast<double>(cgroup_paths_.size()));
  return pruned;
}

void ProcExitConnector::TransferDataImpl(ConnectorContext* ctx) {
  DCHECK(data_tables_.size() == 1) << "Expect only one data table for proc_exit tracer";
  ++transfer_ticks_;

  if (!removed_cgroups_.empty()) {
    for (uint64_t cgroup_id : removed_cgroups_) {
      auto it = cgroup_paths_.find(cgroup_id);
      if (it != cgroup_paths_.end() &&
          CheckCgroupPathState(it->second.path) != CgroupDirState::kLiveNonEmpty) {
        cgroup_paths_.erase(it);
      }
    }
    std::vector<uint64_t>().swap(removed_cgroups_);
    CompactCgroupMapIfSparse(&cgroup_paths_);
  }

  bcc_->PollPerfBuffers();

  for (const auto& event : cgroup_events_) {
    if (event.removed) {
      removed_cgroups_.push_back(event.cgroup_id);
    } else {
      const uint64_t seq = ++next_cgroup_seq_;
      cgroup_paths_[event.cgroup_id] =
          TrackedCgroupPath{std::string(event.path, strnlen(event.path, sizeof(event.path))), seq};
      cgroup_path_order_.emplace_back(event.cgroup_id, seq);
    }
  }
  ClearStagingVector(&cgroup_events_);

  if (transfer_ticks_ % kCgroupExistenceSweepTicks == 0 ||
      (max_tracked_cgroups_ > 0 && cgroup_paths_.size() > max_tracked_cgroups_)) {
    PruneDeadCgroups();
  } else {
    proc_exit_cached_cgroups_gauge_.Set(static_cast<double>(cgroup_paths_.size()));
  }

  SyncCgroupStormMetrics();

  for (const auto& event : fork_events_) {
    ctx->AddProcessParent(event.upid.ToMetadataUPID(ctx->GetASID()),
                          event.parent_upid.ToMetadataUPID(ctx->GetASID()));
  }
  ClearStagingVector(&fork_events_);

  DataTable* data_table = data_tables_[0];
  for (auto& event : events_) {
    event.timestamp_ns = ConvertToRealTime(event.timestamp_ns);
    DataTable::RecordBuilder<&kProcExitEventsTable> r(data_table, event.timestamp_ns);
    r.Append<proc_exit_tracer::kTimeIdx>(event.timestamp_ns);
    md::UPID upid(ctx->GetASID(), event.upid.pid, event.upid.start_time_ticks);
    auto cgroup_path_it = cgroup_paths_.find(event.cgroup_id);
    ctx->AddProcessCgroup(upid, event.cgroup_id,
                          cgroup_path_it == cgroup_paths_.end() ? "" : cgroup_path_it->second.path);
    r.Append<proc_exit_tracer::kUPIDIdx>(upid.value());
    // Exit code and signals are encoded in the exit_code field of the task_struct of the process.
    // See the description below:
    // https://unix.stackexchange.com/questions/99112/default-exit-code-when-process-is-terminated
    r.Append<proc_exit_tracer::kExitCodeIdx>(event.exit_code >> 8);
    r.Append<proc_exit_tracer::kSignalIdx>(GetExitSignal(event.exit_code));
    r.Append<proc_exit_tracer::kCommIdx>(
        std::string(event.comm, strnlen(event.comm, sizeof(event.comm))));

    UpdateCrashedJavaProcCounters(ctx->GetASID(), event, ctx->GetPIDInfoMap());
  }
  ClearStagingVector(&events_);
}

void ProcExitConnector::UpdateCrashedJavaProcCounters(
    uint32_t asid, const proc_exit_event_t& event,
    const absl::flat_hash_map<md::UPID, md::PIDInfoPtr>& upid_pid_info_map) {
  const uint8_t exit_signal = GetExitSignal(event.exit_code);

  const bool is_sig_abrt = exit_signal == SIGABRT;
  const bool is_sig_segv = exit_signal == SIGSEGV;
  const bool is_sig_fpe = exit_signal == SIGFPE;
  const bool is_sig_ill = exit_signal == SIGILL;
  const bool is_sig_bus = exit_signal == SIGBUS;
  const bool is_crash = is_sig_abrt || is_sig_segv || is_sig_fpe || is_sig_ill || is_sig_bus;

  if (!is_crash) {
    // Normal exits are ignored.
    return;
  }

  md::UPID md_upid = event.upid.ToMetadataUPID(asid);
  auto iter = upid_pid_info_map.find(md_upid);
  if (
      // Don't track any non-K8s process. upid_pid_info_map was obtained from K8s metadata, which
      // indicates whether or not a process is managed by K8s.
      iter == upid_pid_info_map.end() ||
      // Missing PIDInfo
      iter->second == nullptr) {
    return;
  }
  const md::PIDInfo& pid_info = *iter->second;
  if (DetectApplication(pid_info.exe_path()) != Application::kJava) {
    return;
  }

  java_proc_crashed_counter_.Increment();
  monitor_.NotifyJavaProcessCrashed(event.upid);

  if (JavaProfilingProcTracker::GetSingleton()->upids().contains(event.upid)) {
    java_proc_crashed_with_profiler_counter_.Increment();
  } else {
    java_proc_crashed_without_profiler_counter_.Increment();
  }
}

}  // namespace proc_exit_tracer
}  // namespace stirling
}  // namespace px
