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

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/time/time.h>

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
  using SourceConnector::RecordPerfBufferEventsLost;

  void set_poll_fn(std::function<void()> poll_fn) { poll_fn_ = std::move(poll_fn); }
  int poll_calls() const { return poll_calls_.load(); }

 protected:
  Status InitImpl() override {
    sampling_freq_mgr_.set_period(
        EffectiveSamplingPeriod(FLAGS_stirling_dynamic_bpftrace_sampling_period_ms));
    push_freq_mgr_.set_period(kPushPeriod);
    return Status::OK();
  }

  void PollPerfBuffers() override {
    poll_calls_.fetch_add(1);
    if (poll_fn_ != nullptr) {
      poll_fn_();
    }
  }

 private:
  std::function<void()> poll_fn_;
  std::atomic<int> poll_calls_{0};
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

TEST(DynamicBPFTraceConnectorRuntimeIsolationTest,
     IsolatesThrowingTapAndPreservesHealthySiblingTap) {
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

  auto make_schema = [](const std::string& table_name) {
    BackedDataElements cols(2);
    cols.emplace_back("time_", "", types::DataType::TIME64NS);
    cols.emplace_back("comm", "", types::DataType::STRING);
    return DynamicDataTableSchema::Create(table_name, "test dynamic table", std::move(cols));
  };

  auto schema_a = make_schema("dyn_tap_a_throwing");
  DataTable table_a(/*id*/ 0, schema_a->Get());
  TestableDynamicBPFTraceConnector tap_a("dt_tap_a", std::move(schema_a), make_fields());
  tap_a.set_data_tables({&table_a});

  Status callback_err = Status::OK();
  int callback_count = 0;
  tap_a.set_runtime_failure_callback([&](const Status& s) {
    ++callback_count;
    callback_err = s;
  });
  tap_a.set_poll_fn([]() { throw std::runtime_error("simulated clear_map failure"); });

  auto schema_b = make_schema("dyn_tap_b_healthy");
  DataTable table_b(/*id*/ 1, schema_b->Get());
  TestableDynamicBPFTraceConnector tap_b("dt_tap_b", std::move(schema_b), make_fields());
  tap_b.set_data_tables({&table_b});
  uint64_t event_ts = 1000;
  tap_b.set_poll_fn([&]() {
    PackedTestEvent ev{};
    ev.time_ns = event_ts++;
    std::snprintf(ev.comm, sizeof(ev.comm), "healthy");
    tap_b.HandleEventAt(reinterpret_cast<uint8_t*>(&ev), ev.time_ns);
  });

  SystemWideStandaloneContext ctx;

  // Tick 1: Tap A throws during TransferData; exception must be contained and Tap B still runs.
  EXPECT_NO_THROW(tap_a.TransferData(&ctx));
  EXPECT_NO_THROW(tap_b.TransferData(&ctx));

  EXPECT_EQ(1, tap_a.poll_calls());
  EXPECT_EQ(1, callback_count);
  EXPECT_EQ(statuspb::Code::INTERNAL, tap_a.runtime_status().code());
  EXPECT_THAT(tap_a.runtime_status().msg(), ::testing::HasSubstr("simulated clear_map failure"));
  EXPECT_EQ(statuspb::Code::INTERNAL, callback_err.code());
  EXPECT_THAT(callback_err.msg(), ::testing::HasSubstr("simulated clear_map failure"));
  EXPECT_OK(tap_b.runtime_status());

  // Tick 2: Tap A must not poll again after entering failed state; Tap B continues emitting rows.
  EXPECT_NO_THROW(tap_a.TransferData(&ctx));
  EXPECT_NO_THROW(tap_b.TransferData(&ctx));

  EXPECT_EQ(1, tap_a.poll_calls());
  EXPECT_EQ(1, callback_count);
  EXPECT_EQ(2, tap_b.poll_calls());
  EXPECT_OK(tap_b.runtime_status());

  auto records_b = table_b.ConsumeRecords();
  ASSERT_EQ(1U, records_b.size());
  EXPECT_EQ(2U, records_b[0].records[0]->Size());
}

namespace {

double GetPerfBufferLostMetric(const std::string& connector_name, const std::string& buffer_name) {
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name != "stirling_perf_buffer_events_lost_total") {
      continue;
    }
    for (const auto& metric : family.metric) {
      bool connector_match = false;
      bool buffer_match = false;
      for (const auto& label : metric.label) {
        if (label.name == "connector" && label.value == connector_name) {
          connector_match = true;
        }
        if (label.name == "buffer" && label.value == buffer_name) {
          buffer_match = true;
        }
      }
      if (connector_match && buffer_match) {
        return metric.counter.value;
      }
    }
  }
  return 0.0;
}

}  // namespace

