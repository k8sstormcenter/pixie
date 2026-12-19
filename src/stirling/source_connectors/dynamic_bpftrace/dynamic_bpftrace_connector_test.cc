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

#include "src/stirling/source_connectors/dynamic_bpftrace/dynamic_bpftrace_connector.h"

#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "src/common/metrics/metrics.h"
#include "src/common/testing/testing.h"

namespace px {
namespace stirling {

namespace {

class TestableDynamicBPFTraceConnector final : public DynamicBPFTraceConnector {
 public:
  TestableDynamicBPFTraceConnector(std::string_view source_name,
                                   std::unique_ptr<DynamicDataTableSchema> schema,
                                   std::vector<bpftrace::Field> fields)
      : DynamicBPFTraceConnector(source_name, std::move(schema), /*bpftrace*/ nullptr) {
    set_output_fields_for_testing(std::move(fields));
  }

  using DynamicBPFTraceConnector::HandleEventAt;
  using DynamicBPFTraceConnector::kRateWindowNS;
  using DynamicBPFTraceConnector::set_data_table_for_testing;
};

struct PackedTestEvent {
  uint64_t time_ns;
  char comm[16];
};

double GetThrottledMetricForTable(const std::string& table_name) {
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name != "dynamic_bpftrace_events_throttled_total") {
      continue;
    }
    for (const auto& metric : family.metric) {
      for (const auto& label : metric.label) {
        if (label.name == "table" && label.value == table_name) {
          return metric.counter.value;
        }
      }
    }
  }
  return 0.0;
}

}  // namespace

TEST(DynamicBPFTraceConnectorRateCapTest, ThrottlesExcessEventsPerMinuteAndResetsNextWindow) {
  gflags::FlagSaver flag_saver;
  FLAGS_stirling_dynamic_bpftrace_max_events_per_min = 50;

  BackedDataElements cols(2);
  cols.emplace_back("time_", "", types::DataType::TIME64NS);
  cols.emplace_back("comm", "", types::DataType::STRING);

  const std::string kTableName = "dyn_bpftrace_rate_cap_test";
  auto dyn_schema =
      DynamicDataTableSchema::Create(kTableName, "test dynamic table", std::move(cols));
  DataTable data_table(/*id*/ 0, dyn_schema->Get());

  bpftrace::Field time_field;
  time_field.name = "time_";
  time_field.type = bpftrace::CreateUInt64();
  time_field.offset = offsetof(PackedTestEvent, time_ns);
  time_field.is_bitfield = false;

  bpftrace::Field comm_field;
  comm_field.name = "comm";
  comm_field.type = bpftrace::CreateString(sizeof(PackedTestEvent::comm));
  comm_field.offset = offsetof(PackedTestEvent, comm);
  comm_field.is_bitfield = false;

  TestableDynamicBPFTraceConnector connector("dt_rate_cap", std::move(dyn_schema),
                                             {time_field, comm_field});
  connector.set_data_table_for_testing(&data_table);

  const double baseline_throttled = GetThrottledMetricForTable(kTableName);

  PackedTestEvent ev{};
  ev.time_ns = 1000;
  std::snprintf(ev.comm, sizeof(ev.comm), "true");

  constexpr uint64_t kWindow1StartNS = 10'000'000'000ULL;
  for (int i = 0; i < 200; ++i) {
    ev.time_ns = 1000 + static_cast<uint64_t>(i);
    connector.HandleEventAt(reinterpret_cast<uint8_t*>(&ev), kWindow1StartNS + i * 1000ULL);
  }

  EXPECT_EQ(150U, connector.throttled_events_total());
  EXPECT_DOUBLE_EQ(baseline_throttled + 150.0, GetThrottledMetricForTable(kTableName));

  auto records_w1 = data_table.ConsumeRecords();
  ASSERT_EQ(1U, records_w1.size());
  EXPECT_EQ(50U, records_w1[0].records[0]->Size());

  // Advance past the 60s window and verify events flow again up to the cap.
  const uint64_t kWindow2StartNS =
      kWindow1StartNS + TestableDynamicBPFTraceConnector::kRateWindowNS;
  for (int i = 0; i < 60; ++i) {
    ev.time_ns = 5000 + static_cast<uint64_t>(i);
    connector.HandleEventAt(reinterpret_cast<uint8_t*>(&ev), kWindow2StartNS + i * 1000ULL);
  }

  EXPECT_EQ(160U, connector.throttled_events_total());
  EXPECT_DOUBLE_EQ(baseline_throttled + 160.0, GetThrottledMetricForTable(kTableName));

  auto records_w2 = data_table.ConsumeRecords();
  ASSERT_EQ(1U, records_w2.size());
  EXPECT_EQ(50U, records_w2[0].records[0]->Size());
}

