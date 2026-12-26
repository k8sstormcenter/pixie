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

#include <atomic>
#include <chrono>
#include <ctime>
#include <functional>
#include <iomanip>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

#include <absl/base/thread_annotations.h>
#include <absl/functional/bind_front.h>
#include <absl/strings/str_format.h>
#include <absl/synchronization/mutex.h>
#include <absl/time/time.h>

#include "src/common/base/base.h"
#include "src/common/base/hash_utils.h"
#include "src/common/metrics/metrics.h"
#include "src/common/testing/testing.h"
#include "src/stirling/core/info_class_manager.h"
#include "src/stirling/core/source_registry.h"
#include "src/stirling/core/types.h"
#include "src/stirling/source_connectors/seq_gen/seq_gen_connector.h"
#include "src/stirling/source_connectors/seq_gen/sequence_generator.h"
#include "src/stirling/stirling.h"

#include "src/stirling/source_connectors/dynamic_tracer/dynamic_tracing/dynamic_tracer.h"

#include "src/stirling/proto/stirling.pb.h"

using px::stirling::DataElement;
using px::stirling::DataTableSchema;
using px::stirling::SeqGenConnector;
using px::stirling::SourceRegistry;
using px::stirling::Stirling;

using px::types::ColumnWrapperRecordBatch;
using px::types::DataType;
using px::types::Float64Value;
using px::types::Int64Value;
using px::types::StringValue;
using px::types::TabletID;
using px::types::Time64NSValue;

using px::ArrayView;
using px::Status;

// Test arguments, from the command line
DEFINE_uint64(kRNGSeed, 377, "Random Seed");
DEFINE_uint32(kNumSources, 2, "Number of sources");
DEFINE_uint32(kNumIterMin, 10, "Min number of iterations");
DEFINE_uint32(kNumIterMax, 20, "Max number of iterations");
DEFINE_uint64(kNumProcessedRequirement, 5000,
              "Number of records required to be processed before test is allowed to end");

namespace px {
namespace stirling {

// This is the duration for which a subscription will be valid.
constexpr std::chrono::milliseconds kDurationPerIter{500};

// If test typically takes too long, you may want to reduce kNumIterMin or kNumProcessedRequirement.
// Note that kNumIterMax * kDurationPerIter defines the maximum time the test can take.

// This struct is used as a unordered_map key, to uniquely identify a sequence.
// Each column in each tablet of each table is mapped to a unique, deterministic sequence of values.
struct TableTabletCol {
  uint64_t table;
  TabletID tablet;
  size_t col;

  bool operator==(const TableTabletCol& other) const {
    return (table == other.table) && (tablet == other.tablet) && (col == other.col);
  }
};

// Hash function required to use TableTabletCol as an unordered_map key.
class TableTabletColHashFn {
 public:
  size_t operator()(const TableTabletCol& val) const {
    size_t hash = 0;
    hash = px::HashCombine(hash, val.table);
    hash = px::HashCombine(hash, std::hash<TabletID>{}(val.tablet));
    hash = px::HashCombine(hash, val.col);
    return hash;
  }
};

/**
 * StirlingTest is an end-to-end test of Stirling. It uses the Sequence Generator connector
 * as a deterministic data source. It then periodically samples this data source,
 * and also periodically pushes the data through the registered callback.
 *
 * The registered callback ensures that the sequence of data values pushed matches
 * the expected sequence. If any value in the sequence is missing, or no data is pushed
 * at all, then it means that something is busted.
 */
class StirlingTest : public ::testing::Test {
 protected:
  std::unique_ptr<Stirling> stirling_;
  stirlingpb::Publish publish_proto_;

  // Schemas
  std::unordered_map<uint32_t, DataTableSchema> schemas_;

  // Reference model (checkers).
  std::unordered_map<TableTabletCol, std::unique_ptr<px::stirling::Sequence<int64_t>>,
                     TableTabletColHashFn>
      int_seq_checker_;
  std::unordered_map<TableTabletCol, std::unique_ptr<px::stirling::Sequence<double>>,
                     TableTabletColHashFn>
      double_seq_checker_;

  std::unordered_map<uint32_t, uint64_t> num_processed_per_table_;
  std::atomic<uint64_t> num_processed_;

