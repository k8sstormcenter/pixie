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

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "src/common/metrics/metrics.h"
#include "src/common/perf/tcmalloc.h"
#include "src/common/testing/testing.h"
#include "src/stirling/core/connector_context.h"
#include "src/stirling/core/data_tables.h"
#include "src/stirling/testing/common.h"

namespace px {
namespace stirling {
namespace proc_exit_tracer {

using ::px::stirling::testing::RecordBatchSizeIs;

namespace {

absl::flat_hash_map<std::string, double> CollectLabeledCounterValues(const std::string& metric_name,
                                                                     const std::string& label_key) {
  absl::flat_hash_map<std::string, double> out;
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name != metric_name) {
      continue;
    }
    for (const auto& metric : family.metric) {
      for (const auto& label : metric.label) {
        if (label.name == label_key) {
          out[label.value] = metric.counter.value;
        }
      }
    }
  }
  return out;
}

}  // namespace

TEST(ProcExitConnectorUnitTest, PerfBufferEventLossCounter) {
  TestOnlyResetMetricsRegistry();

  auto connector = ProcExitConnector::Create("test_proc_exit_loss");
  ASSERT_NE(nullptr, connector);
  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());

  EXPECT_DOUBLE_EQ(0.0, proc_connector->ProcExitEventLossCount());
  EXPECT_DOUBLE_EQ(0.0, proc_connector->CgroupEventLossCount());

  proc_connector->AcceptProcExitEventLoss(5);
  EXPECT_DOUBLE_EQ(5.0, proc_connector->ProcExitEventLossCount());

  HandleProcExitEventLoss(proc_connector, 12);
  EXPECT_DOUBLE_EQ(17.0, proc_connector->ProcExitEventLossCount());

  proc_connector->AcceptCgroupEventLoss(4);
  EXPECT_DOUBLE_EQ(4.0, proc_connector->CgroupEventLossCount());

  HandleCgroupEventLoss(proc_connector, 9);
  EXPECT_DOUBLE_EQ(13.0, proc_connector->CgroupEventLossCount());

  double exit_lost = 0.0;
  double cgroup_lost = 0.0;
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name == "proc_exit_events_lost" && !family.metric.empty()) {
      exit_lost = family.metric[0].counter.value;
    } else if (family.name == "cgroup_events_lost" && !family.metric.empty()) {
      cgroup_lost = family.metric[0].counter.value;
    }
  }
  EXPECT_DOUBLE_EQ(17.0, exit_lost);
  EXPECT_DOUBLE_EQ(13.0, cgroup_lost);
}

TEST(ProcExitConnectorUnitTest, UnterminatedCommBufferBoundedToMaxSize) {
  TestOnlyResetMetricsRegistry();

  auto connector = ProcExitConnector::Create("test_proc_exit_comm");
  ASSERT_NE(nullptr, connector);
  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());

  StandaloneContext context({md::UPID{0, 1, 1}});
  DataTables data_tables{ProcExitConnector::kTables};
  DataTable* data_table = data_tables.tables().front();
  connector->set_data_tables(data_tables.tables());

  auto unterminated_event = std::make_unique<proc_exit_event_t>();
  std::memset(unterminated_event.get(), 0, sizeof(proc_exit_event_t));
  unterminated_event->timestamp_ns = 1000;
  unterminated_event->upid.pid = 4242;
  unterminated_event->upid.start_time_ticks = 777;
  unterminated_event->exit_code = (3U << 8) | 9U;
  std::memset(unterminated_event->comm, 'A', sizeof(unterminated_event->comm));

  proc_connector->AcceptProcExitEvent(*unterminated_event);
  connector->TransferData(&context);

  types::ColumnWrapperRecordBatch result =
      testing::ExtractRecordsMatchingPID(data_table, kProcExitEventsTable.ColIndex("upid"), 4242);
  ASSERT_THAT(result, RecordBatchSizeIs(1));
  EXPECT_EQ(3, result[kExitCodeIdx]->Get<types::Int64Value>(0).val);
  EXPECT_EQ(9, result[kSignalIdx]->Get<types::Int64Value>(0).val);
  EXPECT_EQ(std::string(sizeof(unterminated_event->comm), 'A'),
            result[kCommIdx]->Get<types::StringValue>(0));
}