TEST(DynamicBPFTraceConnectorRateCapTest, DisabledByDefaultDoesNotThrottleHighVolumeStream) {
  EXPECT_EQ(0, FLAGS_stirling_dynamic_bpftrace_max_events_per_min);

  BackedDataElements cols(2);
  cols.emplace_back("time_", "", types::DataType::TIME64NS);
  cols.emplace_back("comm", "", types::DataType::STRING);

  const std::string kTableName = "dyn_bpftrace_rate_cap_default_test";
  auto dyn_schema =
      DynamicDataTableSchema::Create(kTableName, "test dynamic table", std::move(cols));
  DataTable data_table(/*id*/ 0, dyn_schema->Get());

  bpftrace::Field time_field;
  time_field.name = "time_";
  time_field.type = bpftrace::CreateUInt64();
  time_field.offset = offsetof(PackedTestEvent, time_ns);
  time_field.is_bitfield = false;

  bpftrace::Field comm_field;
  comm_field.name = "comm";
  comm_field.type = bpftrace::CreateString(sizeof(PackedTestEvent::comm));
  comm_field.offset = offsetof(PackedTestEvent, comm);
  comm_field.is_bitfield = false;

  TestableDynamicBPFTraceConnector connector("dt_rate_cap_default", std::move(dyn_schema),
                                             {time_field, comm_field});
  connector.set_data_table_for_testing(&data_table);

  const double baseline_throttled = GetThrottledMetricForTable(kTableName);

  PackedTestEvent ev{};
  std::snprintf(ev.comm, sizeof(ev.comm), "true");

  constexpr uint64_t kWindowStartNS = 20'000'000'000ULL;
  constexpr int kNumEvents = 250;
  for (int i = 0; i < kNumEvents; ++i) {
    ev.time_ns = 1000 + static_cast<uint64_t>(i);
    connector.HandleEventAt(reinterpret_cast<uint8_t*>(&ev), kWindowStartNS + i * 1000ULL);
  }

  EXPECT_EQ(0U, connector.throttled_events_total());
  EXPECT_DOUBLE_EQ(baseline_throttled, GetThrottledMetricForTable(kTableName));

  auto records = data_table.ConsumeRecords();
  ASSERT_EQ(1U, records.size());
  EXPECT_EQ(static_cast<size_t>(kNumEvents), records[0].records[0]->Size());
}

