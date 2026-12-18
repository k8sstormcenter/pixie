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
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "src/common/metrics/metrics.h"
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

}  // namespace proc_exit_tracer
}  // namespace stirling
}  // namespace px
