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

#include <memory>
#include <string>
#include <vector>

#include "src/carnot/planner/compiler/analyzer/resolve_types_rule.h"
#include "src/carnot/planner/distributed/splitter/presplit_optimizer/clickhouse_pushdown_rule.h"
#include "src/carnot/planner/distributed/splitter/presplit_optimizer/presplit_optimizer.h"
#include "src/carnot/planner/ir/clickhouse_source_ir.h"
#include "src/carnot/planner/test_utils.h"

namespace px {
namespace carnot {
namespace planner {
namespace distributed {

using compiler::ResolveTypesRule;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;

class ClickHousePushdownTest : public testutils::DistributedRulesTest {
 protected:
  ClickHouseSourceIR* MakeCachedClickHouseSource(
      const std::string& table_name, const table_store::schema::Relation& rel,
      const absl::flat_hash_map<std::string, std::string>& ch_types, int64_t start_ns) {
    const std::string key = "ch.local:9000/default/pixie/" + table_name;
    (*compiler_state_->clickhouse_schema_cache())[key] = CachedClickHouseSchema{rel, ch_types};
    auto* src =
        graph
            ->CreateNode<ClickHouseSourceIR>(ast, table_name, std::vector<std::string>{},
                                             "ch.local", 9000, "default", "", "pixie", "event_time")
            .ConsumeValueOrDie();
    src->SetTimeStartNS(start_ns);
    return src;
  }