  // Random distributions for test parameters.
  std::default_random_engine rng;
  std::uniform_int_distribution<uint32_t> push_period_millis_dist_;
  std::uniform_real_distribution<double> uniform_probability_dist_;

  inline static const uint64_t& kRNGSeed = FLAGS_kRNGSeed;
  inline static const uint32_t& kNumSources = FLAGS_kNumSources;
  inline static const uint32_t& kNumIterMin = FLAGS_kNumIterMin;
  inline static const uint32_t& kNumIterMax = FLAGS_kNumIterMax;
  inline static const uint64_t& kNumProcessedRequirement = FLAGS_kNumProcessedRequirement;

  StirlingTest()
      : rng(kRNGSeed), push_period_millis_dist_(0, 100), uniform_probability_dist_(0, 1.0) {}

  void SetUp() override {
    // Make registry with a number of SeqGenConnectors.
    std::unique_ptr<SourceRegistry> registry = std::make_unique<SourceRegistry>();
    for (uint32_t i = 0; i < kNumSources; ++i) {
      registry->RegisterOrDie<SeqGenConnector>(absl::Substitute("sequences$0", i));
    }

    stirling_ = Stirling::Create(std::move(registry));

    // Set a callback function that receives the data.
    stirling_->RegisterDataPushCallback(absl::bind_front(&StirlingTest::AppendData, this));

    stirling_->GetPublishProto(&publish_proto_);

    // Create reference model
    for (const auto& info_class : publish_proto_.published_info_classes()) {
      const uint64_t id = info_class.id();
      const std::string& name = info_class.schema().name();
      if (name[name.length() - 1] == '0') {
        // Table 0 is a simple (non-tabletized) table with multiple columns.
        // Here we append checkers that mimics the sequences from kSeq0Table from
        // seq_gen_connector.h.

        schemas_.emplace(id, SeqGenConnector::kSeq0Table);

        uint32_t col_idx = 1;  // Start at 1, because column 0 is time.
        int_seq_checker_.emplace(TableTabletCol{id, "", col_idx++},
                                 std::make_unique<px::stirling::LinearSequence<int64_t>>(1, 1));
        int_seq_checker_.emplace(TableTabletCol{id, "", col_idx++},
                                 std::make_unique<px::stirling::ModuloSequence<int64_t>>(10));
        int_seq_checker_.emplace(
            TableTabletCol{id, "", col_idx++},
            std::make_unique<px::stirling::QuadraticSequence<int64_t>>(1, 0, 0));
        int_seq_checker_.emplace(TableTabletCol{id, "", col_idx++},
                                 std::make_unique<px::stirling::FibonacciSequence<int64_t>>());
        double_seq_checker_.emplace(
            TableTabletCol{id, "", col_idx++},
            std::make_unique<px::stirling::LinearSequence<double>>(3.14159, 0));

        num_processed_per_table_.emplace(id, 0);
      } else if (name[name.length() - 1] == '1') {
        // Table 0 is a tabletized table.
        // Here we append checkers that mimics the sequences from kSeq1Table from
        // seq_gen_connector.h. The modulo column from the table is used to form 8 distinct tablets.

        schemas_.emplace(id, SeqGenConnector::kSeq1Table);

        // Spread seq_gen's second table into tablets, based on its modulo column (mod 8).
        static const uint32_t kModulo = 8;
        for (uint32_t t = 0; t < kModulo; ++t) {
          std::string t_str = std::to_string(t);
          uint32_t col_idx = 1;  // Start at 1, because column 0 is time.
          int_seq_checker_.emplace(
              TableTabletCol{id, t_str, col_idx++},
              std::make_unique<px::stirling::LinearSequence<int64_t>>(2 * kModulo, 2 + (2 * t)));

          // The modulo is the tablet id, so after tabletization, it will appear as a constant.
          // So use a Linear Sequence with slope 0 to specify a constant expectation.
          int_seq_checker_.emplace(TableTabletCol{id, t_str, col_idx++},
                                   std::make_unique<px::stirling::LinearSequence<int64_t>>(0, t));
        }

        num_processed_per_table_.emplace(id, 0);
      }
    }

    num_processed_ = 0;
  }