TEST(ProcExitConnectorUnitTest, CgroupStormMetricsDeltasLabelsAndLRUWrap) {
  TestOnlyResetMetricsRegistry();

  auto connector = ProcExitConnector::Create("test_proc_exit_storm_metrics");
  ASSERT_NE(nullptr, connector);
  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());

  StandaloneContext context({md::UPID{0, 1, 1}});
  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  // Register a known cgroup path for cgroup 101; leave cgroup 202 without a mkdir event so it
  // falls back to stringified cgroup_id; leave cgroup 303 benign (zero throttled events).
  cgroup_event_t mkdir_ev{};
  mkdir_ev.cgroup_id = 101;
  mkdir_ev.removed = false;
  std::snprintf(mkdir_ev.path, sizeof(mkdir_ev.path), "/kubepods/pod_storm_a");
  proc_connector->AcceptCgroupEvent(mkdir_ev);
  connector->TransferData(&context);

  cgroup_storm_state_t s101{};
  s101.throttled_exits = 42;
  s101.throttled_forks = 38;

  cgroup_storm_state_t s202{};
  s202.throttled_exits = 7;
  s202.throttled_forks = 0;

  cgroup_storm_state_t s303{};
  s303.curr_fork_exec = 5829;
  s303.curr_num_bins = 5;

  proc_connector->UpdateCgroupStormMetrics({{101, s101}, {202, s202}, {303, s303}});

  EXPECT_EQ(42U, proc_connector->ThrottledExitCountForCgroup(101));
  EXPECT_EQ(38U, proc_connector->ThrottledForkCountForCgroup(101));
  EXPECT_EQ("/kubepods/pod_storm_a", proc_connector->CgroupLabel(101));
  EXPECT_EQ(7U, proc_connector->ThrottledExitCountForCgroup(202));
  EXPECT_EQ(0U, proc_connector->ThrottledForkCountForCgroup(202));
  EXPECT_EQ("202", proc_connector->CgroupLabel(202));
  EXPECT_EQ(0U, proc_connector->ThrottledExitCountForCgroup(303));
  EXPECT_EQ(0U, proc_connector->ThrottledForkCountForCgroup(303));

  // Subsequent poll with monotonic increment on 101 and simulated LRU eviction/re-init (curr <
  // last) on 202.
  s101.throttled_exits = 50;
  s101.throttled_forks = 40;
  s202.throttled_exits = 3;
  proc_connector->UpdateCgroupStormMetrics({{101, s101}, {202, s202}, {303, s303}});

  EXPECT_EQ(50U, proc_connector->ThrottledExitCountForCgroup(101));
  EXPECT_EQ(40U, proc_connector->ThrottledForkCountForCgroup(101));
  EXPECT_EQ(10U, proc_connector->ThrottledExitCountForCgroup(202));

  const auto exit_metrics = CollectLabeledCounterValues("proc_exit_cgroup_throttled", "cgroup");
  EXPECT_DOUBLE_EQ(50.0, exit_metrics.at("/kubepods/pod_storm_a"));
  EXPECT_DOUBLE_EQ(10.0, exit_metrics.at("202"));
  EXPECT_FALSE(exit_metrics.contains("303"));

  const auto fork_metrics = CollectLabeledCounterValues("proc_fork_cgroup_throttled", "cgroup");
  EXPECT_DOUBLE_EQ(40.0, fork_metrics.at("/kubepods/pod_storm_a"));
  EXPECT_FALSE(fork_metrics.contains("202"));
  EXPECT_FALSE(fork_metrics.contains("303"));
}

namespace {

class RecordingCgroupContext : public StandaloneContext {
 public:
  RecordingCgroupContext() : StandaloneContext({md::UPID{0, 1, 1}}) {}

  void AddProcessCgroup(const md::UPID& /*upid*/, uint64_t cgroup_id,
                        const std::string& cgroup_path) override {
    seen_paths_[cgroup_id] = cgroup_path;
  }

  std::string PathFor(uint64_t cgroup_id) const {
    auto it = seen_paths_.find(cgroup_id);
    return it == seen_paths_.end() ? "" : it->second;
  }

 private:
  absl::flat_hash_map<uint64_t, std::string> seen_paths_;
};

}  // namespace