  FuncIR* MakeBinOp(FuncIR::Opcode code, const std::string& op, const std::string& name,
                    ExpressionIR* lhs, ExpressionIR* rhs) {
    std::vector<ExpressionIR*> args{lhs, rhs};
    return graph->CreateNode<FuncIR>(ast, FuncIR::Op{code, op, name}, args).ConsumeValueOrDie();
  }
};

TEST_F(ClickHousePushdownTest, PushesPredicatesLimitAndUInt64NanoTimestamp) {
  Relation rel({types::DataType::INT64, types::DataType::STRING, types::DataType::STRING,
                types::DataType::INT64},
               {"event_time", "rule_id", "message", "sev"});
  auto* src = MakeCachedClickHouseSource(
      "event_logs", rel,
      {{"event_time", "UInt64"}, {"rule_id", "String"}, {"message", "String"}, {"sev", "Int64"}},
      1798014000123456789LL);

  auto* eq_rule = MakeEqualsFunc(MakeColumn("rule_id", 0), MakeString("R0001"));
  auto* sev_ge =
      graph
          ->CreateNode<FuncIR>(ast, FuncIR::Op{FuncIR::Opcode::gteq, ">=", "greaterThanEqual"},
                               std::vector<ExpressionIR*>{MakeColumn("sev", 0), MakeInt(5)})
          .ConsumeValueOrDie();
  auto* contains_fn =
      graph
          ->CreateNode<FuncIR>(
              ast, FuncIR::Op{FuncIR::Opcode::non_op, "", "contains"},
              std::vector<ExpressionIR*>{MakeColumn("message", 0), MakeString("o'reilly\\pod")})
          .ConsumeValueOrDie();
  auto* and1 = MakeAndFunc(eq_rule, sev_ge);
  auto* and2 = MakeAndFunc(and1, contains_fn);

  FilterIR* filter = MakeFilter(src, and2);
  LimitIR* limit = MakeLimit(filter, 200);
  MemorySinkIR* sink = MakeMemSink(limit, "out", {});

  ResolveTypesRule type_rule(compiler_state_.get());
  ASSERT_OK(type_rule.Execute(graph.get()));

  auto opt = PreSplitOptimizer::Create(compiler_state_.get()).ConsumeValueOrDie();
  ASSERT_OK(opt->Execute(graph.get()));

  // FilterIR was 100% pushed and removed; LimitIR remains in Carnot for global Kelvin merge.
  EXPECT_EQ(graph->FindNodesThatMatch(Filter()).size(), 0U);
  EXPECT_THAT(limit->parents(), ElementsAre(src));
  EXPECT_THAT(sink->parents(), ElementsAre(limit));
  ASSERT_TRUE(src->HasPushedLimit());
  EXPECT_EQ(src->pushed_limit(), 200);

  planpb::Operator op_pb;
  ASSERT_OK(src->ToProto(&op_pb));
  const auto& ch_pb = op_pb.clickhouse_source_op();
  // UInt64 nanosecond event_time must NOT be divided by 1e9, and timestamp_column is cleared so
  // ClickHouseSourceNode does not append a duplicate seconds-scaled predicate.
  EXPECT_EQ(ch_pb.timestamp_column(), "");
  EXPECT_EQ(ch_pb.batch_size(), 200);
  EXPECT_EQ(ch_pb.query(),
            "SELECT event_time, rule_id, message, sev FROM event_logs "
            "WHERE event_time >= 1798014000123456789 AND (rule_id = 'R0001') "
            "AND (sev >= 5) AND (position(message, 'o\\'reilly\\\\pod') > 0) "
            "ORDER BY event_time LIMIT 200");
}

TEST_F(ClickHousePushdownTest, FormatsDateTime64TimestampWithNanoHelperAnd64kBatch) {
  Relation rel({types::DataType::TIME64NS, types::DataType::STRING}, {"event_time", "trace_id"});
  auto* src = MakeCachedClickHouseSource(
      "redis_events_view", rel, {{"event_time", "DateTime64(9, 'UTC')"}, {"trace_id", "String"}},
      1798014000123456789LL);

  FilterIR* filter = MakeFilter(src, MakeEqualsFunc(MakeColumn("trace_id", 0), MakeString("")));
  MakeMemSink(filter, "out", {});

  ResolveTypesRule type_rule(compiler_state_.get());
  ASSERT_OK(type_rule.Execute(graph.get()));

  ClickHousePushdownRule rule(compiler_state_.get());
  auto res = rule.Execute(graph.get());
  ASSERT_OK(res);
  EXPECT_TRUE(res.ConsumeValueOrDie());

  planpb::Operator op_pb;
  ASSERT_OK(src->ToProto(&op_pb));
  const auto& ch_pb = op_pb.clickhouse_source_op();
  EXPECT_EQ(ch_pb.timestamp_column(), "");
  EXPECT_EQ(ch_pb.batch_size(), 65536);
  EXPECT_EQ(ch_pb.query(),
            "SELECT event_time, trace_id FROM redis_events_view "
            "WHERE event_time >= fromUnixTimestamp64Nano(1798014000123456789) "
            "AND (trace_id = '') ORDER BY event_time");
}

TEST_F(ClickHousePushdownTest, MultiConsumerSourceDoesNotOverFilterSiblingBranch) {
  Relation rel({types::DataType::INT64, types::DataType::STRING}, {"event_time", "phase"});
  auto* src = MakeCachedClickHouseSource("workload_lifecycle", rel,
                                         {{"event_time", "DateTime64(9)"}, {"phase", "String"}},
                                         1798014000000000000LL);

  FilterIR* firing_only =
      MakeFilter(src, MakeEqualsFunc(MakeColumn("phase", 0), MakeString("Firing")));
  MakeMemSink(firing_only, "firing_sink", {});
  MakeMemSink(src, "all_sink", {});

  ResolveTypesRule type_rule(compiler_state_.get());
  ASSERT_OK(type_rule.Execute(graph.get()));

  ClickHousePushdownRule rule(compiler_state_.get());
  auto res = rule.Execute(graph.get());
  ASSERT_OK(res);
  EXPECT_FALSE(res.ConsumeValueOrDie());
  EXPECT_TRUE(src->pushed_where_clauses().empty());
  EXPECT_EQ(graph->FindNodesThatMatch(Filter()).size(), 1U);
}

TEST_F(ClickHousePushdownTest, PartialConjunctPushKeepsResidualFilterInCarnot) {
  Relation rel({types::DataType::TIME64NS, types::DataType::STRING}, {"event_time", "pod"});
  auto* src = MakeCachedClickHouseSource("orders_view", rel,
                                         {{"event_time", "DateTime64(9)"}, {"pod", "String"}},
                                         1798014000000000000LL);

  // pod == 'ns/app' is pushable; event_time >= 10ns (TIME64NS) stays in Carnot.
  auto* pod_eq = MakeEqualsFunc(MakeColumn("pod", 0), MakeString("ns/app"));
  auto* ts_ge = MakeBinOp(FuncIR::Opcode::gteq, ">=", "greaterThanEqual",
                          MakeColumn("event_time", 0), MakeTime(10));
  FilterIR* filter = MakeFilter(src, MakeAndFunc(pod_eq, ts_ge));
  LimitIR* limit = MakeLimit(filter, 50);
  MakeMemSink(limit, "out", {});

  ResolveTypesRule type_rule(compiler_state_.get());
  ASSERT_OK(type_rule.Execute(graph.get()));

  ClickHousePushdownRule rule(compiler_state_.get());
  auto res = rule.Execute(graph.get());
  ASSERT_OK(res);
  EXPECT_TRUE(res.ConsumeValueOrDie());

  // FilterIR remains because ts_ge was not pushed, so Limit(50) must NOT be pushed before Filter.
  EXPECT_EQ(graph->FindNodesThatMatch(Filter()).size(), 1U);
  EXPECT_FALSE(src->HasPushedLimit());
  ASSERT_EQ(src->pushed_where_clauses().size(), 1U);
  EXPECT_EQ(src->pushed_where_clauses()[0], "pod = 'ns/app'");
}

TEST_F(ClickHousePushdownTest, PreservesFullFloatPrecisionAndSkipsNullableColumns) {
  Relation rel({types::DataType::INT64, types::DataType::FLOAT64, types::DataType::STRING},
               {"event_time", "score", "optional_tag"});
  auto* src = MakeCachedClickHouseSource(
      "scored_events", rel,
      {{"event_time", "UInt64"}, {"score", "Float64"}, {"optional_tag", "Nullable(String)"}},
      1798014000000000000LL);

  auto* score_gt = MakeBinOp(FuncIR::Opcode::gt, ">", "greaterThan", MakeColumn("score", 0),
                             MakeFloat(1234567.89012345));
  auto* tag_neq = MakeBinOp(FuncIR::Opcode::neq, "!=", "notEqual", MakeColumn("optional_tag", 0),
                            MakeString("skip"));
  FilterIR* filter = MakeFilter(src, MakeAndFunc(score_gt, tag_neq));
  MakeMemSink(filter, "out", {});

  ResolveTypesRule type_rule(compiler_state_.get());
  ASSERT_OK(type_rule.Execute(graph.get()));

  ClickHousePushdownRule rule(compiler_state_.get());
  auto res = rule.Execute(graph.get());
  ASSERT_OK(res);
  EXPECT_TRUE(res.ConsumeValueOrDie());

  // Nullable(String) predicate stays in Carnot; Float64 literal preserves all significant digits.
  EXPECT_EQ(graph->FindNodesThatMatch(Filter()).size(), 1U);
  ASSERT_EQ(src->pushed_where_clauses().size(), 1U);
  EXPECT_EQ(src->pushed_where_clauses()[0], "score > 1234567.89012345");
}

TEST_F(ClickHousePushdownTest, PushesLimitPlusOneForSinkTruncationLimit) {
  Relation rel({types::DataType::INT64, types::DataType::STRING}, {"event_time", "pod"});
  {
    auto* src = MakeCachedClickHouseSource(
        "events_trunc", rel, {{"event_time", "UInt64"}, {"pod", "String"}}, 1798014000000000000LL);
    LimitIR* limit = MakeLimit(src, 10);
    limit->set_sink_truncation_limit(true);
    MakeMemSink(limit, "out_trunc", {});

    ResolveTypesRule type_rule(compiler_state_.get());
    ASSERT_OK(type_rule.Execute(graph.get()));

    ClickHousePushdownRule rule(compiler_state_.get());
    auto res = rule.Execute(graph.get());
    ASSERT_OK(res);
    EXPECT_TRUE(res.ConsumeValueOrDie());
    EXPECT_TRUE(src->HasPushedLimit());
    EXPECT_EQ(src->pushed_limit(), 11);
  }

  // Fresh graph for explicit limit (is_sink_truncation_limit = false).
  graph = std::make_unique<IR>();
  {
    auto* src = MakeCachedClickHouseSource("events_explicit", rel,
                                           {{"event_time", "UInt64"}, {"pod", "String"}},
                                           1798014000000000000LL);
    LimitIR* limit = MakeLimit(src, 10);
    limit->set_sink_truncation_limit(false);
    MakeMemSink(limit, "out_explicit", {});

    ResolveTypesRule type_rule(compiler_state_.get());
    ASSERT_OK(type_rule.Execute(graph.get()));

    ClickHousePushdownRule rule(compiler_state_.get());
    auto res = rule.Execute(graph.get());
    ASSERT_OK(res);
    EXPECT_TRUE(res.ConsumeValueOrDie());
    EXPECT_TRUE(src->HasPushedLimit());
    EXPECT_EQ(src->pushed_limit(), 10);
  }
}

}  // namespace distributed
}  // namespace planner
}  // namespace carnot
}  // namespace px