  void TearDown() override {
    for (const auto& info_class : publish_proto_.published_info_classes()) {
      LOG(INFO) << absl::Substitute("Number of records processed: $0",
                                    num_processed_per_table_[info_class.id()]);
    }
  }

  Status AppendData(uint64_t table_id, TabletID tablet_id,
                    std::unique_ptr<ColumnWrapperRecordBatch> record_batch) {
    // Note: Implicit assumption (not checked here) is that all columns have the same size
    size_t num_records = (*record_batch)[0]->Size();
    CheckRecordBatch(table_id, tablet_id, num_records, *record_batch);
    return Status::OK();
  }

  void CheckRecordBatch(const uint64_t table_id, TabletID tablet_id, size_t num_records,
                        const ColumnWrapperRecordBatch& record_batch) {
    auto schema_elements = schemas_.at(table_id).elements();

    for (size_t i = 0; i < num_records; ++i) {
      uint32_t j = 0;

      for (const auto& col : record_batch) {
        TableTabletCol key{table_id, tablet_id, j};

        switch (schema_elements[j].type()) {
          case DataType::TIME64NS: {
            auto val = col->Get<Time64NSValue>(i).val;
            PX_UNUSED(val);
          } break;
          case DataType::INT64: {
            auto& checker = *(int_seq_checker_.at(key));
            EXPECT_EQ(checker(), col->Get<Int64Value>(i).val);
          } break;
          case DataType::FLOAT64: {
            auto& checker = *(double_seq_checker_.at(key));
            EXPECT_EQ(checker(), col->Get<Float64Value>(i).val);
          } break;
          default:
            CHECK(false) << absl::Substitute("Unrecognized type: $0",
                                             ToString(schema_elements[j].type()));
        }

        j++;
      }
    }

    num_processed_per_table_[table_id] += num_records;
    num_processed_ += num_records;
  }

  uint64_t NumProcessed() { return num_processed_; }
};

// Stress/regression test that hammers Stirling with sequences.
// A reference model checks the sequences are correct on the callback.
// This version uses synchronized subscriptions that occur while Stirling is stopped.
TEST_F(StirlingTest, hammer_time_on_stirling_synchronized_subscriptions) {
  uint32_t i = 0;
  while (NumProcessed() < kNumProcessedRequirement || i < kNumIterMin) {
    // Run Stirling data collector.
    ASSERT_OK(stirling_->RunAsThread());

    // Stay in this config for the specified amount of time.
    std::this_thread::sleep_for(kDurationPerIter);

    stirling_->Stop();

    i++;

    // In case we have a slow environment, break out of the test after some time.
    if (i > kNumIterMax) {
      break;
    }
  }

  EXPECT_GT(NumProcessed(), 0);
}

// Stress/regression test that hammers Stirling with sequences.
// A reference model checks the sequences are correct on the callback.
// This version uses on-the-fly subscriptions that occur while Stirling is running.
TEST_F(StirlingTest, hammer_time_on_stirling_on_the_fly_subs) {
  // Run Stirling data collector.
  ASSERT_OK(stirling_->RunAsThread());

  std::this_thread::sleep_for(kDurationPerIter);

  uint32_t i = 0;
  while (NumProcessed() < kNumProcessedRequirement || i < kNumIterMin) {
    // Stay in this config for the specified amount of time..
    std::this_thread::sleep_for(kDurationPerIter);

    i++;

    // In case we have a slow environment, break out of the test after some time.
    if (i > kNumIterMax) {
      break;
    }
  }

  stirling_->Stop();

  EXPECT_GT(NumProcessed(), 0);
}

TEST_F(StirlingTest, no_data_callback_defined) {
  stirling_->RegisterDataPushCallback(nullptr);

  // Should fail to run as a Stirling-managed thread.
  EXPECT_NOT_OK(stirling_->RunAsThread());

  // Should also fail to run as a caller-managed thread,
  // which means it should be immediately joinable.
  std::thread run_thread = std::thread(&Stirling::Run, stirling_.get());
  ASSERT_TRUE(run_thread.joinable());
  run_thread.join();
}

TEST_F(StirlingTest, register_and_immediate_remove_tracepoint) {
  for (int iter = 0; iter < 10; ++iter) {
    sole::uuid trace_id = sole::uuid4();
    auto program = std::make_unique<dynamic_tracing::ir::logical::TracepointDeployment>();
    program->add_tracepoints();
    stirling_->RegisterTracepoint(trace_id, std::move(program));
    ASSERT_OK(stirling_->RemoveTracepoint(trace_id));

    StatusOr<stirlingpb::Publish> s;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
      s = stirling_->GetTracepointInfo(trace_id);
      if (s.code() == px::statuspb::Code::NOT_FOUND) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);

    EXPECT_EQ(s.code(), px::statuspb::Code::NOT_FOUND);
  }
}

TEST_F(StirlingTest, reuse_tracepoint_uuid_after_immediate_remove) {
  for (int iter = 0; iter < 10; ++iter) {
    sole::uuid trace_id = sole::uuid4();

    // Generation 1: empty deployment (would produce "Nothing defined..." if not cancelled).
    auto prog_gen1 = std::make_unique<dynamic_tracing::ir::logical::TracepointDeployment>();
    stirling_->RegisterTracepoint(trace_id, std::move(prog_gen1));
    ASSERT_OK(stirling_->RemoveTracepoint(trace_id));

    // Generation 2: immediately reuse the same UUID with a distinct deployment (2 tracepoints ->
    // "Only one Tracepoint is currently supported."). Neither gen 1's Destroy nor gen 1's Deploy
    // may erase or overwrite gen 2's status.
    auto prog_gen2 = std::make_unique<dynamic_tracing::ir::logical::TracepointDeployment>();
    prog_gen2->add_tracepoints();
    prog_gen2->add_tracepoints();
    stirling_->RegisterTracepoint(trace_id, std::move(prog_gen2));

    StatusOr<stirlingpb::Publish> s;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
      s = stirling_->GetTracepointInfo(trace_id);
      if (s.code() != px::statuspb::Code::RESOURCE_UNAVAILABLE) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < deadline);

    EXPECT_EQ(s.code(), px::statuspb::Code::INTERNAL);
    EXPECT_EQ(s.msg(), "Only one Tracepoint is currently supported.");

    ASSERT_OK(stirling_->RemoveTracepoint(trace_id));
    do {
      s = stirling_->GetTracepointInfo(trace_id);
      if (s.code() == px::statuspb::Code::NOT_FOUND) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < deadline);
    EXPECT_EQ(s.code(), px::statuspb::Code::NOT_FOUND);
  }
}

