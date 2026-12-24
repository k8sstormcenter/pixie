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

#include <gtest/gtest.h>
#include <memory>
#include <vector>

#include "src/common/metrics/metrics.h"
#include "src/stirling/core/source_connector.h"

namespace px {
namespace stirling {

constexpr DataElement kElements[] = {
    {"time_", "time", types::DataType::TIME64NS, types::SemanticType::ST_NONE,
     types::PatternType::METRIC_COUNTER},
    {"x", "an int value", types::DataType::INT64, types::SemanticType::ST_NONE,
     types::PatternType::GENERAL},
};
constexpr auto kTableA = DataTableSchema("table_a", "first table", kElements);
constexpr auto kTableB = DataTableSchema("table_b", "second table", kElements);
constexpr DataTableSchema kTables[] = {kTableA, kTableB};

class TwoTableConnector : public SourceConnector {
 public:
  TwoTableConnector() : SourceConnector("two_tables", kTables) {}

 protected:
  Status InitImpl() override { return Status::OK(); }
  void TransferDataImpl(ConnectorContext*) override {}
  Status StopImpl() override { return Status::OK(); }
};

template <const DataTableSchema* TSchema>
void AppendRow(DataTable* table, int64_t x) {
  DataTable::RecordBuilder<TSchema> r(table);
  r.template Append<r.ColIndex("time_")>(x);
  r.template Append<r.ColIndex("x")>(x);
}

TEST(SourceConnectorTest, PushToUnregisteredTableIdDoesNotAbort) {
  constexpr uint64_t kUnregisteredTableId = 22;
  constexpr uint64_t kRegisteredTableId = 23;
  DataTable unregistered(kUnregisteredTableId, kTableA);
  DataTable registered(kRegisteredTableId, kTableB);
  AppendRow<&kTableA>(&unregistered, 1);
  AppendRow<&kTableB>(&registered, 2);

  TwoTableConnector connector;
  connector.set_data_tables({&unregistered, &registered});

  std::vector<uint64_t> pushed;
  connector.PushData([&](uint32_t table_id, types::TabletID,
                         std::unique_ptr<types::ColumnWrapperRecordBatch>) -> Status {
    if (table_id == kUnregisteredTableId) {
      return error::InvalidArgument("Table_id $0 doesn't exist.", table_id);
    }
    pushed.push_back(table_id);
    return Status::OK();
  });

  EXPECT_EQ(pushed, std::vector<uint64_t>{kRegisteredTableId});
}

TEST(SourceConnectorTest, DefersPushUntilTableReadyWithoutDroppingRecords) {
  constexpr uint64_t kDynamicTableId = 24;
  DataTable dynamic_table(kDynamicTableId, kTableA);
  AppendRow<&kTableA>(&dynamic_table, 100);

  TwoTableConnector connector;
  connector.set_data_tables({&dynamic_table});

  bool ready = false;
  std::vector<size_t> pushed_row_counts;
  auto push_cb = [&](uint32_t table_id, types::TabletID,
                     std::unique_ptr<types::ColumnWrapperRecordBatch> rb) -> Status {
    EXPECT_EQ(table_id, kDynamicTableId);
    pushed_row_counts.push_back((*rb)[0]->Size());
    return Status::OK();
  };
  auto ready_cb = [&](uint64_t table_id) { return table_id == kDynamicTableId && ready; };

  // Before TableStore registers table_id=24, PushData neither calls push_cb nor drops the row.
  connector.PushData(push_cb, ready_cb);
  EXPECT_TRUE(pushed_row_counts.empty());
  EXPECT_EQ(dynamic_table.Occupancy(), 1U);

  // Once TracepointManager::UpdateSchema registers table_id=24, buffered + new rows flush cleanly.
  AppendRow<&kTableA>(&dynamic_table, 200);
  ready = true;
  connector.PushData(push_cb, ready_cb);
  EXPECT_EQ(pushed_row_counts, std::vector<size_t>{2U});
  EXPECT_EQ(dynamic_table.Occupancy(), 0U);
}

TEST(SourceConnectorTest, RecordPerfBufferEventsLostUpdatesAtomicAndMetric) {
  TestOnlyResetMetricsRegistry();
  TwoTableConnector connector;
  EXPECT_EQ(connector.perf_buffer_events_lost(), 0U);

  connector.RecordPerfBufferEventsLost("dynamic_bpftrace", "dentry_cache", 0);
  EXPECT_EQ(connector.perf_buffer_events_lost(), 0U);

  connector.RecordPerfBufferEventsLost("dynamic_bpftrace", "dentry_cache", 7);
  connector.RecordPerfBufferEventsLost("dynamic_bpftrace", "dentry_cache", 3);
  EXPECT_EQ(connector.perf_buffer_events_lost(), 10U);
  EXPECT_EQ(connector.perf_buffer_events_lost_ptr()->load(std::memory_order_relaxed), 10U);

  bool found = false;
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name != "stirling_perf_buffer_events_lost_total") {
      continue;
    }
    for (const auto& metric : family.metric) {
      std::string connector_label;
      std::string buffer_label;
      for (const auto& label : metric.label) {
        if (label.name == "connector") {
          connector_label = label.value;
        } else if (label.name == "buffer") {
          buffer_label = label.value;
        }
      }
      if (connector_label == "dynamic_bpftrace" && buffer_label == "dentry_cache") {
        EXPECT_DOUBLE_EQ(metric.counter.value, 10.0);
        found = true;
      }
    }
  }
  EXPECT_TRUE(found);
}

}  // namespace stirling
}  // namespace px