TEST(ProcExitConnectorUnitTest, M5_CgroupPaths_ReleasesMapAndHeapWithAndWithoutRmdir) {
  TestOnlyResetMetricsRegistry();

  ::px::testing::TempDir temp_cgroup_root;
  auto connector = ProcExitConnector::Create("test_proc_exit_m5_release");
  ASSERT_NE(nullptr, connector);
  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());
  proc_connector->SetCgroupRootPathForTesting(temp_cgroup_root.path());

  RecordingCgroupContext context;
  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  constexpr size_t kNumCgroups = 1000;
  constexpr size_t kHeapToleranceBytes = 128 * 1024;

  px::ReleaseFreeMemory();
  size_t baseline_inuse = 0;
  const bool has_tcmalloc = px::GetTcmallocInUseBytes(&baseline_inuse);

  // Cycle 1: N create + explicit cgroup_rmdir events + directory removal.
  for (size_t i = 1; i <= kNumCgroups; ++i) {
    const std::string rel = absl::StrCat("/kubepods/cycle1/pod-", i);
    const std::filesystem::path dir = temp_cgroup_root.path() / absl::StripPrefix(rel, "/");
    std::filesystem::create_directories(dir);
    {
      std::ofstream ofs(dir / "cgroup.procs");
      ofs << (10000 + i) << "\n";
    }
    cgroup_event_t mkdir_ev{};
    mkdir_ev.cgroup_id = i;
    mkdir_ev.removed = false;
    std::strncpy(mkdir_ev.path, rel.c_str(), sizeof(mkdir_ev.path) - 1);
    proc_connector->AcceptCgroupEvent(mkdir_ev);
  }
  connector->TransferData(&context);
  ASSERT_EQ(kNumCgroups, proc_connector->NumTrackedCgroups());

  for (size_t i = 1; i <= kNumCgroups; ++i) {
    const std::string rel = absl::StrCat("kubepods/cycle1/pod-", i);
    std::filesystem::remove_all(temp_cgroup_root.path() / rel);
    cgroup_event_t rmdir_ev{};
    rmdir_ev.cgroup_id = i;
    rmdir_ev.removed = true;
    proc_connector->AcceptCgroupEvent(rmdir_ev);
  }
  connector->TransferData(&context);
  connector->TransferData(&context);
  proc_connector->PruneDeadCgroups();
  px::ReleaseFreeMemory();

  EXPECT_EQ(0U, proc_connector->NumTrackedCgroups());
  EXPECT_EQ(0U, proc_connector->TrackedCgroupsBucketCount());
  EXPECT_DOUBLE_EQ(0.0, proc_connector->CgroupCapEvictionsCount());
  if (has_tcmalloc) {
    size_t after_rmdir_inuse = 0;
    ASSERT_TRUE(px::GetTcmallocInUseBytes(&after_rmdir_inuse));
    EXPECT_LE(after_rmdir_inuse, baseline_inuse + kHeapToleranceBytes);
  }

  // Cycle 2: N create with cgroup_rmdir WITHHELD (half emptied cgroup.procs, half removed dir).
  for (size_t i = 1; i <= kNumCgroups; ++i) {
    const std::string rel = absl::StrCat("/kubepods/cycle2/pod-", i);
    const std::filesystem::path dir = temp_cgroup_root.path() / absl::StripPrefix(rel, "/");
    std::filesystem::create_directories(dir);
    {
      std::ofstream ofs(dir / "cgroup.procs");
      if (i % 2 == 0) {
        // Empty cgroup.procs (all processes exited, rmdir withheld).
        ofs << "";
      } else {
        ofs << (20000 + i) << "\n";
      }
    }
    if (i % 2 == 1) {
      // Directory gone on disk with rmdir event withheld.
      std::filesystem::remove_all(dir);
    }
    cgroup_event_t mkdir_ev{};
    mkdir_ev.cgroup_id = 100000 + i;
    mkdir_ev.removed = false;
    std::strncpy(mkdir_ev.path, rel.c_str(), sizeof(mkdir_ev.path) - 1);
    proc_connector->AcceptCgroupEvent(mkdir_ev);
  }
  connector->TransferData(&context);
  ASSERT_EQ(kNumCgroups, proc_connector->NumTrackedCgroups());

  // Advance periodic existence-check sweep without any cgroup_rmdir events.
  for (uint64_t tick = 0; tick < ProcExitConnector::kCgroupExistenceSweepTicks; ++tick) {
    connector->TransferData(&context);
  }
  px::ReleaseFreeMemory();

  EXPECT_EQ(0U, proc_connector->NumTrackedCgroups());
  EXPECT_EQ(0U, proc_connector->TrackedCgroupsBucketCount());
  EXPECT_DOUBLE_EQ(0.0, proc_connector->CgroupCapEvictionsCount());
  if (has_tcmalloc) {
    size_t after_withheld_inuse = 0;
    ASSERT_TRUE(px::GetTcmallocInUseBytes(&after_withheld_inuse));
    EXPECT_LE(after_withheld_inuse, baseline_inuse + kHeapToleranceBytes);
  }
}