TEST_F(StirlingTest, immediate_stop_and_destroy_drains_dynamic_trace_threads) {
  for (int iter = 0; iter < 5; ++iter) {
    // Case 1: explicit Stop() immediately followed by destruction while detached ops are starting.
    {
      auto stirling = Stirling::Create(std::make_unique<SourceRegistry>());
      for (int i = 0; i < 4; ++i) {
        sole::uuid trace_id = sole::uuid4();
        auto program = std::make_unique<dynamic_tracing::ir::logical::TracepointDeployment>();
        program->add_tracepoints();
        stirling->RegisterTracepoint(trace_id, std::move(program));
        ASSERT_OK(stirling->RemoveTracepoint(trace_id));
      }
      stirling->Stop();
    }

    // Case 2: direct ~StirlingImpl() destruction without prior Stop().
    {
      auto stirling = Stirling::Create(std::make_unique<SourceRegistry>());
      sole::uuid trace_id = sole::uuid4();
      auto program = std::make_unique<dynamic_tracing::ir::logical::TracepointDeployment>();
      program->add_tracepoints();
      stirling->RegisterTracepoint(trace_id, std::move(program));
      ASSERT_OK(stirling->RemoveTracepoint(trace_id));
    }
  }
}

class ThrowingSourceConnector : public SourceConnector {
 public:
  static constexpr std::string_view kName = "throwing_test_source";
  static constexpr auto kSamplingPeriod = std::chrono::milliseconds{10};
  static constexpr auto kPushPeriod = std::chrono::milliseconds{10};
  static constexpr DataElement kElements[] = {
      {"time_", "Timestamp", types::DataType::TIME64NS, types::SemanticType::ST_NONE,
       types::PatternType::METRIC_COUNTER},
      {"val", "Value", types::DataType::INT64, types::SemanticType::ST_NONE,
       types::PatternType::GENERAL},
  };
  static constexpr auto kTable =
      DataTableSchema("throwing_test_table", "Table for throwing source test", kElements);
  static constexpr auto kTables = MakeArray(kTable);

