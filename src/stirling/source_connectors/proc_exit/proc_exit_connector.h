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

#include <prometheus/counter.h>
#include <prometheus/family.h>
#include <prometheus/gauge.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "src/stirling/bpf_tools/bcc_wrapper.h"
#include "src/stirling/core/source_connector.h"
#include "src/stirling/source_connectors/proc_exit/bcc_bpf_intf/proc_exit.h"
#include "src/stirling/source_connectors/proc_exit/proc_exit_events_table.h"
#include "src/stirling/utils/monitor.h"

DECLARE_bool(stirling_proc_storm_breaker_enabled);
DECLARE_uint64(stirling_proc_storm_two_factor_per_min);
DECLARE_uint64(stirling_proc_storm_hard_cap_per_min);
DECLARE_uint64(stirling_proc_storm_sample_modulo);

namespace px {
namespace stirling {
namespace proc_exit_tracer {

void HandleProcExitEventLoss(void* cb_cookie, uint64_t lost);
void HandleCgroupEventLoss(void* cb_cookie, uint64_t lost);

// This connector is not registered yet, so it has no effect.
class ProcExitConnector : public BCCSourceConnector {
 public:
  static constexpr std::string_view kName = "proc_exit_tracer";

  static constexpr auto kSamplingPeriod = std::chrono::milliseconds{100};
  static constexpr auto kPushPeriod = std::chrono::milliseconds{1000};

  static constexpr auto kTables = MakeArray(kProcExitEventsTable);
  static constexpr size_t kMaxTrackedCgroups = 16384;
  static constexpr uint64_t kCgroupExistenceSweepTicks = 50;

  static std::unique_ptr<SourceConnector> Create(std::string_view name) {
    return std::unique_ptr<SourceConnector>(new ProcExitConnector(name));
  }

  ProcExitConnector() = delete;
  ~ProcExitConnector() override = default;

  void AcceptProcExitEvent(const struct proc_exit_event_t& event);
  void AcceptProcForkEvent(const struct proc_fork_event_t& event);
  void AcceptCgroupEvent(const struct cgroup_event_t& event);
  void AcceptProcExitEventLoss(uint64_t lost);
  double ProcExitEventLossCount() const { return proc_exit_event_loss_counter_.Value(); }
  void AcceptProcForkEventLoss(uint64_t lost);
  void AcceptCgroupEventLoss(uint64_t lost);
  double CgroupEventLossCount() const { return cgroup_event_loss_counter_.Value(); }
  size_t NumTrackedCgroups() const { return cgroup_paths_.size(); }
  size_t TrackedCgroupsBucketCount() const { return cgroup_paths_.bucket_count(); }
  double CgroupCapEvictionsCount() const { return cgroup_cap_evictions_counter_.Value(); }
  size_t PruneDeadCgroups();
  void SetCgroupRootPathForTesting(std::filesystem::path root) {
    cgroup_root_path_ = std::move(root);
  }
  void SetMaxTrackedCgroupsForTesting(size_t cap) { max_tracked_cgroups_ = cap; }
  void SetMaxTrackedStormCgroupsForTesting(size_t cap) { max_tracked_storm_cgroups_ = cap; }
  size_t NumTrackedStormCgroups() const { return cgroup_storm_tracking_.size(); }
  size_t TrackedStormCgroupsBucketCount() const { return cgroup_storm_tracking_.bucket_count(); }

  void SyncCgroupStormMetrics();
  void UpdateCgroupStormMetrics(
      const std::vector<std::pair<uint64_t, struct cgroup_storm_state_t>>& entries);
  uint64_t ThrottledExitCountForCgroup(uint64_t cgroup_id) const;
  uint64_t ThrottledForkCountForCgroup(uint64_t cgroup_id) const;
  std::string CgroupLabel(uint64_t cgroup_id) const;

 protected:
  explicit ProcExitConnector(std::string_view name);

  Status InitImpl() override;
  void TransferDataImpl(ConnectorContext* ctx) override;
  Status StopImpl() override { return Status::OK(); }

 private:
  struct CgroupStormTracking {
    uint64_t last_bpf_throttled_exits = 0;
    uint64_t last_bpf_throttled_forks = 0;
    uint64_t total_throttled_exits = 0;
    uint64_t total_throttled_forks = 0;
    std::string label;
    prometheus::Counter* exit_counter = nullptr;
    prometheus::Counter* fork_counter = nullptr;
  };

  enum class CgroupDirState {
    kLiveNonEmpty,
    kDeadOrEmpty,
    kUnverifiable,
  };

  struct TrackedCgroupPath {
    std::string path;
    uint64_t seq = 0;
  };

  static constexpr size_t kMaxTrackedStormCgroups = 4096;

  CgroupDirState CheckCgroupPathState(std::string_view rel_path) const;
  std::vector<struct proc_exit_event_t> events_;
  std::vector<struct proc_fork_event_t> fork_events_;
  std::vector<struct cgroup_event_t> cgroup_events_;
  absl::flat_hash_map<uint64_t, TrackedCgroupPath> cgroup_paths_;
  std::deque<std::pair<uint64_t, uint64_t>> cgroup_path_order_;
  uint64_t next_cgroup_seq_ = 0;
  uint64_t transfer_ticks_ = 0;
  size_t max_tracked_cgroups_ = kMaxTrackedCgroups;
  size_t max_tracked_storm_cgroups_ = kMaxTrackedStormCgroups;
  std::filesystem::path cgroup_root_path_;
  std::vector<uint64_t> removed_cgroups_;
  std::unique_ptr<bpf_tools::WrappedBCCMap<uint64_t, struct cgroup_storm_state_t>>
      cgroup_storm_map_;
  absl::flat_hash_map<uint64_t, CgroupStormTracking> cgroup_storm_tracking_;

 private:
  // Update counters related to java process.
  void UpdateCrashedJavaProcCounters(
      uint32_t asid, const proc_exit_event_t& event,
      const absl::flat_hash_map<md::UPID, md::PIDInfoPtr>& upid_pid_info_map);

  prometheus::Counter& java_proc_crashed_counter_;
  prometheus::Counter& java_proc_crashed_with_profiler_counter_;
  prometheus::Counter& java_proc_crashed_without_profiler_counter_;
  prometheus::Counter& proc_exit_event_loss_counter_;
  prometheus::Counter& proc_fork_events_lost_counter_;
  prometheus::Counter& cgroup_event_loss_counter_;
  prometheus::Family<prometheus::Counter>& proc_exit_cgroup_throttled_family_;
  prometheus::Family<prometheus::Counter>& proc_fork_cgroup_throttled_family_;
  prometheus::Gauge& proc_exit_cached_cgroups_gauge_;
  prometheus::Counter& cgroup_cap_evictions_counter_;
  StirlingMonitor& monitor_ = *StirlingMonitor::GetInstance();
};

}  // namespace proc_exit_tracer
}  // namespace stirling
}  // namespace px