TEST(ProcExitConnectorUnitTest, RulingC_LiveNonEmptyCgroupNeverPrunedPastTTLOrCap) {
  TestOnlyResetMetricsRegistry();

  ::px::testing::TempDir temp_cgroup_root;
  auto connector = ProcExitConnector::Create("test_proc_exit_ruling_c_negative");
  ASSERT_NE(nullptr, connector);
  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());
  proc_connector->SetCgroupRootPathForTesting(temp_cgroup_root.path());
  proc_connector->SetMaxTrackedCgroupsForTesting(4);

  RecordingCgroupContext context;
  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  // Create 8 live cgroups (each still holding PID 4242 in cgroup.procs) + 8 empty cgroups.
  for (size_t i = 1; i <= 8; ++i) {
    const std::string live_rel = absl::StrCat("/kubepods/live/pod-", i);
    const std::filesystem::path live_dir =
        temp_cgroup_root.path() / absl::StripPrefix(live_rel, "/");
    std::filesystem::create_directories(live_dir);
    {
      std::ofstream ofs(live_dir / "cgroup.procs");
      ofs << "4242\n";
    }
    cgroup_event_t live_ev{};
    live_ev.cgroup_id = i;
    live_ev.removed = false;
    std::strncpy(live_ev.path, live_rel.c_str(), sizeof(live_ev.path) - 1);
    proc_connector->AcceptCgroupEvent(live_ev);

    const std::string empty_rel = absl::StrCat("/kubepods/empty/pod-", i);
    const std::filesystem::path empty_dir =
        temp_cgroup_root.path() / absl::StripPrefix(empty_rel, "/");
    std::filesystem::create_directories(empty_dir);
    {
      std::ofstream ofs(empty_dir / "cgroup.procs");
      ofs << "\n";
    }
    cgroup_event_t empty_ev{};
    empty_ev.cgroup_id = 100 + i;
    empty_ev.removed = false;
    std::strncpy(empty_ev.path, empty_rel.c_str(), sizeof(empty_ev.path) - 1);
    proc_connector->AcceptCgroupEvent(empty_ev);
  }

  // Also insert 3 unverifiable (empty path) entries to verify last-resort cap counts ONLY
  // non-verified evictions while NEVER evicting any of the 8 live non-empty cgroups!
  for (size_t u = 1; u <= 3; ++u) {
    cgroup_event_t unverified_ev{};
    unverified_ev.cgroup_id = 900 + u;
    unverified_ev.removed = false;
    proc_connector->AcceptCgroupEvent(unverified_ev);
  }

  for (uint64_t tick = 0; tick <= ProcExitConnector::kCgroupExistenceSweepTicks * 2; ++tick) {
    connector->TransferData(&context);
  }

  // All 8 empty cgroups pruned via normal existence check; all 3 unverifiable cgroups evicted via
  // last-resort cap (counted = 3); ALL 8 live non-empty cgroups MUST remain despite cap = 4!
  EXPECT_EQ(8U, proc_connector->NumTrackedCgroups());
  EXPECT_DOUBLE_EQ(3.0, proc_connector->CgroupCapEvictionsCount());

  for (size_t i = 1; i <= 8; ++i) {
    proc_exit_event_t ex{};
    ex.timestamp_ns = 2000 + i;
    ex.upid.pid = static_cast<uint32_t>(6000 + i);
    ex.upid.start_time_ticks = 20 + i;
    ex.cgroup_id = i;
    proc_connector->AcceptProcExitEvent(ex);
  }
  connector->TransferData(&context);
  for (size_t i = 1; i <= 8; ++i) {
    EXPECT_EQ(absl::StrCat("/kubepods/live/pod-", i), context.PathFor(i));
  }
}