  static std::atomic<int>* throw_count;
  static std::atomic<int>* stop_count;
  static std::atomic<int>* failure_cb_count;
  static statuspb::Code* failure_cb_code;

  static std::unique_ptr<SourceConnector> Create(std::string_view name) {
    return std::unique_ptr<SourceConnector>(new ThrowingSourceConnector(name));
  }

 protected:
  explicit ThrowingSourceConnector(std::string_view name) : SourceConnector(name, kTables) {
    set_runtime_failure_callback([](const Status& err) {
      if (failure_cb_count != nullptr) {
        failure_cb_count->fetch_add(1);
      }
      if (failure_cb_code != nullptr) {
        *failure_cb_code = err.code();
      }
    });
  }

  Status InitImpl() override {
    sampling_freq_mgr_.set_period(kSamplingPeriod);
    push_freq_mgr_.set_period(kPushPeriod);
    return Status::OK();
  }

  void TransferDataImpl(ConnectorContext* /* ctx */) override {
    throw_count->fetch_add(1);
    throw std::runtime_error("boom");
  }

  Status StopImpl() override {
    stop_count->fetch_add(1);
    return Status::OK();
  }
};

std::atomic<int>* ThrowingSourceConnector::throw_count = nullptr;
std::atomic<int>* ThrowingSourceConnector::stop_count = nullptr;
std::atomic<int>* ThrowingSourceConnector::failure_cb_count = nullptr;
statuspb::Code* ThrowingSourceConnector::failure_cb_code = nullptr;

TEST(StirlingRunCoreIsolationTest, throwing_source_stopped_once_while_healthy_source_continues) {
  std::atomic<int> throw_count{0};
  std::atomic<int> stop_count{0};
  std::atomic<int> failure_cb_count{0};
  statuspb::Code failure_cb_code = statuspb::OK;
  ThrowingSourceConnector::throw_count = &throw_count;
  ThrowingSourceConnector::stop_count = &stop_count;
  ThrowingSourceConnector::failure_cb_count = &failure_cb_count;
  ThrowingSourceConnector::failure_cb_code = &failure_cb_code;

  auto registry = std::make_unique<SourceRegistry>();
  registry->RegisterOrDie<ThrowingSourceConnector>("throwing_source");
  registry->RegisterOrDie<SeqGenConnector>("healthy_sequences");

  auto stirling = Stirling::Create(std::move(registry));
  std::atomic<int> healthy_batches{0};
  stirling->RegisterDataPushCallback(
      [&healthy_batches](uint64_t /* table_id */, types::TabletID /* tablet_id */,
                         std::unique_ptr<ColumnWrapperRecordBatch> /* data */) {
        healthy_batches.fetch_add(1);
        return Status::OK();
      });

  ASSERT_OK(stirling->RunAsThread());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (healthy_batches.load() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  // Allow multiple 10ms ticks after healthy batches arrive to ensure the throwing source
  // is not retried.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  stirling->Stop();

  EXPECT_EQ(throw_count.load(), 1);
  EXPECT_EQ(stop_count.load(), 1);
  EXPECT_EQ(failure_cb_count.load(), 1);
  EXPECT_EQ(failure_cb_code, statuspb::INTERNAL);
  EXPECT_GT(healthy_batches.load(), 0);
}

class FailingInitSourceConnector : public SourceConnector {
 public:
  static constexpr std::string_view kName = "failing_init_test_source";
  static constexpr auto kTables = MakeArray(SeqGenConnector::kSeq0Table);

  static std::unique_ptr<SourceConnector> Create(std::string_view name) {
    return std::unique_ptr<SourceConnector>(new FailingInitSourceConnector(name));
  }

 protected:
  explicit FailingInitSourceConnector(std::string_view name) : SourceConnector(name, kTables) {}
  Status InitImpl() override { return error::Internal("simulated init failure"); }
  void TransferDataImpl(ConnectorContext* /*ctx*/) override {}
  Status StopImpl() override { return Status::OK(); }
};

namespace {

std::optional<double> FindMetricValueByConnector(const std::string& metric_name,
                                                 const std::string& connector_name) {
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name != metric_name) {
      continue;
    }
    for (const auto& metric : family.metric) {
      for (const auto& label : metric.label) {
        if (label.name == "connector" && label.value == connector_name) {
          if (family.type == prometheus::MetricType::Gauge) {
            return metric.gauge.value;
          }
          if (family.type == prometheus::MetricType::Counter) {
            return metric.counter.value;
          }
        }
      }
    }
  }
  return std::nullopt;
}

}  // namespace

