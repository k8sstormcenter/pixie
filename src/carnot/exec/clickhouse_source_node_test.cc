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

#include <clickhouse/client.h>

#include <arrow/memory_pool.h>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/strings/substitute.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sole.hpp>

#include "src/carnot/exec/test_utils.h"
#include "src/carnot/planpb/plan.pb.h"
#include "src/carnot/planpb/test_proto.h"
#include "src/carnot/udf/registry.h"
#include "src/common/testing/test_utils/container_runner.h"
#include "src/common/testing/testing.h"
#include "src/shared/metadata/metadata_state.h"
#include "src/shared/types/arrow_adapter.h"
#include "src/shared/types/column_wrapper.h"
#include "src/shared/types/types.h"
#include "src/shared/types/typespb/types.pb.h"

DECLARE_string(clickhouse_dsn);
DECLARE_string(clickhouse_everyday_dsn);
DECLARE_bool(allow_unrestricted_clickhouse_dsn);

namespace px {
namespace carnot {
namespace exec {

using table_store::Table;
using table_store::schema::RowBatch;
using table_store::schema::RowDescriptor;
using ::testing::_;

class ClickHouseSourceNodeTest : public ::testing::Test {
 protected:
  static constexpr char kClickHouseImage[] =
      "src/stirling/source_connectors/socket_tracer/testing/container_images/clickhouse/"
      "clickhouse.tar";
  static constexpr char kClickHouseReadyMessage[] = "Ready for connections";
  static constexpr int kClickHousePort = 9000;

  void SetUp() override {
    flag_saver_ = std::make_unique<gflags::FlagSaver>();
    FLAGS_clickhouse_dsn = "";
    FLAGS_clickhouse_everyday_dsn = "";
    FLAGS_allow_unrestricted_clickhouse_dsn = true;

    // Set up function registry and exec state
    func_registry_ = std::make_unique<udf::Registry>("test_registry");
    auto table_store = std::make_shared<table_store::TableStore>();
    exec_state_ = std::make_unique<ExecState>(
        func_registry_.get(), table_store, MockResultSinkStubGenerator, MockMetricsStubGenerator,
        MockTraceStubGenerator, MockLogStubGenerator, sole::uuid4(), nullptr);

    // Start ClickHouse container
    clickhouse_server_ =
        std::make_unique<ContainerRunner>(px::testing::BazelRunfilePath(kClickHouseImage),
                                          "clickhouse_test", kClickHouseReadyMessage);

    std::vector<std::string> options = {
        absl::Substitute("--publish=$0:$0", kClickHousePort),
        "--env=CLICKHOUSE_PASSWORD=test_password",
        "--network=host",
    };

    ASSERT_OK(clickhouse_server_->Run(std::chrono::seconds{60}, options, {}, true,
                                      std::chrono::seconds{300}));

    // Give ClickHouse time to initialize
    std::this_thread::sleep_for(std::chrono::seconds(5));

    // Create ClickHouse client for test data setup
    SetupClickHouseClient();
    CreateTestTable();
  }

  void TearDown() override {
    if (client_) {
      client_.reset();
    }
    flag_saver_.reset();
  }

  void SetupClickHouseClient() {
    clickhouse::ClientOptions client_options;
    client_options.SetHost("localhost");
    client_options.SetPort(kClickHousePort);
    client_options.SetUser("default");
    client_options.SetPassword("test_password");
    client_options.SetDefaultDatabase("default");

    const int kMaxRetries = 5;
    for (int i = 0; i < kMaxRetries; ++i) {
      LOG(INFO) << "Attempting to connect to ClickHouse (attempt " << (i + 1) << "/" << kMaxRetries
                << ")...";
      try {
        client_ = std::make_unique<clickhouse::Client>(client_options);
        client_->Execute("SELECT 1");
        break;
      } catch (const std::exception& e) {
        LOG(WARNING) << "Failed to connect: " << e.what();
        if (i < kMaxRetries - 1) {
          std::this_thread::sleep_for(std::chrono::seconds(2));
        } else {
          throw;
        }
      }
    }
  }

