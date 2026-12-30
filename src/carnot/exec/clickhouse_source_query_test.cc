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

#include "src/carnot/exec/clickhouse_source_node.h"

#include <arrow/array.h>
#include <clickhouse/columns/numeric.h>
#include <clickhouse/columns/string.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "src/carnot/planpb/plan.pb.h"
#include "src/common/testing/testing.h"

DECLARE_bool(allow_unrestricted_clickhouse_dsn);
DECLARE_int64(clickhouse_max_rows_per_query);

namespace px {
namespace carnot {
namespace exec {

using ::testing::HasSubstr;
using ::testing::Not;

namespace {

class BuildQueryTestNode : public ClickHouseSourceNode {
 public:
  using ClickHouseSourceNode::BuildQuery;
  using ClickHouseSourceNode::InitImpl;
};

using SelectHandlerFn =
    std::function<void(const std::string&, const std::function<void(const clickhouse::Block&)>&)>;

class FakeSelectClickHouseSourceNode : public ClickHouseSourceNode {
 public:
  explicit FakeSelectClickHouseSourceNode(SelectHandlerFn fn) : select_fn_(std::move(fn)) {}

  using ClickHouseSourceNode::num_buffered_blocks;

 protected:
  Status OpenImpl(ExecState*) override { return Status::OK(); }

  void RunSelectQuery(const std::string& query,
                      const std::function<void(const clickhouse::Block&)>& on_block) override {
    select_fn_(query, on_block);
  }

 private:
  SelectHandlerFn select_fn_;
};

struct RecordedBatchMeta {
  int64_t num_rows = 0;
  bool eow = false;
  bool eos = false;
  bool truncated = false;
  std::vector<std::string> strings;
};

class RecordingSinkNode : public SinkNode {
 public:
  const std::vector<RecordedBatchMeta>& batches() const { return batches_; }

 protected:
  std::string DebugStringImpl() override { return "RecordingSinkNode"; }
  Status InitImpl(const plan::Operator&) override { return Status::OK(); }
  Status PrepareImpl(ExecState*) override { return Status::OK(); }
  Status OpenImpl(ExecState*) override { return Status::OK(); }
  Status CloseImpl(ExecState*) override { return Status::OK(); }

  Status ConsumeNextImpl(ExecState*, const RowBatch& rb, size_t) override {
    RecordedBatchMeta meta;
    meta.num_rows = rb.num_rows();
    meta.eow = rb.eow();
    meta.eos = rb.eos();
    meta.truncated = rb.truncated();
    if (rb.num_columns() >= 2 && rb.num_rows() > 0) {
      auto str_arr = std::static_pointer_cast<arrow::StringArray>(rb.ColumnAt(1));
      for (int64_t i = 0; i < rb.num_rows(); ++i) {
        meta.strings.push_back(str_arr->GetString(i));
      }
    }
    batches_.push_back(std::move(meta));
    return Status::OK();
  }