TEST(StirlingSourceStatusMetricsTest, records_active_and_failed_connectors) {
  TestOnlyResetMetricsRegistry();

  auto registry = std::make_unique<SourceRegistry>();
  registry->RegisterOrDie<SeqGenConnector>("active_source");
  registry->RegisterOrDie<FailingInitSourceConnector>("failed_source");

  auto stirling = Stirling::Create(std::move(registry));
  stirling->Stop();

  EXPECT_EQ(FindMetricValueByConnector("stirling_source_connector_status", "active_source"), 1.0);
  EXPECT_EQ(
      FindMetricValueByConnector("stirling_source_connector_init_failures_total", "active_source"),
      0.0);
  EXPECT_EQ(FindMetricValueByConnector("stirling_source_connector_status", "failed_source"), 0.0);
  EXPECT_EQ(
      FindMetricValueByConnector("stirling_source_connector_init_failures_total", "failed_source"),
      1.0);
}

namespace {

struct SlowSiblingSharedState {
  absl::Mutex mu;
  bool entered_slow_transfer ABSL_GUARDED_BY(mu) = false;
  bool release_slow_transfer ABSL_GUARDED_BY(mu) = false;
  int completed_slow_transfers ABSL_GUARDED_BY(mu) = 0;
  bool slow_blocked_once = false;
};

class BlockingSlowSourceConnector final : public SourceConnector {
 public:
  static constexpr std::string_view kName = "blocking_slow_source";
  static constexpr DataElement kElements[] = {
      {"time_", "Timestamp", types::DataType::TIME64NS, types::SemanticType::ST_NONE,
       types::PatternType::METRIC_COUNTER},
      {"val", "Value", types::DataType::INT64, types::SemanticType::ST_NONE,
       types::PatternType::GENERAL},
  };
  static constexpr auto kTable =
      DataTableSchema("blocking_slow_table", "Table for slow blocking source test", kElements);
  static constexpr auto kTables = MakeArray(kTable);

  static SlowSiblingSharedState* state;

  static std::unique_ptr<SourceConnector> Create(std::string_view name) {
    return std::unique_ptr<SourceConnector>(new BlockingSlowSourceConnector(name));
  }

 protected:
  explicit BlockingSlowSourceConnector(std::string_view name) : SourceConnector(name, kTables) {}

  Status InitImpl() override {
    sampling_freq_mgr_.set_period(std::chrono::milliseconds{10});
    push_freq_mgr_.set_period(std::chrono::milliseconds{100});
    return Status::OK();
  }

  void TransferDataImpl(ConnectorContext* /*ctx*/) override {
    if (state != nullptr && !state->slow_blocked_once) {
      state->slow_blocked_once = true;
      {
        absl::MutexLock lock(&state->mu);
        state->entered_slow_transfer = true;
        state->mu.AwaitWithTimeout(absl::Condition(&state->release_slow_transfer),
                                   absl::Milliseconds(400));
        ++state->completed_slow_transfers;
      }
    }
    auto* data_table = data_tables_[0];
    const uint64_t ts = AdjustedSteadyClockNowNS();
    DataTable::RecordBuilder<&kTable> r(data_table, ts);
    r.Append<r.ColIndex("time_")>(ts);
    r.Append<r.ColIndex("val")>(1);
  }