TEST(BPFTraceWrapperPerfRBPagesTest, ClampsAndRoundsUpToPowerOfTwo) {
  gflags::FlagSaver flag_saver;

  EXPECT_EQ(256U, FLAGS_stirling_bpftrace_perf_rb_pages);
  EXPECT_EQ(256U, bpf_tools::BPFTraceWrapper().perf_rb_pages());

  FLAGS_stirling_bpftrace_perf_rb_pages = 0;
  EXPECT_EQ(1U, bpf_tools::NormalizeBPFTracePerfRBPages(0));
  EXPECT_EQ(1U, bpf_tools::BPFTraceWrapper().perf_rb_pages());

  FLAGS_stirling_bpftrace_perf_rb_pages = 100;
  EXPECT_EQ(128U, bpf_tools::NormalizeBPFTracePerfRBPages(100));
  EXPECT_EQ(128U, bpf_tools::BPFTraceWrapper().perf_rb_pages());

  FLAGS_stirling_bpftrace_perf_rb_pages = 256;
  EXPECT_EQ(256U, bpf_tools::NormalizeBPFTracePerfRBPages(256));
  EXPECT_EQ(256U, bpf_tools::BPFTraceWrapper().perf_rb_pages());

  FLAGS_stirling_bpftrace_perf_rb_pages = 99999;
  EXPECT_EQ(16384U, bpf_tools::NormalizeBPFTracePerfRBPages(99999));
  EXPECT_EQ(16384U, bpf_tools::BPFTraceWrapper().perf_rb_pages());
}

TEST(DynamicBPFTraceConnectorConfigTest, DefaultsAndSamplingPeriodClamping) {
  EXPECT_EQ(0, FLAGS_stirling_dynamic_bpftrace_poll_timeout_ms);
  EXPECT_EQ(100, FLAGS_stirling_dynamic_bpftrace_sampling_period_ms);
  EXPECT_TRUE(FLAGS_stirling_dynamic_bpftrace_own_thread);
  EXPECT_EQ(10, FLAGS_stirling_dynamic_bpftrace_worker_period_ms);

  EXPECT_EQ(std::chrono::milliseconds{100},
            DynamicBPFTraceConnector::EffectiveSamplingPeriod(
                FLAGS_stirling_dynamic_bpftrace_sampling_period_ms));
  EXPECT_EQ(std::chrono::milliseconds{1}, DynamicBPFTraceConnector::EffectiveSamplingPeriod(0));
  EXPECT_EQ(std::chrono::milliseconds{1}, DynamicBPFTraceConnector::EffectiveSamplingPeriod(-5));
  EXPECT_EQ(std::chrono::milliseconds{25}, DynamicBPFTraceConnector::EffectiveSamplingPeriod(25));
}

TEST(DynamicBPFTraceConnectorConfigTest, RecordsPerfBufferEventsLostWithTapTableName) {
  BackedDataElements cols(2);
  cols.emplace_back("time_", "", types::DataType::TIME64NS);
  cols.emplace_back("comm", "", types::DataType::STRING);

  const std::string kTableName = "dyn_bpftrace_loss_metric_test";
  auto dyn_schema =
      DynamicDataTableSchema::Create(kTableName, "test dynamic table", std::move(cols));
  TestableDynamicBPFTraceConnector connector("dt_loss_metric", std::move(dyn_schema), {});

  const double baseline_lost = GetPerfBufferLostMetric("dynamic_bpftrace", kTableName);
  const uint64_t baseline_atomic = connector.perf_buffer_events_lost();

  connector.RecordPerfBufferEventsLost("dynamic_bpftrace", kTableName, 0);
  EXPECT_EQ(baseline_atomic, connector.perf_buffer_events_lost());
  EXPECT_DOUBLE_EQ(baseline_lost, GetPerfBufferLostMetric("dynamic_bpftrace", kTableName));

  connector.RecordPerfBufferEventsLost("dynamic_bpftrace", kTableName, 7);
  connector.RecordPerfBufferEventsLost("dynamic_bpftrace", kTableName, 3);
  EXPECT_EQ(baseline_atomic + 10U, connector.perf_buffer_events_lost());
  EXPECT_DOUBLE_EQ(baseline_lost + 10.0, GetPerfBufferLostMetric("dynamic_bpftrace", kTableName));
}

