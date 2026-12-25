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

#include "src/carnot/exec/limit_node.h"

#include <memory>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sole.hpp>

#include "src/carnot/exec/test_utils.h"
#include "src/carnot/exec/union_node.h"
#include "src/carnot/planpb/test_proto.h"
#include "src/carnot/udf/base.h"
#include "src/carnot/udf/registry.h"
#include "src/common/base/base.h"
#include "src/shared/types/types.h"
#include "src/table_store/schemapb/schema.pb.h"

namespace px {
namespace carnot {
namespace exec {

using table_store::schema::RowBatch;
using table_store::schema::RowDescriptor;
using ::testing::_;
using types::Int64Value;
using udf::FunctionContext;

class LimitNodeTest : public ::testing::Test {
 public:
  LimitNodeTest() {
    auto op_proto = planpb::testutils::CreateTestLimit1PB();
    plan_node_ = plan::LimitOperator::FromProto(op_proto, 1);

    func_registry_ = std::make_unique<udf::Registry>("test_registry");

    auto table_store = std::make_shared<table_store::TableStore>();

    exec_state_ = std::make_unique<ExecState>(
        func_registry_.get(), table_store, MockResultSinkStubGenerator, MockMetricsStubGenerator,
        MockTraceStubGenerator, MockLogStubGenerator, sole::uuid4(), nullptr);
  }

 protected:
  std::unique_ptr<plan::Operator> plan_node_;
  std::unique_ptr<ExecState> exec_state_;
  std::unique_ptr<udf::Registry> func_registry_;
};

TEST_F(LimitNodeTest, single_batch) {
  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 12, /*eow*/ true, /*eos*/ true)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 6})
                       .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15, 1, 3, 6, 9, 12, 15})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 10, true, true)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2, 3, 4})
                          .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15, 1, 3, 6, 9})
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, single_empty_batch) {
  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 0, /*eow*/ true, /*eos*/ true)
                       .AddColumn<types::Int64Value>({})
                       .AddColumn<types::Int64Value>({})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 0, true, true)
                          .AddColumn<types::Int64Value>({})
                          .AddColumn<types::Int64Value>({})
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, limit_zero) {
  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto op_proto = planpb::testutils::CreateTestLimit1PB();
  op_proto.mutable_limit_op()->set_limit(0);
  plan_node_ = plan::LimitOperator::FromProto(op_proto, 1);
  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 12, /*eow*/ false, /*eos*/ false)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 6})
                       .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15, 1, 3, 6, 9, 12, 15})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 0, true, true)
                          .AddColumn<types::Int64Value>({})
                          .AddColumn<types::Int64Value>({})
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, limit_negative) {
  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto op_proto = planpb::testutils::CreateTestLimit1PB();
  op_proto.mutable_limit_op()->set_limit(-5);
  plan_node_ = plan::LimitOperator::FromProto(op_proto, 1);
  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 12, /*eow*/ false, /*eos*/ false)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 6})
                       .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15, 1, 3, 6, 9, 12, 15})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 0, true, true)
                          .AddColumn<types::Int64Value>({})
                          .AddColumn<types::Int64Value>({})
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, single_batch_exact_boundary) {
  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 10, /*eow*/ false, /*eos*/ false)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2, 3, 4})
                       .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15, 1, 3, 6, 9})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 10, true, true)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2, 3, 4})
                          .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15, 1, 3, 6, 9})
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, limits_records_split) {
  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 6, /*eow*/ false, /*eos*/ false)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6})
                       .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 6, false, false)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6})
                          .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15})
                          .get())
      .ConsumeNext(RowBatchBuilder(input_rd, 6, true, true)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6})
                       .AddColumn<types::Int64Value>({1, 4, 6, 8, 10, 12})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 4, true, true)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4})
                          .AddColumn<types::Int64Value>({1, 4, 6, 8})
                          .get(),
                      0)
      .Close();
}

TEST_F(LimitNodeTest, limits_exact_boundary) {
  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 6, /*eow*/ false, /*eos*/ false)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6})
                       .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 6, false, false)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6})
                          .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15})
                          .get(),
                      0)
      .ConsumeNext(RowBatchBuilder(input_rd, 4, true, true)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4})
                       .AddColumn<types::Int64Value>({1, 4, 6, 8})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 4, true, true)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4})
                          .AddColumn<types::Int64Value>({1, 4, 6, 8})
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, child_fail) {
  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester.ConsumeNextShouldFail(RowBatchBuilder(input_rd, 4, /*eow*/ false, /*eos*/ false)
                                   .AddColumn<types::Int64Value>({1, 2, 3, 4})
                                   .AddColumn<types::Int64Value>({1, 3, 6, 9})
                                   .get(),
                               0, error::InvalidArgument("args"));
}