  Status StopImpl() override { return Status::OK(); }
};

SlowSiblingSharedState* BlockingSlowSourceConnector::state = nullptr;

struct DedicatedWorkerTestState {
  std::atomic<int> transfer_data_calls{0};
  std::atomic<int> worker_start_calls{0};
  std::atomic<int> stop_calls{0};
  std::atomic<bool> final_flush_executed{false};
};

class DedicatedWorkerTestSourceConnector final : public SourceConnector {
 public:
  static constexpr std::string_view kName = "dedicated_worker_source";
  static constexpr DataElement kElements[] = {
      {"time_", "Timestamp", types::DataType::TIME64NS, types::SemanticType::ST_NONE,
       types::PatternType::METRIC_COUNTER},
      {"seq", "Sequence", types::DataType::INT64, types::SemanticType::ST_NONE,
       types::PatternType::GENERAL},
  };
  static constexpr auto kTable = DataTableSchema(
      "dedicated_worker_table", "Table for dedicated worker source test", kElements);
  static constexpr auto kTables = MakeArray(kTable);

  static DedicatedWorkerTestState* state;

  static std::unique_ptr<SourceConnector> Create(std::string_view name) {
    return std::unique_ptr<SourceConnector>(new DedicatedWorkerTestSourceConnector(name));
  }

  ~DedicatedWorkerTestSourceConnector() override { StopWorker(); }

  bool HasDedicatedWorker() const override { return true; }

  void StartDedicatedWorker(DataPushCallback agent_callback,
                            TableReadyCallback table_ready_callback) override {
    absl::MutexLock lock(&mu_);
    if (started_ || stopped() || agent_callback == nullptr) {
      return;
    }
    if (state != nullptr) {
      state->worker_start_calls.fetch_add(1);
    }
    push_cb_ = std::move(agent_callback);
    ready_cb_ = std::move(table_ready_callback);
    stop_worker_ = false;
    started_ = true;
    worker_ = std::thread(&DedicatedWorkerTestSourceConnector::WorkerLoop, this);
  }

 protected:
  explicit DedicatedWorkerTestSourceConnector(std::string_view name)
      : SourceConnector(name, kTables) {}

  Status InitImpl() override {
    sampling_freq_mgr_.set_period(std::chrono::milliseconds{10});
    push_freq_mgr_.set_period(std::chrono::milliseconds{100});
    return Status::OK();
  }

  void TransferDataImpl(ConnectorContext* /*ctx*/) override {
    if (state != nullptr) {
      state->transfer_data_calls.fetch_add(1);
    }
  }

  Status StopImpl() override {
    StopWorker();
    if (state != nullptr) {
      state->stop_calls.fetch_add(1);
    }
    return Status::OK();
  }

 private:
  void AppendAndPushOneRecord() {
    auto* data_table = data_tables_[0];
    const uint64_t ts = AdjustedSteadyClockNowNS();
    {
      DataTable::RecordBuilder<&kTable> r(data_table, ts);
      r.Append<r.ColIndex("time_")>(ts);
      r.Append<r.ColIndex("seq")>(next_seq_++);
    }
    PushData(push_cb_, ready_cb_);
  }

  void WorkerLoop() {
    while (!stopped()) {
      {
        absl::MutexLock lock(&mu_);
        if (stop_worker_) {
          break;
        }
      }
      AppendAndPushOneRecord();
      absl::MutexLock lock(&mu_);
      mu_.AwaitWithTimeout(absl::Condition(&stop_worker_), absl::Milliseconds(15));
    }

    // Exercise DataTable after Stop() is requested to verify RemoveSource/Stop keeps
    // InfoClassManager and its DataTable alive until the dedicated worker thread joins.
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    AppendAndPushOneRecord();
    if (state != nullptr) {
      state->final_flush_executed.store(true);
    }
  }

  void StopWorker() {
    {
      absl::MutexLock lock(&mu_);
      stop_worker_ = true;
    }
    if (worker_.joinable() && std::this_thread::get_id() != worker_.get_id()) {
      worker_.join();
    }
  }

  absl::Mutex mu_;
  bool started_ ABSL_GUARDED_BY(mu_) = false;
  bool stop_worker_ ABSL_GUARDED_BY(mu_) = false;
  DataPushCallback push_cb_;
  TableReadyCallback ready_cb_;
  int64_t next_seq_ = 1;
  std::thread worker_;
};

DedicatedWorkerTestState* DedicatedWorkerTestSourceConnector::state = nullptr;

}  // namespace