TEST(DynamicBPFTraceConnectorDedicatedWorkerTest,
     BurstDrainsPushesImmediatelyAndFlushesBufferedRowsOnFastStop) {
  gflags::FlagSaver flag_saver;
  FLAGS_stirling_dynamic_bpftrace_own_thread = true;
  FLAGS_stirling_dynamic_bpftrace_worker_period_ms = 5000;

  BackedDataElements cols(2);
  cols.emplace_back("time_", "", types::DataType::TIME64NS);
  cols.emplace_back("comm", "", types::DataType::STRING);
  auto dyn_schema =
      DynamicDataTableSchema::Create("dyn_bpftrace_worker_test", "worker test", std::move(cols));
  DataTable data_table(/*id*/ 42, dyn_schema->Get());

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

  TestableDynamicBPFTraceConnector connector("dt_worker", std::move(dyn_schema),
                                             {time_field, comm_field});
  EXPECT_TRUE(connector.HasDedicatedWorker());
  connector.set_data_tables({&data_table});
  ASSERT_OK(connector.Init());

  std::atomic<int> poll_iter{0};
  uint64_t next_ts = 1000;
  connector.set_poll_fn([&]() {
    const int iter = poll_iter.fetch_add(1);
    PackedTestEvent ev{};
    std::snprintf(ev.comm, sizeof(ev.comm), "worker");
    if (iter == 0) {
      // Emit a 1024-event burst: worker must push immediately and burst-poll iter 1 without
      // sleeping for the 5000 ms worker period!
      for (size_t i = 0; i < DynamicBPFTraceConnector::kBurstDrainEventsThreshold; ++i) {
        ev.time_ns = next_ts++;
        connector.HandleEventAt(reinterpret_cast<uint8_t*>(&ev), ev.time_ns);
      }
    } else if (iter == 1) {
      // Emit 5 trailing events below threshold: buffered until Stop() flushes them on exit.
      for (int i = 0; i < 5; ++i) {
        ev.time_ns = next_ts++;
        connector.HandleEventAt(reinterpret_cast<uint8_t*>(&ev), ev.time_ns);
      }
    }
  });

  std::atomic<size_t> pushed_rows{0};
  std::atomic<int> push_batches{0};
  connector.StartDedicatedWorker(
      [&](uint64_t table_id, types::TabletID /*tablet_id*/,
          std::unique_ptr<types::ColumnWrapperRecordBatch> batch) {
        EXPECT_EQ(42U, table_id);
        pushed_rows.fetch_add((*batch)[0]->Size());
        push_batches.fetch_add(1);
        return Status::OK();
      },
      nullptr);

  // Wait for both poll iterations (burst iter 0 + immediate follow-up iter 1) to complete.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (poll_iter.load() < 2 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_GE(poll_iter.load(), 2);
  EXPECT_EQ(DynamicBPFTraceConnector::kBurstDrainEventsThreshold, pushed_rows.load());

  // Stop() must wake AwaitWithTimeout(5000 ms) immediately and flush the 5 trailing rows.
  const auto stop_start = std::chrono::steady_clock::now();
  ASSERT_OK(connector.Stop());
  const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - stop_start)
                           .count();
  EXPECT_LT(stop_ms, 1000);
  EXPECT_EQ(DynamicBPFTraceConnector::kBurstDrainEventsThreshold + 5U, pushed_rows.load());
  EXPECT_GE(push_batches.load(), 2);
}

TEST(DynamicBPFTraceConnectorDedicatedWorkerTest,
     IsolatesWorkerRuntimeExceptionWithoutSelfJoinDeadlock) {
  gflags::FlagSaver flag_saver;
  FLAGS_stirling_dynamic_bpftrace_own_thread = true;
  FLAGS_stirling_dynamic_bpftrace_worker_period_ms = 10;

  BackedDataElements cols(2);
  cols.emplace_back("time_", "", types::DataType::TIME64NS);
  cols.emplace_back("comm", "", types::DataType::STRING);
  auto dyn_schema =
      DynamicDataTableSchema::Create("dyn_bpftrace_worker_err_test", "worker err", std::move(cols));
  DataTable data_table(/*id*/ 7, dyn_schema->Get());

  TestableDynamicBPFTraceConnector connector("dt_worker_err", std::move(dyn_schema), {});
  connector.set_data_tables({&data_table});
  ASSERT_OK(connector.Init());

  absl::Mutex cb_mu;
  bool failed ABSL_GUARDED_BY(cb_mu) = false;
  Status captured_err ABSL_GUARDED_BY(cb_mu) = Status::OK();
  int cb_calls ABSL_GUARDED_BY(cb_mu) = 0;
  connector.set_runtime_failure_callback([&](const Status& err) {
    absl::MutexLock lock(&cb_mu);
    ++cb_calls;
    captured_err = err;
    failed = true;
  });
  connector.set_poll_fn([]() { throw std::runtime_error("simulated worker poll crash"); });

  connector.StartDedicatedWorker(
      [](uint64_t, types::TabletID, std::unique_ptr<types::ColumnWrapperRecordBatch>) {
        return Status::OK();
      },
      nullptr);

  {
    absl::MutexLock lock(&cb_mu);
    ASSERT_TRUE(cb_mu.AwaitWithTimeout(absl::Condition(&failed), absl::Seconds(5)));
    EXPECT_EQ(1, cb_calls);
    EXPECT_EQ(statuspb::Code::INTERNAL, captured_err.code());
    EXPECT_THAT(captured_err.msg(), ::testing::HasSubstr("simulated worker poll crash"));
  }

  EXPECT_EQ(statuspb::Code::INTERNAL, connector.runtime_status().code());
  ASSERT_OK(connector.Stop());
  EXPECT_EQ(1, connector.poll_calls());
}

}  // namespace stirling
}  // namespace px
