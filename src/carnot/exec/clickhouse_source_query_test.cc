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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>

#include "src/carnot/exec/clickhouse_source_node.h"
#include "src/carnot/plan/operators.h"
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

}  // namespace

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
  const bool prev_unrestricted = FLAGS_allow_unrestricted_clickhouse_dsn;
  const int64_t prev_cap = FLAGS_clickhouse_max_rows_per_query;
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

  FLAGS_allow_unrestricted_clickhouse_dsn = prev_unrestricted;
  FLAGS_clickhouse_max_rows_per_query = prev_cap;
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

}  // namespace exec
}  // namespace carnot
}  // namespace px
