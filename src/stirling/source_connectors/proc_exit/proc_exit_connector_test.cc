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
#include <memory>
#include <string>

#include "src/common/metrics/metrics.h"
#include "src/common/testing/testing.h"
#include "src/stirling/core/connector_context.h"
#include "src/stirling/core/data_tables.h"
#include "src/stirling/testing/common.h"

namespace px {
namespace stirling {
namespace proc_exit_tracer {

using ::px::stirling::testing::RecordBatchSizeIs;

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

namespace {

class RecordingCgroupContext : public StandaloneContext {
 public:
  RecordingCgroupContext() : StandaloneContext({md::UPID{0, 1, 1}}) {}

  void AddProcessCgroup(md::UPID /*upid*/, uint64_t cgroup_id,
                        std::string_view cgroup_path) override {
    seen_paths_[cgroup_id] = std::string(cgroup_path);
  }

  std::string PathFor(uint64_t cgroup_id) const {
    auto it = seen_paths_.find(cgroup_id);
    return it == seen_paths_.end() ? "" : it->second;
  }

 private:
  absl::flat_hash_map<uint64_t, std::string> seen_paths_;
};

}  // namespace

TEST(ProcExitConnectorUnitTest, TrackedCgroupPathsBoundedWhenRmdirMissed) {
  TestOnlyResetMetricsRegistry();

  auto connector = ProcExitConnector::Create("test_proc_exit_cgroup_cap");
  ASSERT_NE(nullptr, connector);
  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());

  RecordingCgroupContext context;
  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  const size_t total = ProcExitConnector::kMaxTrackedCgroups + 128;
  for (size_t i = 1; i <= total; ++i) {
    cgroup_event_t cg_event{};
    cg_event.cgroup_id = i;
    cg_event.removed = false;
    const std::string path = absl::StrCat("/kubepods/pod-", i);
    std::strncpy(cg_event.path, path.c_str(), sizeof(cg_event.path) - 1);
    proc_connector->AcceptCgroupEvent(cg_event);
  }

  proc_exit_event_t evicted_exit{};
  evicted_exit.timestamp_ns = 1000;
  evicted_exit.upid.pid = 5001;
  evicted_exit.upid.start_time_ticks = 10;
  evicted_exit.cgroup_id = 1;
  proc_connector->AcceptProcExitEvent(evicted_exit);

  proc_exit_event_t retained_exit{};
  retained_exit.timestamp_ns = 1001;
  retained_exit.upid.pid = 5002;
  retained_exit.upid.start_time_ticks = 11;
  retained_exit.cgroup_id = total;
  proc_connector->AcceptProcExitEvent(retained_exit);

  connector->TransferData(&context);

  EXPECT_EQ(ProcExitConnector::kMaxTrackedCgroups, proc_connector->NumTrackedCgroups());
  EXPECT_EQ("", context.PathFor(1));
  EXPECT_EQ(absl::StrCat("/kubepods/pod-", total), context.PathFor(total));
}

}  // namespace proc_exit_tracer
}  // namespace stirling
}  // namespace px