  void CreateTestTable() {
    try {
      client_->Execute("DROP TABLE IF EXISTS test_table");

      client_->Execute(R"(
        CREATE TABLE test_table (
          id UInt64,
          name String,
          value Float64,
          timestamp DateTime,
          partition_key String
        ) ENGINE = MergeTree()
        PARTITION BY (timestamp, partition_key)
        ORDER BY timestamp
      )");

      auto id_col = std::make_shared<clickhouse::ColumnUInt64>();
      auto name_col = std::make_shared<clickhouse::ColumnString>();
      auto value_col = std::make_shared<clickhouse::ColumnFloat64>();
      auto timestamp_col = std::make_shared<clickhouse::ColumnDateTime>();
      auto partition_key_col = std::make_shared<clickhouse::ColumnString>();

      // Add test data with increasing timestamps
      std::time_t base_time = std::time(nullptr) - 3600;  // Start 1 hour ago
      id_col->Append(1);
      name_col->Append("test1");
      value_col->Append(10.5);
      timestamp_col->Append(base_time);
      partition_key_col->Append("partition_a");

      id_col->Append(2);
      name_col->Append("test2");
      value_col->Append(20.5);
      timestamp_col->Append(base_time + 1800);  // 30 minutes later
      partition_key_col->Append("partition_a");

      id_col->Append(3);
      name_col->Append("test3");
      value_col->Append(30.5);
      timestamp_col->Append(base_time + 3600);  // 1 hour later
      partition_key_col->Append("partition_b");

      clickhouse::Block block;
      block.AppendColumn("id", id_col);
      block.AppendColumn("name", name_col);
      block.AppendColumn("value", value_col);
      block.AppendColumn("timestamp", timestamp_col);
      block.AppendColumn("partition_key", partition_key_col);

      client_->Insert("test_table", block);

      LOG(INFO) << "Test table created and populated successfully";
    } catch (const std::exception& e) {
      LOG(ERROR) << "Failed to create test table: " << e.what();
      throw;
    }
  }