TEST(ProcExitConnectorUnitTest,
     StormMetricsEvictionRemovesPrometheusSeriesAndPreservesSharedLabel) {
  TestOnlyResetMetricsRegistry();

  auto connector = ProcExitConnector::Create("test_proc_exit_storm_eviction");
  ASSERT_NE(nullptr, connector);
  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());
  proc_connector->SetMaxTrackedStormCgroupsForTesting(2);

  StandaloneContext context({md::UPID{0, 1, 1}});
  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  // Register cgroups 1..100 with distinct labels, plus cgroup 201 and 202 sharing a reused path.
  for (uint64_t id = 1; id <= 100; ++id) {
    const std::string rel = absl::StrCat("/kubepods/ci/job-", id);
    cgroup_event_t ev{};
    ev.cgroup_id = id;
    ev.removed = false;
    std::strncpy(ev.path, rel.c_str(), sizeof(ev.path) - 1);
    proc_connector->AcceptCgroupEvent(ev);
  }
  for (uint64_t id : {201ULL, 202ULL}) {
    cgroup_event_t ev{};
    ev.cgroup_id = id;
    ev.removed = false;
    std::snprintf(ev.path, sizeof(ev.path), "/kubepods/ci/reused-path");
    proc_connector->AcceptCgroupEvent(ev);
  }
  connector->TransferData(&context);

  std::vector<std::pair<uint64_t, struct cgroup_storm_state_t>> initial_batch;
  for (uint64_t id = 1; id <= 100; ++id) {
    cgroup_storm_state_t st{};
    st.throttled_exits = id;
    st.throttled_forks = id * 2;
    initial_batch.emplace_back(id, st);
  }
  cgroup_storm_state_t shared_old{};
  shared_old.throttled_exits = 10;
  shared_old.throttled_forks = 5;
  initial_batch.emplace_back(201, shared_old);

  cgroup_storm_state_t shared_live{};
  shared_live.throttled_exits = 20;
  shared_live.throttled_forks = 15;
  initial_batch.emplace_back(202, shared_live);

  proc_connector->UpdateCgroupStormMetrics(initial_batch);
  ASSERT_EQ(102U, proc_connector->NumTrackedStormCgroups());
  ASSERT_GT(proc_connector->TrackedStormCgroupsBucketCount(), 64U);

  // Next poll: only cgroup 100 and cgroup 202 remain active in BPF LRU map; 1..99 and 201 are
  // evicted.
  cgroup_storm_state_t st100{};
  st100.throttled_exits = 105;
  st100.throttled_forks = 210;
  shared_live.throttled_exits = 25;
  shared_live.throttled_forks = 18;
  proc_connector->UpdateCgroupStormMetrics({{100, st100}, {202, shared_live}});

  EXPECT_EQ(2U, proc_connector->NumTrackedStormCgroups());
  EXPECT_LE(proc_connector->TrackedStormCgroupsBucketCount(), 16U);

  const auto exit_metrics = CollectLabeledCounterValues("proc_exit_cgroup_throttled", "cgroup");
  EXPECT_EQ(2U, exit_metrics.size());
  EXPECT_DOUBLE_EQ(105.0, exit_metrics.at("/kubepods/ci/job-100"));
  EXPECT_DOUBLE_EQ(35.0, exit_metrics.at("/kubepods/ci/reused-path"));

  const auto fork_metrics = CollectLabeledCounterValues("proc_fork_cgroup_throttled", "cgroup");
  EXPECT_EQ(2U, fork_metrics.size());
  EXPECT_DOUBLE_EQ(210.0, fork_metrics.at("/kubepods/ci/job-100"));
  EXPECT_DOUBLE_EQ(23.0, fork_metrics.at("/kubepods/ci/reused-path"));
}

}  // namespace proc_exit_tracer
}  // namespace stirling
}  // namespace px