 private:
  std::vector<RecordedBatchMeta> batches_;
};

clickhouse::Block MakeTestBlock(size_t start_idx, size_t num_rows) {
  clickhouse::Block block;
  auto ts_col = std::make_shared<clickhouse::ColumnUInt64>();
  auto msg_col = std::make_shared<clickhouse::ColumnString>();
  for (size_t i = 0; i < num_rows; ++i) {
    const size_t row_id = start_idx + i;
    ts_col->Append(1700000000000000000ULL + row_id);
    // Exceed small-string optimization capacity so heap lifetime bugs surface deterministically.
    msg_col->Append("payload_row_" + std::to_string(row_id) + "_" + std::string(96, 'x'));
  }
  block.AppendColumn("event_time", ts_col);
  block.AppendColumn("msg", msg_col);
  return block;
}

std::unique_ptr<plan::Operator> MakeSourcePlanOp(int32_t batch_size) {
  planpb::Operator op;
  op.set_op_type(planpb::OperatorType::CLICKHOUSE_SOURCE_OPERATOR);
  auto* ch_op = op.mutable_clickhouse_source_op();
  ch_op->set_host("localhost");
  ch_op->set_port(9000);
  ch_op->set_database("default");
  ch_op->set_query("SELECT event_time, msg FROM events");
  ch_op->set_timestamp_column("event_time");
  ch_op->set_batch_size(batch_size);
  return plan::ClickHouseSourceOperator::FromProto(op, 1);
}

}  // namespace

TEST(ClickHouseSourceQueryTest, DefaultMaxRowsPerQueryIs25000) {
  EXPECT_EQ(FLAGS_clickhouse_max_rows_per_query, 25000);
}

TEST(ClickHouseSourceQueryTest, AppendsOrderByDescAndCapPlusOneWithoutOffset) {
  EXPECT_EQ(ApplyClickHouseRowCap("SELECT a, b FROM events", "event_time", 100),
            "SELECT a, b FROM events ORDER BY event_time DESC LIMIT 101");
  EXPECT_EQ(ApplyClickHouseRowCap("SELECT a, b FROM events", "", 100),
            "SELECT a, b FROM events ORDER BY 1 DESC LIMIT 101");
  EXPECT_EQ(ApplyClickHouseRowCap("SELECT a, b FROM events ORDER BY a", "event_time", 100),
            "SELECT a, b FROM events ORDER BY a LIMIT 101");
}

TEST(ClickHouseSourceQueryTest, HandlesExplicitLimitWithPlusOneTruncationProbe) {
  EXPECT_EQ(ApplyClickHouseRowCap("SELECT a FROM events LIMIT 50", "event_time", 100),
            "SELECT a FROM events LIMIT 51");
  EXPECT_EQ(ApplyClickHouseRowCap("SELECT a FROM events LIMIT 100", "event_time", 100),
            "SELECT a FROM events LIMIT 101");
  EXPECT_EQ(ApplyClickHouseRowCap("SELECT a FROM events LIMIT 5000", "event_time", 100),
            "SELECT a FROM events LIMIT 101");
  EXPECT_EQ(
      ApplyClickHouseRowCap("SELECT a FROM events LIMIT 5000 SETTINGS max_threads=2", "ts", 100),
      "SELECT a FROM events LIMIT 101 SETTINGS max_threads=2");
  EXPECT_EQ(ApplyClickHouseRowCap("SELECT a FROM events LIMIT 10, 500;", "ts", 100),
            "SELECT * FROM (SELECT a FROM events LIMIT 10, 500) LIMIT 101");
  EXPECT_EQ(ParseExplicitTopLevelLimit("SELECT a FROM events LIMIT 50"), 50);
  EXPECT_EQ(ParseExplicitTopLevelLimit("SELECT a FROM events LIMIT 10, 500"), std::nullopt);
}

TEST(ClickHouseSourceQueryTest, CapDisabledOmitsLimitAndOffsetForUnboundedQuery) {
  EXPECT_EQ(ApplyClickHouseRowCap("SELECT a FROM events", "event_time", 0),
            "SELECT a FROM events ORDER BY event_time DESC");
  EXPECT_EQ(ApplyClickHouseRowCap("SELECT a FROM events LIMIT 50", "event_time", 0),
            "SELECT a FROM events LIMIT 51");
}

TEST(ClickHouseSourceQueryTest, IgnoresLimitInsideQuotedStringLiteral) {
  const std::string q = "SELECT a FROM events WHERE msg = ' limit 5 '";
  EXPECT_EQ(ApplyClickHouseRowCap(q, "event_time", 25),
            "SELECT a FROM events WHERE msg = ' limit 5 ' ORDER BY event_time DESC LIMIT 26");
}

TEST(ClickHouseSourceQueryTest, BuildQueryUsesMaxRowsFlagAndNoOffset) {
  gflags::FlagSaver saver;
  FLAGS_allow_unrestricted_clickhouse_dsn = true;
  FLAGS_clickhouse_max_rows_per_query = 250;

  planpb::Operator op;
  op.set_op_type(planpb::OperatorType::CLICKHOUSE_SOURCE_OPERATOR);
  auto* ch_op = op.mutable_clickhouse_source_op();
  ch_op->set_host("localhost");
  ch_op->set_port(9000);
  ch_op->set_database("default");
  ch_op->set_query("SELECT event_time, msg FROM events WHERE msg = ' limit 9 '");
  ch_op->set_timestamp_column("event_time");
  ch_op->set_batch_size(64);

  auto plan_op = plan::ClickHouseSourceOperator::FromProto(op, 1);
  BuildQueryTestNode node;
  ASSERT_OK(node.InitImpl(*plan_op));

  const std::string built = node.BuildQuery();
  EXPECT_THAT(built, HasSubstr("ORDER BY event_time DESC LIMIT 251"));
  EXPECT_THAT(built, Not(HasSubstr("OFFSET")));
}

TEST(ClickHouseSourceQueryTest, ShouldBufferClickHouseBlockTracksTruncation) {
  bool truncated = false;
  EXPECT_FALSE(ShouldBufferClickHouseBlock(0, 0, 10, &truncated));
  EXPECT_FALSE(truncated);

  // Exactly reaching cap does not truncate.
  EXPECT_TRUE(ShouldBufferClickHouseBlock(0, 6, 10, &truncated));
  EXPECT_FALSE(truncated);
  EXPECT_TRUE(ShouldBufferClickHouseBlock(6, 4, 10, &truncated));
  EXPECT_FALSE(truncated);

  // Straddling block sets truncated=true and is kept for slicing.
  truncated = false;
  EXPECT_TRUE(ShouldBufferClickHouseBlock(6, 5, 10, &truncated));
  EXPECT_TRUE(truncated);

  // Block arriving once cap is already reached sets truncated=true and is dropped.
  truncated = false;
  EXPECT_FALSE(ShouldBufferClickHouseBlock(10, 1, 10, &truncated));
  EXPECT_TRUE(truncated);

  // Cap disabled (0) buffers all non-empty blocks without truncating.
  truncated = false;
  EXPECT_TRUE(ShouldBufferClickHouseBlock(1000000, 500, 0, &truncated));
  EXPECT_FALSE(truncated);
}

TEST(ClickHouseSourceQueryTest, GenerateNextConvertsRowCapBoundarySliceBeforeClearingBlocks) {
  gflags::FlagSaver saver;
  FLAGS_allow_unrestricted_clickhouse_dsn = true;
  FLAGS_clickhouse_max_rows_per_query = 100;

  auto plan_op = MakeSourcePlanOp(/*batch_size*/ 32);
  RowDescriptor out_desc({types::DataType::INT64, types::DataType::STRING});

  FakeSelectClickHouseSourceNode node(
      [](const std::string&, const std::function<void(const clickhouse::Block&)>& on_block) {
        // Initial 0-row header block followed by two 60-row data blocks (120 > 100 cap).
        on_block(clickhouse::Block{});
        on_block(MakeTestBlock(0, 60));
        on_block(MakeTestBlock(60, 60));
      });

  RecordingSinkNode sink;
  ASSERT_OK(sink.Init(*plan_op, out_desc, {out_desc}));
  ASSERT_OK(node.Init(*plan_op, out_desc, {}));
  node.AddChild(&sink, 0);
  ASSERT_OK(node.Prepare(nullptr));
  ASSERT_OK(node.Open(nullptr));

  while (node.NextBatchReady()) {
    ASSERT_OK(node.GenerateNext(nullptr));
  }
  ASSERT_OK(node.Close(nullptr));

  ASSERT_EQ(sink.batches().size(), 4U);
  EXPECT_EQ(sink.batches()[0].num_rows, 32);
  EXPECT_FALSE(sink.batches()[0].eos);
  EXPECT_FALSE(sink.batches()[0].truncated);

  EXPECT_EQ(sink.batches()[1].num_rows, 28);
  EXPECT_FALSE(sink.batches()[1].eos);
  EXPECT_FALSE(sink.batches()[1].truncated);

  EXPECT_EQ(sink.batches()[2].num_rows, 32);
  EXPECT_FALSE(sink.batches()[2].eos);
  EXPECT_FALSE(sink.batches()[2].truncated);

  EXPECT_EQ(sink.batches()[3].num_rows, 8);
  EXPECT_TRUE(sink.batches()[3].eow);
  EXPECT_TRUE(sink.batches()[3].eos);
  EXPECT_TRUE(sink.batches()[3].truncated);
  ASSERT_EQ(sink.batches()[3].strings.size(), 8U);
  EXPECT_EQ(sink.batches()[3].strings.front(), "payload_row_92_" + std::string(96, 'x'));
  EXPECT_EQ(sink.batches()[3].strings.back(), "payload_row_99_" + std::string(96, 'x'));
  EXPECT_EQ(node.num_buffered_blocks(), 0U);
}

TEST(ClickHouseSourceQueryTest, MidBatchExceptionReturnsErrorStatusAndClearsBufferedState) {
  gflags::FlagSaver saver;
  FLAGS_allow_unrestricted_clickhouse_dsn = true;
  FLAGS_clickhouse_max_rows_per_query = 25000;

  auto plan_op = MakeSourcePlanOp(/*batch_size*/ 32);
  RowDescriptor out_desc({types::DataType::INT64, types::DataType::STRING});

  {
    FakeSelectClickHouseSourceNode node(
        [](const std::string&, const std::function<void(const clickhouse::Block&)>& on_block) {
          on_block(MakeTestBlock(0, 40));
          throw std::runtime_error(
              "DB::Exception: Memory limit (for query) exceeded: would use 1.00 GiB");
        });

    RecordingSinkNode sink;
    ASSERT_OK(sink.Init(*plan_op, out_desc, {out_desc}));
    ASSERT_OK(node.Init(*plan_op, out_desc, {}));
    node.AddChild(&sink, 0);
    ASSERT_OK(node.Prepare(nullptr));
    ASSERT_OK(node.Open(nullptr));

    Status s = node.GenerateNext(nullptr);
    ASSERT_NOT_OK(s);
    EXPECT_THAT(s.msg(), HasSubstr("Memory limit (for query) exceeded"));
    EXPECT_TRUE(sink.batches().empty());
    EXPECT_EQ(node.num_buffered_blocks(), 0U);
    EXPECT_FALSE(node.NextBatchReady());
  }

  {
    FakeSelectClickHouseSourceNode node(
        [](const std::string&, const std::function<void(const clickhouse::Block&)>& on_block) {
          on_block(MakeTestBlock(0, 16));
          throw 42;
        });

    RecordingSinkNode sink;
    ASSERT_OK(sink.Init(*plan_op, out_desc, {out_desc}));
    ASSERT_OK(node.Init(*plan_op, out_desc, {}));
    node.AddChild(&sink, 0);
    ASSERT_OK(node.Prepare(nullptr));
    ASSERT_OK(node.Open(nullptr));

    Status s = node.GenerateNext(nullptr);
    ASSERT_NOT_OK(s);
    EXPECT_THAT(s.msg(), HasSubstr("unknown exception"));
    EXPECT_TRUE(sink.batches().empty());
    EXPECT_EQ(node.num_buffered_blocks(), 0U);
    EXPECT_FALSE(node.NextBatchReady());
  }
}

}  // namespace exec
}  // namespace carnot
}  // namespace px