TEST(StirlingDedicatedWorkerTest, DedicatedWorkerPushesDuringSlowSiblingAndStopsBeforeTableFree) {
  SlowSiblingSharedState slow_state;
  DedicatedWorkerTestState dedicated_state;
  BlockingSlowSourceConnector::state = &slow_state;
  DedicatedWorkerTestSourceConnector::state = &dedicated_state;

  auto registry = std::make_unique<SourceRegistry>();
  registry->RegisterOrDie<BlockingSlowSourceConnector>("blocking_slow_source");
  registry->RegisterOrDie<DedicatedWorkerTestSourceConnector>("dedicated_worker_source");

  auto stirling = Stirling::Create(std::move(registry));

  stirlingpb::Publish publish_pb;
  stirling->GetPublishProto(&publish_pb);
  uint64_t dedicated_table_id = UINT64_MAX;
  for (const auto& ic : publish_pb.published_info_classes()) {
    if (ic.schema().name() == "dedicated_worker_table") {
      dedicated_table_id = ic.id();
    }
  }
  ASSERT_NE(dedicated_table_id, UINT64_MAX);

  std::atomic<int> dedicated_batches{0};
  stirling->RegisterDataPushCallback([&dedicated_batches, dedicated_table_id](
                                         uint64_t table_id, types::TabletID /*tablet_id*/,
                                         std::unique_ptr<ColumnWrapperRecordBatch> record_batch) {
    if (table_id == dedicated_table_id && !record_batch->empty() &&
        (*record_batch)[0]->Size() > 0) {
      dedicated_batches.fetch_add(1);
    }
    return Status::OK();
  });

  ASSERT_OK(stirling->RunAsThread());

  // Wait until RunCore enters the 400 ms blocking TransferDataImpl on BlockingSlowSourceConnector.
  {
    absl::MutexLock lock(&slow_state.mu);
    ASSERT_TRUE(slow_state.mu.AwaitWithTimeout(absl::Condition(&slow_state.entered_slow_transfer),
                                               absl::Seconds(5)));
  }

  const int batches_at_block_start = dedicated_batches.load();

  // Sleep 220 ms while RunCore remains blocked inside the 400 ms TransferDataImpl call.
  std::this_thread::sleep_for(std::chrono::milliseconds{220});

  const int batches_during_block = dedicated_batches.load();
  {
    absl::MutexLock lock(&slow_state.mu);
    EXPECT_EQ(slow_state.completed_slow_transfers, 0)
        << "BlockingSlowSourceConnector should still be inside its 400 ms sleep.";
  }
  EXPECT_GE(batches_during_block - batches_at_block_start, 4)
      << "Dedicated worker must keep draining and pushing while RunCore is blocked.";

  // Release the slow source and wait for its TransferDataImpl to finish so info_class_mgrs_lock_
  // is free, then verify RemoveSource joins the dedicated worker BEFORE freeing its DataTable.
  {
    absl::MutexLock lock(&slow_state.mu);
    slow_state.release_slow_transfer = true;
    ASSERT_TRUE(slow_state.mu.AwaitWithTimeout(
        absl::Condition(
            +[](int* completed) { return *completed >= 1; }, &slow_state.completed_slow_transfers),
        absl::Seconds(5)));
  }

  const int batches_before_remove = dedicated_batches.load();
  ASSERT_OK(stirling->RemoveSourceForTesting("dedicated_worker_source"));
  EXPECT_TRUE(dedicated_state.final_flush_executed.load());
  EXPECT_EQ(dedicated_state.stop_calls.load(), 1);
  EXPECT_GT(dedicated_batches.load(), batches_before_remove);

  stirlingpb::Publish publish_after_remove;
  stirling->GetPublishProto(&publish_after_remove);
  for (const auto& ic : publish_after_remove.published_info_classes()) {
    EXPECT_NE(ic.schema().name(), "dedicated_worker_table");
  }
  EXPECT_EQ(stirling->RemoveSourceForTesting("dedicated_worker_source").code(),
            statuspb::NOT_FOUND);

  stirling->Stop();

  EXPECT_EQ(dedicated_state.worker_start_calls.load(), 1);
  EXPECT_EQ(dedicated_state.transfer_data_calls.load(), 0);

  BlockingSlowSourceConnector::state = nullptr;
  DedicatedWorkerTestSourceConnector::state = nullptr;
}

}  // namespace stirling
}  // namespace px