TEST_F(LimitNodeTest, drop_input_columns) {
  auto op_proto = planpb::testutils::CreateTestDropLimit1PB();
  auto drop_limit = plan::LimitOperator::FromProto(op_proto, 1);

  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64, types::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*drop_limit, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 12, /*eow*/ true, /*eos*/ true)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 6})
                       .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15, 1, 3, 6, 9, 12, 15})
                       .AddColumn<types::Int64Value>({1, 4, 8, 12, 16, 20, 1, 4, 8, 12, 16, 20})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 10, true, true)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2, 3, 4})
                          .AddColumn<types::Int64Value>({1, 4, 8, 12, 16, 20, 1, 4, 8, 12})
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, drop_input_columns_fewer_than_limit) {
  auto op_proto = planpb::testutils::CreateTestDropLimit1PB();
  auto drop_limit = plan::LimitOperator::FromProto(op_proto, 1);

  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64, types::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*drop_limit, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 8, /*eow*/ true, /*eos*/ true)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2})
                       .AddColumn<types::Int64Value>({1, 3, 6, 9, 12, 15, 1, 3})
                       .AddColumn<types::Int64Value>({1, 4, 8, 12, 16, 20, 1, 4})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 8, true, true)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 1, 2})
                          .AddColumn<types::Int64Value>({1, 4, 8, 12, 16, 20, 1, 4})
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, sink_truncation_overflow_single_batch) {
  auto op_proto = planpb::testutils::CreateTestLimit1PB();
  op_proto.mutable_limit_op()->set_is_sink_truncation_limit(true);
  op_proto.mutable_limit_op()->add_abortable_srcs(7);
  plan_node_ = plan::LimitOperator::FromProto(op_proto, 1);

  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  // ExecNodeTester's constructor resets the current source to 1; switch to 7 afterward.
  exec_state_->SetCurrentSource(7);
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 11, /*eow*/ true, /*eos*/ true)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11})
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 10, true, true)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                          .SetTruncated(true)
                          .get())
      .Close();
  EXPECT_FALSE(exec_state_->keep_running());
}

TEST_F(LimitNodeTest, sink_truncation_exact_boundary_with_eos) {
  auto op_proto = planpb::testutils::CreateTestLimit1PB();
  op_proto.mutable_limit_op()->set_is_sink_truncation_limit(true);
  plan_node_ = plan::LimitOperator::FromProto(op_proto, 1);

  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 10, /*eow*/ true, /*eos*/ true)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 10, true, true)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                          .SetTruncated(false)
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, sink_truncation_exact_boundary_then_empty_eos) {
  auto op_proto = planpb::testutils::CreateTestLimit1PB();
  op_proto.mutable_limit_op()->set_is_sink_truncation_limit(true);
  op_proto.mutable_limit_op()->add_abortable_srcs(7);
  plan_node_ = plan::LimitOperator::FromProto(op_proto, 1);

  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  // ExecNodeTester's constructor resets the current source to 1; switch to 7 afterward.
  exec_state_->SetCurrentSource(7);
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 10, /*eow*/ false, /*eos*/ false)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 10, false, false)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                          .SetTruncated(false)
                          .get())
      .ConsumeNext(RowBatchBuilder(input_rd, 0, /*eow*/ true, /*eos*/ true)
                       .AddColumn<types::Int64Value>({})
                       .AddColumn<types::Int64Value>({})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 0, true, true)
                          .AddColumn<types::Int64Value>({})
                          .AddColumn<types::Int64Value>({})
                          .SetTruncated(false)
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, sink_truncation_exact_boundary_then_extra_row) {
  auto op_proto = planpb::testutils::CreateTestLimit1PB();
  op_proto.mutable_limit_op()->set_is_sink_truncation_limit(true);
  op_proto.mutable_limit_op()->add_abortable_srcs(7);
  plan_node_ = plan::LimitOperator::FromProto(op_proto, 1);

  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  // ExecNodeTester's constructor resets the current source to 1; switch to 7 afterward.
  exec_state_->SetCurrentSource(7);
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 10, /*eow*/ false, /*eos*/ false)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                       .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 10, false, false)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10})
                          .SetTruncated(false)
                          .get())
      .ConsumeNext(RowBatchBuilder(input_rd, 1, /*eow*/ false, /*eos*/ false)
                       .AddColumn<types::Int64Value>({11})
                       .AddColumn<types::Int64Value>({11})
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 0, true, true)
                          .AddColumn<types::Int64Value>({})
                          .AddColumn<types::Int64Value>({})
                          .SetTruncated(true)
                          .get())
      .Close();
  EXPECT_FALSE(exec_state_->keep_running());
}