  std::unique_ptr<gflags::FlagSaver> flag_saver_;
  std::unique_ptr<ContainerRunner> clickhouse_server_;
  std::unique_ptr<clickhouse::Client> client_;
  std::unique_ptr<ExecState> exec_state_;
  std::unique_ptr<udf::Registry> func_registry_;
};

TEST_F(ClickHouseSourceNodeTest, BasicQuery) {
  // Create ClickHouse source operator proto
  auto op_proto = planpb::testutils::CreateClickHouseSourceOperatorPB();
  std::unique_ptr<plan::Operator> plan_node =
      plan::ClickHouseSourceOperator::FromProto(op_proto, 1);

  // Define expected output schema
  RowDescriptor output_rd(
      {types::DataType::INT64, types::DataType::STRING, types::DataType::FLOAT64});

  // Create node tester
  auto tester = exec::ExecNodeTester<ClickHouseSourceNode, plan::ClickHouseSourceOperator>(
      *plan_node, output_rd, std::vector<RowDescriptor>({}), exec_state_.get());

  // Verify state machine behavior
  EXPECT_TRUE(tester.node()->HasBatchesRemaining());

  // First batch should return 2 rows (batch_size = 2)
  tester.GenerateNextResult().ExpectRowBatch(
      RowBatchBuilder(output_rd, 2, /*eow*/ false, /*eos*/ false)
          .AddColumn<types::Int64Value>({1, 2})
          .AddColumn<types::StringValue>({"test1", "test2"})
          .AddColumn<types::Float64Value>({10.5, 20.5})
          .get());

  // Second batch should return remaining 1 row with eos
  EXPECT_TRUE(tester.node()->HasBatchesRemaining());
  tester.GenerateNextResult().ExpectRowBatch(
      RowBatchBuilder(output_rd, 1, /*eow*/ true, /*eos*/ true)
          .AddColumn<types::Int64Value>({3})
          .AddColumn<types::StringValue>({"test3"})
          .AddColumn<types::Float64Value>({30.5})
          .get());

  EXPECT_FALSE(tester.node()->HasBatchesRemaining());
  tester.Close();

  // Verify metrics
  EXPECT_EQ(3, tester.node()->RowsProcessed());
  EXPECT_GT(tester.node()->BytesProcessed(), 0);
}

TEST_F(ClickHouseSourceNodeTest, EmptyResultSet) {
  // Create a table with no data
  client_->Execute("DROP TABLE IF EXISTS empty_table");
  client_->Execute(R"(
    CREATE TABLE empty_table (
      id UInt64,
      name String,
      value Float64,
      timestamp DateTime,
      partition_key String
    ) ENGINE = MergeTree()
    PARTITION BY (timestamp, partition_key)
    ORDER BY timestamp
  )");

  // Create operator that queries empty table
  planpb::Operator op;
  op.set_op_type(planpb::OperatorType::CLICKHOUSE_SOURCE_OPERATOR);
  auto* ch_op = op.mutable_clickhouse_source_op();
  ch_op->set_host("localhost");
  ch_op->set_port(kClickHousePort);
  ch_op->set_username("default");
  ch_op->set_password("test_password");
  ch_op->set_database("default");
  ch_op->set_insecure(true);
  ch_op->set_query("SELECT id, name, value FROM empty_table");
  ch_op->set_batch_size(1024);
  ch_op->set_streaming(false);
  ch_op->add_column_names("id");
  ch_op->add_column_names("name");
  ch_op->add_column_names("value");
  ch_op->add_column_types(types::DataType::INT64);
  ch_op->add_column_types(types::DataType::STRING);
  ch_op->add_column_types(types::DataType::FLOAT64);
  ch_op->set_timestamp_column("timestamp");
  ch_op->set_start_time(1000000000000000000LL);  // Year 2001 in nanoseconds
  ch_op->set_end_time(9223372036854775807LL);    // Max int64

  std::unique_ptr<plan::Operator> plan_node = plan::ClickHouseSourceOperator::FromProto(op, 1);
  RowDescriptor output_rd(
      {types::DataType::INT64, types::DataType::STRING, types::DataType::FLOAT64});

  auto tester = exec::ExecNodeTester<ClickHouseSourceNode, plan::ClickHouseSourceOperator>(
      *plan_node, output_rd, std::vector<RowDescriptor>({}), exec_state_.get());

  EXPECT_TRUE(tester.node()->HasBatchesRemaining());

  // Should return empty batch with eos=true
  tester.GenerateNextResult().ExpectRowBatch(
      RowBatchBuilder(output_rd, 0, /*eow*/ true, /*eos*/ true)
          .AddColumn<types::Int64Value>({})
          .AddColumn<types::StringValue>({})
          .AddColumn<types::Float64Value>({})
          .get());

  EXPECT_FALSE(tester.node()->HasBatchesRemaining());
  tester.Close();

  EXPECT_EQ(0, tester.node()->RowsProcessed());
  EXPECT_EQ(0, tester.node()->BytesProcessed());
}

TEST_F(ClickHouseSourceNodeTest, FilteredQuery) {
  // Create operator with WHERE clause
  planpb::Operator op;
  op.set_op_type(planpb::OperatorType::CLICKHOUSE_SOURCE_OPERATOR);
  auto* ch_op = op.mutable_clickhouse_source_op();
  ch_op->set_host("localhost");
  ch_op->set_port(kClickHousePort);
  ch_op->set_username("default");
  ch_op->set_password("test_password");
  ch_op->set_database("default");
  ch_op->set_insecure(true);
  ch_op->set_query("SELECT id, name, value FROM test_table WHERE value > 15.0 ORDER BY id");
  ch_op->set_batch_size(1024);
  ch_op->set_streaming(false);
  ch_op->add_column_names("id");
  ch_op->add_column_names("name");
  ch_op->add_column_names("value");
  ch_op->add_column_types(types::DataType::INT64);
  ch_op->add_column_types(types::DataType::STRING);
  ch_op->add_column_types(types::DataType::FLOAT64);
  ch_op->set_timestamp_column("timestamp");
  ch_op->set_start_time(1000000000000000000LL);  // Year 2001 in nanoseconds
  ch_op->set_end_time(9223372036854775807LL);    // Max int64

  std::unique_ptr<plan::Operator> plan_node = plan::ClickHouseSourceOperator::FromProto(op, 1);
  RowDescriptor output_rd(
      {types::DataType::INT64, types::DataType::STRING, types::DataType::FLOAT64});

  auto tester = exec::ExecNodeTester<ClickHouseSourceNode, plan::ClickHouseSourceOperator>(
      *plan_node, output_rd, std::vector<RowDescriptor>({}), exec_state_.get());

  EXPECT_TRUE(tester.node()->HasBatchesRemaining());

  // Should return all filtered results in one batch (2 rows < batch_size)
  tester.GenerateNextResult().ExpectRowBatch(
      RowBatchBuilder(output_rd, 2, /*eow*/ true, /*eos*/ true)
          .AddColumn<types::Int64Value>({2, 3})
          .AddColumn<types::StringValue>({"test2", "test3"})
          .AddColumn<types::Float64Value>({20.5, 30.5})
          .get());

  EXPECT_FALSE(tester.node()->HasBatchesRemaining());
  tester.Close();

  EXPECT_EQ(2, tester.node()->RowsProcessed());
  EXPECT_GT(tester.node()->BytesProcessed(), 0);
}

namespace {

class TestableClickHouseSourceNode : public ClickHouseSourceNode {
 public:
  using ClickHouseSourceNode::database;
  using ClickHouseSourceNode::host;
  using ClickHouseSourceNode::insecure;
  using ClickHouseSourceNode::password;
  using ClickHouseSourceNode::port;
  using ClickHouseSourceNode::username;
};

std::unique_ptr<plan::Operator> MakeClickHousePlanNode(const std::string& host, int port,
                                                       const std::string& username,
                                                       const std::string& password,
                                                       const std::string& database,
                                                       bool insecure = false) {
  planpb::Operator op;
  op.set_op_type(planpb::OperatorType::CLICKHOUSE_SOURCE_OPERATOR);
  auto* ch_op = op.mutable_clickhouse_source_op();
  ch_op->set_host(host);
  ch_op->set_port(port);
  ch_op->set_username(username);
  ch_op->set_password(password);
  ch_op->set_database(database);
  ch_op->set_insecure(insecure);
  ch_op->set_query("SELECT id FROM test_table");
  ch_op->set_batch_size(1024);
  ch_op->add_column_names("id");
  ch_op->add_column_types(types::DataType::INT64);
  return plan::ClickHouseSourceOperator::FromProto(op, 1);
}

}  // namespace

TEST(ClickHouseSourceNodeLockdownTest, FailClosedWhenUnconfigured) {
  gflags::FlagSaver saver;
  FLAGS_clickhouse_dsn = "";
  FLAGS_clickhouse_everyday_dsn = "";
  FLAGS_allow_unrestricted_clickhouse_dsn = false;

  auto plan_node = MakeClickHousePlanNode("localhost", 9000, "default", "secret", "default");
  RowDescriptor output_rd({types::DataType::INT64});
  TestableClickHouseSourceNode node;
  Status status = node.Init(*plan_node, output_rd, {});
  ASSERT_NOT_OK(status);
  EXPECT_EQ(status.code(), statuspb::Code::PERMISSION_DENIED);
}

TEST(ClickHouseSourceNodeLockdownTest, RejectsSSRFEndpointOverride) {
  gflags::FlagSaver saver;
  FLAGS_clickhouse_dsn = "admin:server_pass@clickhouse.internal:9000/pixie";
  FLAGS_clickhouse_everyday_dsn = "";
  FLAGS_allow_unrestricted_clickhouse_dsn = false;

  RowDescriptor output_rd({types::DataType::INT64});

  for (const auto& evil_host : std::vector<std::string>{"169.254.169.254", "evil.internal"}) {
    auto plan_node = MakeClickHousePlanNode(evil_host, 9000, "admin", "forged_pass", "pixie");
    TestableClickHouseSourceNode node;
    Status status = node.Init(*plan_node, output_rd, {});
    ASSERT_NOT_OK(status) << "Expected SSRF rejection for host: " << evil_host;
    EXPECT_EQ(status.code(), statuspb::Code::PERMISSION_DENIED);
  }
}

TEST(ClickHouseSourceNodeLockdownTest, DualCredentialsAllowsEverydayDSN) {
  gflags::FlagSaver saver;
  FLAGS_clickhouse_dsn = "admin:adm@in_secret@clickhouse.internal:9000/pixie";
  FLAGS_clickhouse_everyday_dsn = "everyday:every@day_secret@clickhouse.internal:9000/pixie";
  FLAGS_allow_unrestricted_clickhouse_dsn = false;

  RowDescriptor output_rd({types::DataType::INT64});

  // Matching everyday endpoint selects server-configured everyday credentials.
  auto everyday_plan =
      MakeClickHousePlanNode("clickhouse.internal", 9000, "everyday", "forged_pass", "pixie");
  TestableClickHouseSourceNode everyday_node;
  ASSERT_OK(everyday_node.Init(*everyday_plan, output_rd, {}));
  EXPECT_EQ(everyday_node.host(), "clickhouse.internal");
  EXPECT_EQ(everyday_node.port(), 9000);
  EXPECT_EQ(everyday_node.username(), "everyday");
  EXPECT_EQ(everyday_node.password(), "every@day_secret");
  EXPECT_EQ(everyday_node.database(), "pixie");

  // Unauthenticated plan claiming primary user or default user downgrades to everyday role
  // (never escalates to admin_secret).
  for (const auto& unauth_user : std::vector<std::string>{"default", "admin"}) {
    auto unauth_plan =
        MakeClickHousePlanNode("clickhouse.internal", 9000, unauth_user, "forged_pass", "pixie");
    TestableClickHouseSourceNode unauth_node;
    ASSERT_OK(unauth_node.Init(*unauth_plan, output_rd, {}));
    EXPECT_EQ(unauth_node.username(), "everyday");
    EXPECT_EQ(unauth_node.password(), "every@day_secret");
  }

  // Server-authorized plan carrying primary credentials receives primary role.
  auto primary_plan =
      MakeClickHousePlanNode("clickhouse.internal", 9000, "admin", "adm@in_secret", "pixie");
  TestableClickHouseSourceNode primary_node;
  ASSERT_OK(primary_node.Init(*primary_plan, output_rd, {}));
  EXPECT_EQ(primary_node.host(), "clickhouse.internal");
  EXPECT_EQ(primary_node.port(), 9000);
  EXPECT_EQ(primary_node.username(), "admin");
  EXPECT_EQ(primary_node.password(), "adm@in_secret");
  EXPECT_EQ(primary_node.database(), "pixie");
}

TEST(ClickHouseSourceNodeLockdownTest, PreservesExplicitPlanDatabaseWithServerDSN) {
  gflags::FlagSaver saver;
  FLAGS_clickhouse_dsn = "admin:server_pass@clickhouse.internal:9000/default";
  FLAGS_clickhouse_everyday_dsn = "";
  FLAGS_allow_unrestricted_clickhouse_dsn = false;

  RowDescriptor output_rd({types::DataType::INT64});

  auto plan_node = MakeClickHousePlanNode("clickhouse.internal", 9000, "forged_user", "forged_pass",
                                          "forensic_db");
  TestableClickHouseSourceNode node;
  ASSERT_OK(node.Init(*plan_node, output_rd, {}));
  EXPECT_EQ(node.host(), "clickhouse.internal");
  EXPECT_EQ(node.port(), 9000);
  EXPECT_EQ(node.username(), "admin");
  EXPECT_EQ(node.password(), "server_pass");
  EXPECT_EQ(node.database(), "forensic_db");
}

TEST(ClickHouseSourceNodeLockdownTest,
     PlannerDSNSetButExecNodeMissingEnvGivesExplicitPermissionDenied) {
  gflags::FlagSaver saver;
  FLAGS_clickhouse_dsn = "";
  FLAGS_clickhouse_everyday_dsn = "";
  FLAGS_allow_unrestricted_clickhouse_dsn = false;

  auto plan_node =
      MakeClickHousePlanNode("clickhouse.internal", 9000, "admin", "server_pass", "forensic_db");
  RowDescriptor output_rd({types::DataType::INT64});
  TestableClickHouseSourceNode node;
  Status status = node.Init(*plan_node, output_rd, {});
  ASSERT_NOT_OK(status);
  EXPECT_EQ(status.code(), statuspb::Code::PERMISSION_DENIED);
  EXPECT_THAT(status.msg(), ::testing::HasSubstr("PL_CLICKHOUSE_DSN"));
}

TEST(ClickHouseSourceNodeLockdownTest, ServerDSNControlsTLSMode) {
  gflags::FlagSaver saver;
  FLAGS_clickhouse_everyday_dsn = "";
  FLAGS_allow_unrestricted_clickhouse_dsn = false;
  RowDescriptor output_rd({types::DataType::INT64});

  // Server DSN without insecure=true enforces TLS even if plan asks for insecure=true.
  FLAGS_clickhouse_dsn = "clickhouses://admin:server_pass@clickhouse.internal:9440/default";
  auto tls_plan = MakeClickHousePlanNode("clickhouse.internal", 9440, "admin", "server_pass",
                                         "forensic_db", /*insecure*/ true);
  TestableClickHouseSourceNode tls_node;
  ASSERT_OK(tls_node.Init(*tls_plan, output_rd, {}));
  EXPECT_FALSE(tls_node.insecure());

  // Server DSN explicitly opting into plaintext sets insecure=true.
  FLAGS_clickhouse_dsn =
      "clickhouse://admin:server_pass@clickhouse.internal:9000/default?insecure=true";
  auto plain_plan = MakeClickHousePlanNode("clickhouse.internal", 9000, "admin", "server_pass",
                                           "forensic_db", /*insecure*/ false);
  TestableClickHouseSourceNode plain_node;
  ASSERT_OK(plain_node.Init(*plain_plan, output_rd, {}));
  EXPECT_TRUE(plain_node.insecure());
}

namespace {

// The operator of the two tests below: the rows of one partition of test_table.
planpb::Operator PartitionedSourceOperatorPB(int port) {
  planpb::Operator op;
  op.set_op_type(planpb::OperatorType::CLICKHOUSE_SOURCE_OPERATOR);
  auto* ch_op = op.mutable_clickhouse_source_op();
  ch_op->set_host("localhost");
  ch_op->set_port(port);
  ch_op->set_username("default");
  ch_op->set_password("test_password");
  ch_op->set_database("default");
  ch_op->set_insecure(true);
  ch_op->set_query("SELECT id, name, value FROM test_table");
  ch_op->set_batch_size(1024);
  ch_op->set_streaming(false);
  ch_op->add_column_names("id");
  ch_op->add_column_names("name");
  ch_op->add_column_names("value");
  ch_op->add_column_types(types::DataType::INT64);
  ch_op->add_column_types(types::DataType::STRING);
  ch_op->add_column_types(types::DataType::FLOAT64);
  ch_op->set_timestamp_column("timestamp");
  ch_op->set_partition_column("partition_key");
  ch_op->set_start_time(1000000000000000000LL);  // Year 2001 in nanoseconds
  ch_op->set_end_time(9223372036854775807LL);    // Max int64
  return op;
}

}  // namespace

TEST_F(ClickHouseSourceNodeTest, PartitionIsTheNodeName) {
  ASSERT_EQ(0, setenv("PL_NODE_NAME", "partition_a", 1));

  std::unique_ptr<plan::Operator> plan_node =
      plan::ClickHouseSourceOperator::FromProto(PartitionedSourceOperatorPB(kClickHousePort), 1);
  RowDescriptor output_rd(
      {types::DataType::INT64, types::DataType::STRING, types::DataType::FLOAT64});

  auto tester = exec::ExecNodeTester<ClickHouseSourceNode, plan::ClickHouseSourceOperator>(
      *plan_node, output_rd, std::vector<RowDescriptor>({}), exec_state_.get());

  EXPECT_TRUE(tester.node()->HasBatchesRemaining());

  // The rows of partition_a, and not the row of partition_b.
  tester.GenerateNextResult().ExpectRowBatch(
      RowBatchBuilder(output_rd, 2, /*eow*/ true, /*eos*/ true)
          .AddColumn<types::Int64Value>({1, 2})
          .AddColumn<types::StringValue>({"test1", "test2"})
          .AddColumn<types::Float64Value>({10.5, 20.5})
          .get());

  EXPECT_FALSE(tester.node()->HasBatchesRemaining());
  tester.Close();

  EXPECT_EQ(2, tester.node()->RowsProcessed());
  ASSERT_EQ(0, unsetenv("PL_NODE_NAME"));
}

TEST_F(ClickHouseSourceNodeTest, PartitionIsTheHostnameWithoutNodeName) {
  ASSERT_EQ(0, unsetenv("PL_NODE_NAME"));

  char hostname[256] = {};
  ASSERT_EQ(0, gethostname(hostname, sizeof(hostname) - 1));

  auto id_col = std::make_shared<clickhouse::ColumnUInt64>();
  auto name_col = std::make_shared<clickhouse::ColumnString>();
  auto value_col = std::make_shared<clickhouse::ColumnFloat64>();
  auto timestamp_col = std::make_shared<clickhouse::ColumnDateTime>();
  auto partition_key_col = std::make_shared<clickhouse::ColumnString>();
  id_col->Append(4);
  name_col->Append("test4");
  value_col->Append(40.5);
  timestamp_col->Append(std::time(nullptr));
  partition_key_col->Append(hostname);

  clickhouse::Block block;
  block.AppendColumn("id", id_col);
  block.AppendColumn("name", name_col);
  block.AppendColumn("value", value_col);
  block.AppendColumn("timestamp", timestamp_col);
  block.AppendColumn("partition_key", partition_key_col);
  client_->Insert("test_table", block);

  std::unique_ptr<plan::Operator> plan_node =
      plan::ClickHouseSourceOperator::FromProto(PartitionedSourceOperatorPB(kClickHousePort), 1);
  RowDescriptor output_rd(
      {types::DataType::INT64, types::DataType::STRING, types::DataType::FLOAT64});

  auto tester = exec::ExecNodeTester<ClickHouseSourceNode, plan::ClickHouseSourceOperator>(
      *plan_node, output_rd, std::vector<RowDescriptor>({}), exec_state_.get());

  EXPECT_TRUE(tester.node()->HasBatchesRemaining());

  // The row written under this machine's hostname, and none of the others.
  tester.GenerateNextResult().ExpectRowBatch(
      RowBatchBuilder(output_rd, 1, /*eow*/ true, /*eos*/ true)
          .AddColumn<types::Int64Value>({4})
          .AddColumn<types::StringValue>({"test4"})
          .AddColumn<types::Float64Value>({40.5})
          .get());

  EXPECT_FALSE(tester.node()->HasBatchesRemaining());
  tester.Close();

  EXPECT_EQ(1, tester.node()->RowsProcessed());
}

TEST_F(ClickHouseSourceNodeTest, UUIDAndHighLowStringToUInt128) {
  client_->Execute("DROP TABLE IF EXISTS upid_test_table");
  client_->Execute(R"(
    CREATE TABLE upid_test_table (
      upid String,
      timestamp DateTime
    ) ENGINE = MergeTree()
    ORDER BY timestamp
  )");

  const uint64_t high = 0x000000040000330eULL;
  const uint64_t low = 0x0000000000009a74ULL;
  const std::string uuid_str = sole::rebuild(high, low).str();
  const std::string high_low_str = absl::Substitute("$0:$1", high, low);

  auto upid_col = std::make_shared<clickhouse::ColumnString>();
  auto ts_col = std::make_shared<clickhouse::ColumnDateTime>();
  const time_t now_ts = std::time(nullptr);
  upid_col->Append(uuid_str);
  ts_col->Append(now_ts);
  upid_col->Append(high_low_str);
  ts_col->Append(now_ts + 1);
  upid_col->Append("00000000-0000-0000-0000-000000000000");
  ts_col->Append(now_ts + 2);
  upid_col->Append("");
  ts_col->Append(now_ts + 3);

  clickhouse::Block block;
  block.AppendColumn("upid", upid_col);
  block.AppendColumn("timestamp", ts_col);
  client_->Insert("upid_test_table", block);

  planpb::Operator op;
  op.set_op_type(planpb::OperatorType::CLICKHOUSE_SOURCE_OPERATOR);
  auto* ch_op = op.mutable_clickhouse_source_op();
  ch_op->set_host("localhost");
  ch_op->set_port(kClickHousePort);
  ch_op->set_username("default");
  ch_op->set_password("test_password");
  ch_op->set_database("default");
  ch_op->set_insecure(true);
  ch_op->set_query("SELECT upid FROM upid_test_table ORDER BY timestamp");
  ch_op->set_batch_size(1024);
  ch_op->set_streaming(false);
  ch_op->add_column_names("upid");
  ch_op->add_column_types(types::DataType::UINT128);
  ch_op->set_timestamp_column("timestamp");
  ch_op->set_start_time(1000000000000000000LL);
  ch_op->set_end_time(9223372036854775807LL);

  std::unique_ptr<plan::Operator> plan_node = plan::ClickHouseSourceOperator::FromProto(op, 1);
  RowDescriptor output_rd({types::DataType::UINT128});

  auto tester = exec::ExecNodeTester<ClickHouseSourceNode, plan::ClickHouseSourceOperator>(
      *plan_node, output_rd, std::vector<RowDescriptor>({}), exec_state_.get());

  const absl::uint128 expected = absl::MakeUint128(high, low);
  tester.GenerateNextResult().ExpectRowBatch(
      RowBatchBuilder(output_rd, 4, /*eow*/ true, /*eos*/ true)
          .AddColumn<types::UInt128Value>({expected, expected, absl::uint128(0), absl::uint128(0)})
          .get());
  tester.Close();
}

namespace {

class BuildQueryTestableNode : public ClickHouseSourceNode {
 public:
  using ClickHouseSourceNode::BuildQuery;
};

std::unique_ptr<plan::Operator> MakeQueryPlanNode(const std::string& query,
                                                  const std::string& ts_col,
                                                  const std::string& part_col, int64_t start_ns,
                                                  int32_t batch_size = 65536) {
  planpb::Operator op;
  op.set_op_type(planpb::OperatorType::CLICKHOUSE_SOURCE_OPERATOR);
  auto* ch_op = op.mutable_clickhouse_source_op();
  ch_op->set_host("localhost");
  ch_op->set_port(9000);
  ch_op->set_username("default");
  ch_op->set_database("default");
  ch_op->set_query(query);
  ch_op->set_batch_size(batch_size);
  ch_op->add_column_names("id");
  ch_op->add_column_types(types::DataType::INT64);
  ch_op->set_timestamp_column(ts_col);
  ch_op->set_partition_column(part_col);
  if (start_ns > 0) {
    ch_op->set_start_time(start_ns);
  }
  return plan::ClickHouseSourceOperator::FromProto(op, 1);
}

}  // namespace

TEST(ClickHouseSourceNodeBuildQueryTest, PushedLimitSkipsDuplicatePaginationAndIgnoresQuotedSQL) {
  gflags::FlagSaver saver;
  FLAGS_clickhouse_dsn = "";
  FLAGS_clickhouse_everyday_dsn = "";
  FLAGS_allow_unrestricted_clickhouse_dsn = true;

  auto plan_node = MakeQueryPlanNode(
      "SELECT id FROM event_logs WHERE event_time >= 1798014000123456789 "
      "AND (message = 'hit where and order by x limit 5') ORDER BY event_time DESC LIMIT 200",
      /*ts_col*/ "", /*part_col*/ "hostname", /*start_ns*/ 1798014000123456789LL, 200);
  RowDescriptor output_rd({types::DataType::INT64});
  BuildQueryTestableNode node;
  ASSERT_OK(node.Init(*plan_node, output_rd, {}));

  const std::string built = node.BuildQuery();
  EXPECT_THAT(built, ::testing::HasSubstr(
                         "AND (message = 'hit where and order by x limit 5') AND hostname = '"));
  EXPECT_THAT(built, ::testing::EndsWith("' ORDER BY event_time DESC LIMIT 201"));
  EXPECT_THAT(built, ::testing::Not(::testing::HasSubstr("OFFSET")));
}

}  // namespace exec
}  // namespace carnot
}  // namespace px