TEST(DynamicBPFTraceConnectorRateCapTest,
     PerTableOverrideThrottlesNamedTableWhileLeavingOtherTablesUncapped) {
  gflags::FlagSaver flag_saver;
  FLAGS_stirling_dynamic_bpftrace_max_events_per_min = 0;
  FLAGS_stirling_dynamic_bpftrace_table_max_events_per_min = "process_forest=50";

  auto make_fields = []() {
    bpftrace::Field time_field;
    time_field.name = "time_";
    time_field.type = bpftrace::CreateUInt64();
    time_field.offset = offsetof(PackedTestEvent, time_ns);
    time_field.is_bitfield = false;

    bpftrace::Field comm_field;
    comm_field.name = "comm";
    comm_field.type = bpftrace::CreateString(sizeof(PackedTestEvent::comm));
    comm_field.offset = offsetof(PackedTestEvent, comm);
    comm_field.is_bitfield = false;

    return std::vector<bpftrace::Field>{time_field, comm_field};
  };

  auto make_schema = [](const std::string& name) {
    BackedDataElements cols(2);
    cols.emplace_back("time_", "", types::DataType::TIME64NS);
    cols.emplace_back("comm", "", types::DataType::STRING);
    return DynamicDataTableSchema::Create(name, "test dynamic table", std::move(cols));
  };

  auto pf_schema = make_schema("process_forest");
  DataTable pf_table(/*id*/ 0, pf_schema->Get());
  TestableDynamicBPFTraceConnector pf_connector("dt_process_forest", std::move(pf_schema),
                                                make_fields());
  pf_connector.set_data_table_for_testing(&pf_table);

  auto dc_schema = make_schema("dentry_cache");
  DataTable dc_table(/*id*/ 1, dc_schema->Get());
  TestableDynamicBPFTraceConnector dc_connector("dt_dentry_cache", std::move(dc_schema),
                                                make_fields());
  dc_connector.set_data_table_for_testing(&dc_table);

  const double pf_baseline = GetThrottledMetricForTable("process_forest");
  const double dc_baseline = GetThrottledMetricForTable("dentry_cache");

  PackedTestEvent ev{};
  std::snprintf(ev.comm, sizeof(ev.comm), "true");

  constexpr uint64_t kWindowStartNS = 30'000'000'000ULL;
  constexpr int kNumEvents = 200;
  for (int i = 0; i < kNumEvents; ++i) {
    ev.time_ns = 1000 + static_cast<uint64_t>(i);
    pf_connector.HandleEventAt(reinterpret_cast<uint8_t*>(&ev), kWindowStartNS + i * 1000ULL);
    dc_connector.HandleEventAt(reinterpret_cast<uint8_t*>(&ev), kWindowStartNS + i * 1000ULL);
  }

  EXPECT_EQ(150U, pf_connector.throttled_events_total());
  EXPECT_DOUBLE_EQ(pf_baseline + 150.0, GetThrottledMetricForTable("process_forest"));
  auto pf_records = pf_table.ConsumeRecords();
  ASSERT_EQ(1U, pf_records.size());
  EXPECT_EQ(50U, pf_records[0].records[0]->Size());

  EXPECT_EQ(0U, dc_connector.throttled_events_total());
  EXPECT_DOUBLE_EQ(dc_baseline, GetThrottledMetricForTable("dentry_cache"));
  auto dc_records = dc_table.ConsumeRecords();
  ASSERT_EQ(1U, dc_records.size());
  EXPECT_EQ(static_cast<size_t>(kNumEvents), dc_records[0].records[0]->Size());

  // Also verify <= 0 override disables throttling for a specific table when global cap > 0.
  FLAGS_stirling_dynamic_bpftrace_max_events_per_min = 40;
  FLAGS_stirling_dynamic_bpftrace_table_max_events_per_min = "process_forest=50, dentry_cache=0";
  const uint64_t kWindow2StartNS = kWindowStartNS + TestableDynamicBPFTraceConnector::kRateWindowNS;
  for (int i = 0; i < kNumEvents; ++i) {
    ev.time_ns = 5000 + static_cast<uint64_t>(i);
    dc_connector.HandleEventAt(reinterpret_cast<uint8_t*>(&ev), kWindow2StartNS + i * 1000ULL);
  }
  EXPECT_EQ(0U, dc_connector.throttled_events_total());
  auto dc_records_w2 = dc_table.ConsumeRecords();
  ASSERT_EQ(1U, dc_records_w2.size());
  EXPECT_EQ(static_cast<size_t>(kNumEvents), dc_records_w2[0].records[0]->Size());
}

}  // namespace stirling
}  // namespace px