TEST_F(LimitNodeTest, explicit_limit_preserves_upstream_truncated) {
  auto op_proto = planpb::testutils::CreateTestLimit1PB();
  op_proto.mutable_limit_op()->set_is_sink_truncation_limit(false);
  plan_node_ = plan::LimitOperator::FromProto(op_proto, 1);

  RowDescriptor input_rd({types::DataType::INT64, types::DataType::INT64});
  RowDescriptor output_rd({types::DataType::INT64, types::DataType::INT64});

  auto tester = exec::ExecNodeTester<LimitNode, plan::LimitOperator>(*plan_node_, output_rd,
                                                                     {input_rd}, exec_state_.get());
  tester
      .ConsumeNext(RowBatchBuilder(input_rd, 4, /*eow*/ true, /*eos*/ true)
                       .AddColumn<types::Int64Value>({1, 2, 3, 4})
                       .AddColumn<types::Int64Value>({1, 2, 3, 4})
                       .SetTruncated(true)
                       .get(),
                   0)
      .ExpectRowBatch(RowBatchBuilder(output_rd, 4, true, true)
                          .AddColumn<types::Int64Value>({1, 2, 3, 4})
                          .AddColumn<types::Int64Value>({1, 2, 3, 4})
                          .SetTruncated(true)
                          .get())
      .Close();
}

TEST_F(LimitNodeTest, distributed_pem_union_kelvin_limit_preserves_truncated) {
  RowDescriptor rd({types::DataType::INT64, types::DataType::INT64});

  // Step 1: PEM A has 12 rows cut to 10 by its sink-truncation LimitNode(10).
  auto limit_proto = planpb::testutils::CreateTestLimit1PB();
  limit_proto.mutable_limit_op()->set_is_sink_truncation_limit(true);
  auto pem_limit_plan = plan::LimitOperator::FromProto(limit_proto, 1);

  std::vector<RowBatch> pem_a_batches;
  LimitNode pem_a_limit;
  ASSERT_OK(pem_a_limit.Init(*pem_limit_plan, rd, {rd}));
  auto capture_pem_a = std::make_unique<MockExecNode>();
  EXPECT_CALL(*capture_pem_a, InitImpl(_)).WillOnce(::testing::Return(Status::OK()));
  EXPECT_CALL(*capture_pem_a, PrepareImpl(_)).WillOnce(::testing::Return(Status::OK()));
  EXPECT_CALL(*capture_pem_a, OpenImpl(_)).WillOnce(::testing::Return(Status::OK()));
  EXPECT_CALL(*capture_pem_a, CloseImpl(_)).WillOnce(::testing::Return(Status::OK()));
  EXPECT_CALL(*capture_pem_a, ConsumeNextImpl(_, _, _))
      .WillRepeatedly([&pem_a_batches](ExecState*, const RowBatch& rb, size_t) {
        pem_a_batches.push_back(rb);
        return Status::OK();
      });
  ASSERT_OK(capture_pem_a->Init(*pem_limit_plan, rd, {rd}));
  ASSERT_OK(capture_pem_a->Prepare(exec_state_.get()));
  ASSERT_OK(capture_pem_a->Open(exec_state_.get()));
  pem_a_limit.AddChild(capture_pem_a.get(), 0);
  ASSERT_OK(pem_a_limit.Prepare(exec_state_.get()));
  ASSERT_OK(pem_a_limit.Open(exec_state_.get()));
  ASSERT_OK(pem_a_limit.ConsumeNext(
      exec_state_.get(),
      RowBatchBuilder(rd, 12, /*eow*/ true, /*eos*/ true)
          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12})
          .AddColumn<types::Int64Value>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12})
          .get(),
      0));
  ASSERT_OK(pem_a_limit.Close(exec_state_.get()));
  ASSERT_OK(capture_pem_a->Close(exec_state_.get()));
  ASSERT_EQ(pem_a_batches.size(), 1U);
  EXPECT_EQ(pem_a_batches[0].num_rows(), 10);
  EXPECT_TRUE(pem_a_batches[0].eos());
  EXPECT_TRUE(pem_a_batches[0].truncated());

  // Step 2: PEM B produces 0 rows with eos=true, truncated=false.
  auto pem_b_rb = RowBatchBuilder(rd, 0, /*eow*/ true, /*eos*/ true)
                      .AddColumn<types::Int64Value>({})
                      .AddColumn<types::Int64Value>({})
                      .SetTruncated(false)
                      .get();

  // Step 3: Serialize both batches via RowBatch::ToProto/FromProto (GRPC transport boundary).
  table_store::schemapb::RowBatchData pem_a_proto;
  ASSERT_OK(pem_a_batches[0].ToProto(&pem_a_proto));
  ASSERT_OK_AND_ASSIGN(auto pem_a_rx, RowBatch::FromProto(pem_a_proto));
  EXPECT_TRUE(pem_a_rx->truncated());

  table_store::schemapb::RowBatchData pem_b_proto;
  ASSERT_OK(pem_b_rb.ToProto(&pem_b_proto));
  ASSERT_OK_AND_ASSIGN(auto pem_b_rx, RowBatch::FromProto(pem_b_proto));
  EXPECT_FALSE(pem_b_rx->truncated());

  // Step 4: Kelvin UnionNode(unordered) -> LimitNode(10, is_sink_truncation_limit=true).
  planpb::Operator union_proto;
  union_proto.set_op_type(planpb::OperatorType::UNION_OPERATOR);
  auto* union_op = union_proto.mutable_union_op();
  union_op->add_column_names("c0");
  union_op->add_column_names("c1");
  for (int p = 0; p < 2; ++p) {
    auto* mapping = union_op->add_column_mappings();
    mapping->add_column_indexes(0);
    mapping->add_column_indexes(1);
  }
  auto union_plan = plan::UnionOperator::FromProto(union_proto, 2);
  auto kelvin_limit_plan = plan::LimitOperator::FromProto(limit_proto, 3);

  UnionNode kelvin_union;
  LimitNode kelvin_limit;
  std::vector<RowBatch> final_batches;
  auto capture_final = std::make_unique<MockExecNode>();
  EXPECT_CALL(*capture_final, InitImpl(_)).WillOnce(::testing::Return(Status::OK()));
  EXPECT_CALL(*capture_final, PrepareImpl(_)).WillOnce(::testing::Return(Status::OK()));
  EXPECT_CALL(*capture_final, OpenImpl(_)).WillOnce(::testing::Return(Status::OK()));
  EXPECT_CALL(*capture_final, CloseImpl(_)).WillOnce(::testing::Return(Status::OK()));
  EXPECT_CALL(*capture_final, ConsumeNextImpl(_, _, _))
      .WillRepeatedly([&final_batches](ExecState*, const RowBatch& rb, size_t) {
        final_batches.push_back(rb);
        return Status::OK();
      });

  ASSERT_OK(kelvin_union.Init(*union_plan, rd, {rd, rd}));
  ASSERT_OK(kelvin_limit.Init(*kelvin_limit_plan, rd, {rd}));
  ASSERT_OK(capture_final->Init(*kelvin_limit_plan, rd, {rd}));
  kelvin_union.AddChild(&kelvin_limit, 0);
  kelvin_limit.AddChild(capture_final.get(), 0);
  ASSERT_OK(kelvin_union.Prepare(exec_state_.get()));
  ASSERT_OK(kelvin_limit.Prepare(exec_state_.get()));
  ASSERT_OK(capture_final->Prepare(exec_state_.get()));
  ASSERT_OK(kelvin_union.Open(exec_state_.get()));
  ASSERT_OK(kelvin_limit.Open(exec_state_.get()));
  ASSERT_OK(capture_final->Open(exec_state_.get()));

  // PEM A (10 rows, eos=true, truncated=true) arrives before PEM B (0 rows, eos=true,
  // truncated=false).
  ASSERT_OK(kelvin_union.ConsumeNext(exec_state_.get(), *pem_a_rx, 0));
  ASSERT_OK(kelvin_union.ConsumeNext(exec_state_.get(), *pem_b_rx, 1));
  ASSERT_OK(kelvin_union.Close(exec_state_.get()));
  ASSERT_OK(kelvin_limit.Close(exec_state_.get()));
  ASSERT_OK(capture_final->Close(exec_state_.get()));

  int64_t total_rows = 0;
  for (const auto& rb : final_batches) {
    total_rows += rb.num_rows();
  }
  ASSERT_FALSE(final_batches.empty());
  EXPECT_EQ(total_rows, 10);
  EXPECT_TRUE(final_batches.back().eos());
  EXPECT_TRUE(final_batches.back().truncated());
}

}  // namespace exec
}  // namespace carnot
}  // namespace px
