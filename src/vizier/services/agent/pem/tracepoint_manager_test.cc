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

#include <google/protobuf/text_format.h>
#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "src/common/event/event.h"
#include "src/common/event/nats.h"
#include "src/common/testing/event/simulated_time_system.h"
#include "src/common/testing/protobuf.h"

#include "src/common/testing/testing.h"
#include "src/stirling/testing/stirling_mock.h"
#include "src/vizier/services/agent/pem/tracepoint_manager.h"
#include "src/vizier/services/agent/shared/manager/test_utils.h"

namespace px {
namespace vizier {
namespace agent {

using ::google::protobuf::TextFormat;
using stirling::stirlingpb::InfoClass;
using stirling::stirlingpb::Publish;
using ::testing::_;
using ::testing::Return;

const char* kInfoClass0 = R"(
  schema {
    name: "cpu"
    elements {
      name: "user_percentage"
      type: FLOAT64
      stype: ST_NONE
      ptype: METRIC_GAUGE
      desc: "User percentage"
    }
    tabletized: false
    tabletization_key: 18446744073709551615
  }
)";

class TracepointManagerTest : public ::testing::Test {
 protected:
  void TearDown() override { dispatcher_->Exit(); }

  TracepointManagerTest() {
    time_system_ = std::make_unique<event::SimulatedTimeSystem>();
    api_ = std::make_unique<px::event::APIImpl>(time_system_.get());
    dispatcher_ = api_->AllocateDispatcher("manager");
    nats_conn_ = std::make_unique<FakeNATSConnector<px::vizier::messages::VizierMessage>>();

    relation_info_manager_ = std::make_unique<RelationInfoManager>();
    agent_info_ = agent::Info{};
    agent_info_.capabilities.set_collects_data(true);

    tracepoint_manager_ = std::make_unique<TracepointManager>(
        dispatcher_.get(), &agent_info_, nats_conn_.get(), &stirling_, &table_store_,
        relation_info_manager_.get());
  }

  Publish createTestPublishMsg() {
    Publish expected_publish_pb;
    auto* info_class = expected_publish_pb.add_published_info_classes();
    CHECK(TextFormat::MergeFromString(kInfoClass0, info_class));
    info_class->set_id(0);
    return expected_publish_pb;
  }

  messages::TracepointInfoUpdate extractTracepointInfoUpdate(const messages::VizierMessage& msg) {
    CHECK(msg.has_tracepoint_message());
    CHECK(msg.tracepoint_message().has_tracepoint_info_update());
    return msg.tracepoint_message().tracepoint_info_update();
  }

  std::unique_ptr<event::SimulatedTimeSystem> time_system_;
  std::unique_ptr<event::APIImpl> api_;
  std::unique_ptr<event::Dispatcher> dispatcher_;
  std::unique_ptr<RelationInfoManager> relation_info_manager_;
  std::unique_ptr<TracepointManager> tracepoint_manager_;
  std::unique_ptr<FakeNATSConnector<px::vizier::messages::VizierMessage>> nats_conn_;
  table_store::TableStore table_store_;
  agent::Info agent_info_;
  stirling::MockStirling stirling_;
};

TEST_F(TracepointManagerTest, BadMessage) {
  auto msg = std::make_unique<px::vizier::messages::VizierMessage>();
  msg->mutable_heartbeat_ack()->set_sequence_number(0);
  EXPECT_NOT_OK(tracepoint_manager_->HandleMessage(std::move(msg)));
}

TEST_F(TracepointManagerTest, CreateTracepoint) {
  auto msg = std::make_unique<px::vizier::messages::VizierMessage>();
  auto* tracepoint_req = msg->mutable_tracepoint_message()->mutable_register_tracepoint_request();
  sole::uuid tracepoint_id = sole::uuid4();
  ToProto(tracepoint_id, tracepoint_req->mutable_id());
  auto* tracepoint = tracepoint_req->mutable_tracepoint_deployment();
  tracepoint->set_name("test_tracepoint");

  EXPECT_CALL(stirling_,
              RegisterTracepoint(tracepoint_id,
                                 ::testing::Pointee(testing::proto::EqualsProto(*tracepoint))));
  EXPECT_OK(tracepoint_manager_->HandleMessage(std::move(msg)));

  EXPECT_CALL(stirling_, GetTracepointInfo(tracepoint_id))
      .WillOnce(Return(error::ResourceUnavailable("Not ready yet")));

  time_system_->Sleep(std::chrono::seconds(5));
  dispatcher_->Run(event::Dispatcher::RunType::NonBlock);

  // Check to make sure no updates were sent to MDS.
  EXPECT_EQ(0, nats_conn_->published_msgs().size());

  // In the next step we will make Stirling return a valid proto.
  // This should cause the publications of the updated state.
  Publish expected_publish_pb = createTestPublishMsg();
  EXPECT_CALL(stirling_, GetTracepointInfo(tracepoint_id))
      .WillRepeatedly(Return(expected_publish_pb));

  time_system_->Sleep(std::chrono::seconds(10));
  dispatcher_->Run(event::Dispatcher::RunType::NonBlock);

  ASSERT_EQ(1, nats_conn_->published_msgs().size());
  auto update = extractTracepointInfoUpdate(nats_conn_->published_msgs()[0]);
  EXPECT_EQ(statuspb::RUNNING_STATE, update.state());
  EXPECT_TRUE(relation_info_manager_->HasRelation("cpu"));
}

TEST_F(TracepointManagerTest, CreateTracepointFailed) {
  auto msg = std::make_unique<px::vizier::messages::VizierMessage>();
  auto* tracepoint_req = msg->mutable_tracepoint_message()->mutable_register_tracepoint_request();
  sole::uuid tracepoint_id = sole::uuid4();
  ToProto(tracepoint_id, tracepoint_req->mutable_id());
  auto* tracepoint = tracepoint_req->mutable_tracepoint_deployment();
  tracepoint->set_name("test_tracepoint");

  EXPECT_CALL(stirling_,
              RegisterTracepoint(tracepoint_id,
                                 ::testing::Pointee(testing::proto::EqualsProto(*tracepoint))));
  EXPECT_OK(tracepoint_manager_->HandleMessage(std::move(msg)));

  EXPECT_CALL(stirling_, GetTracepointInfo(tracepoint_id))
      .WillOnce(Return(error::ResourceUnavailable("Not ready yet")));

  time_system_->Sleep(std::chrono::seconds(5));
  dispatcher_->Run(event::Dispatcher::RunType::NonBlock);

  // Check to make sure no updates were sent to MDS.
  EXPECT_EQ(0, nats_conn_->published_msgs().size());
  EXPECT_CALL(stirling_, GetTracepointInfo(tracepoint_id))
      .WillRepeatedly(Return(error::Internal("Probe failed for unknown reasons")));

  time_system_->Sleep(std::chrono::seconds(10));
  dispatcher_->Run(event::Dispatcher::RunType::NonBlock);

  ASSERT_EQ(1, nats_conn_->published_msgs().size());
  auto update = extractTracepointInfoUpdate(nats_conn_->published_msgs()[0]);
  EXPECT_EQ(statuspb::FAILED_STATE, update.state());
}

TEST_F(TracepointManagerTest, CreateTracepointPreconditionFailed) {
  // Precondition failed happens when the binary does not exist on this machine.
  auto msg = std::make_unique<px::vizier::messages::VizierMessage>();
  auto* tracepoint_req = msg->mutable_tracepoint_message()->mutable_register_tracepoint_request();
  sole::uuid tracepoint_id = sole::uuid4();
  ToProto(tracepoint_id, tracepoint_req->mutable_id());
  auto* tracepoint = tracepoint_req->mutable_tracepoint_deployment();
  tracepoint->set_name("test_tracepoint");

  EXPECT_CALL(stirling_,
              RegisterTracepoint(tracepoint_id,
                                 ::testing::Pointee(testing::proto::EqualsProto(*tracepoint))));
  EXPECT_OK(tracepoint_manager_->HandleMessage(std::move(msg)));

  EXPECT_CALL(stirling_, GetTracepointInfo(tracepoint_id))
      .WillOnce(Return(error::ResourceUnavailable("Not ready yet")));

  time_system_->Sleep(std::chrono::seconds(5));
  dispatcher_->Run(event::Dispatcher::RunType::NonBlock);

  // Check to make sure no updates were sent to MDS.
  EXPECT_EQ(0, nats_conn_->published_msgs().size());
  EXPECT_CALL(stirling_, GetTracepointInfo(tracepoint_id))
      .WillRepeatedly(Return(error::FailedPrecondition("nothing to see here")));

  time_system_->Sleep(std::chrono::seconds(10));
  dispatcher_->Run(event::Dispatcher::RunType::NonBlock);

  ASSERT_EQ(1, nats_conn_->published_msgs().size());
  auto update = extractTracepointInfoUpdate(nats_conn_->published_msgs()[0]);
  EXPECT_EQ(statuspb::FAILED_STATE, update.state());
}

TEST_F(TracepointManagerTest, RemovePendingTracepointReportsCancelledStatus) {
  auto register_msg = std::make_unique<px::vizier::messages::VizierMessage>();
  auto* tracepoint_req =
      register_msg->mutable_tracepoint_message()->mutable_register_tracepoint_request();
  sole::uuid tracepoint_id = sole::uuid4();
  ToProto(tracepoint_id, tracepoint_req->mutable_id());
  auto* tracepoint = tracepoint_req->mutable_tracepoint_deployment();
  tracepoint->set_name("short_ttl_tracepoint");

  EXPECT_CALL(stirling_,
              RegisterTracepoint(tracepoint_id,
                                 ::testing::Pointee(testing::proto::EqualsProto(*tracepoint))));
  EXPECT_OK(tracepoint_manager_->HandleMessage(std::move(register_msg)));

  EXPECT_CALL(stirling_, GetTracepointInfo(tracepoint_id))
      .WillOnce(Return(error::ResourceUnavailable("Probe deployment in progress.")));

  time_system_->Sleep(std::chrono::seconds(5));
  dispatcher_->Run(event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(0, nats_conn_->published_msgs().size());

  auto remove_msg = std::make_unique<px::vizier::messages::VizierMessage>();
  auto* remove_req = remove_msg->mutable_tracepoint_message()->mutable_remove_tracepoint_request();
  ToProto(tracepoint_id, remove_req->mutable_id());

  EXPECT_CALL(stirling_, RemoveTracepoint(tracepoint_id)).WillOnce(Return(Status::OK()));
  EXPECT_OK(tracepoint_manager_->HandleMessage(std::move(remove_msg)));

  EXPECT_CALL(stirling_, GetTracepointInfo(tracepoint_id))
      .WillRepeatedly(Return(error::ResourceUnavailable("Probe removal in progress.")));

  time_system_->Sleep(std::chrono::seconds(5));
  dispatcher_->Run(event::Dispatcher::RunType::NonBlock);

  ASSERT_EQ(1, nats_conn_->published_msgs().size());
  auto update = extractTracepointInfoUpdate(nats_conn_->published_msgs()[0]);
  EXPECT_EQ(statuspb::TERMINATED_STATE, update.state());
  EXPECT_EQ(statuspb::CANCELLED, update.status().err_code());
  EXPECT_EQ(
      "Tracepoint terminated before reaching RUNNING_STATE "
      "(queued behind PEM initialization or prior compilation)",
      update.status().msg());
}

TEST_F(TracepointManagerTest, StandaloneNullNatsAndLocalTracepointLifecycle) {
  event::SimulatedTimeSystem local_time;
  px::event::APIImpl local_api(&local_time);
  auto local_dispatcher = local_api.AllocateDispatcher("standalone_manager");
  auto standalone_tp_mgr = std::make_unique<TracepointManager>(
      local_dispatcher.get(), &agent_info_, /*nats_conn*/ nullptr, &stirling_, &table_store_,
      relation_info_manager_.get());
  DEFER(local_dispatcher->Exit());

  sole::uuid tp_id = sole::uuid4();
  auto program = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  program->set_name("standalone_probe");

  EXPECT_CALL(stirling_, RegisterTracepoint(tp_id, _));
  ASSERT_OK(standalone_tp_mgr->RegisterLocalTracepoint(tp_id, std::move(program),
                                                       std::chrono::seconds(0)));
  EXPECT_TRUE(standalone_tp_mgr->HasPendingTracepoints());

  auto by_name = standalone_tp_mgr->GetTracepointByName("standalone_probe");
  ASSERT_TRUE(by_name.has_value());
  EXPECT_EQ(tp_id, by_name->id);
  EXPECT_EQ(statuspb::PENDING_STATE, by_name->current_state);

  Publish publish_pb = createTestPublishMsg();
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id)).WillRepeatedly(Return(publish_pb));

  standalone_tp_mgr->Poll();
  EXPECT_FALSE(standalone_tp_mgr->HasPendingTracepoints());

  auto entries = standalone_tp_mgr->GetTracepointEntries();
  ASSERT_EQ(1U, entries.size());
  EXPECT_EQ(tp_id, entries[0].id);
  EXPECT_EQ("standalone_probe", entries[0].name);
  EXPECT_EQ(statuspb::RUNNING_STATE, entries[0].state);
  EXPECT_OK(entries[0].status);
  EXPECT_NE(nullptr, table_store_.GetTable("cpu"));
}

TEST_F(TracepointManagerTest, LocalTracepointTTLRemovesProbeWhenExpired) {
  sole::uuid tp_id = sole::uuid4();
  auto program = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  program->set_name("ttl_probe");

  EXPECT_CALL(stirling_, RegisterTracepoint(tp_id, _));
  ASSERT_OK(tracepoint_manager_->RegisterLocalTracepoint(tp_id, std::move(program),
                                                         std::chrono::seconds(10)));

  Publish publish_pb = createTestPublishMsg();
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id)).WillOnce(Return(publish_pb));
  tracepoint_manager_->Poll();

  auto active = tracepoint_manager_->GetTracepointByName("ttl_probe");
  ASSERT_TRUE(active.has_value());
  EXPECT_EQ(statuspb::RUNNING_STATE, active->current_state);

  // Advance simulated time past the 10s TTL; Poll/Monitor must remove the tracepoint cleanly.
  time_system_->Sleep(std::chrono::seconds(12));
  EXPECT_CALL(stirling_, RemoveTracepoint(tp_id)).WillRepeatedly(Return(Status::OK()));
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id))
      .WillRepeatedly(Return(error::NotFound("probe removed")));
  dispatcher_->Run(event::Dispatcher::RunType::NonBlock);
  tracepoint_manager_->Poll();

  auto expired = tracepoint_manager_->GetTracepointByName("ttl_probe");
  ASSERT_TRUE(expired.has_value());
  EXPECT_EQ(statuspb::TERMINATED_STATE, expired->current_state);
}

TEST_F(TracepointManagerTest, FM6_ReRegisteredDynamicTracepointAlwaysPushesFreshSchema) {
  sole::uuid tp_id1 = sole::uuid4();
  auto prog1 = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  prog1->set_name("dyn_probe");

  EXPECT_CALL(stirling_, RegisterTracepoint(tp_id1, _));
  ASSERT_OK(tracepoint_manager_->RegisterLocalTracepoint(tp_id1, std::move(prog1)));

  Publish pub1 = createTestPublishMsg();
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id1)).WillOnce(Return(pub1));
  tracepoint_manager_->Poll();
  EXPECT_TRUE(relation_info_manager_->has_updates());

  // Simulate heartbeat serializing & acking schema v1.
  messages::AgentUpdateInfo hb1;
  relation_info_manager_->AddSchemaToUpdateInfo(&hb1);
  relation_info_manager_->AckSchemaUpdates();
  EXPECT_FALSE(relation_info_manager_->has_updates());

  // Re-register tracepoint writing to the same table with a new table_id (1).
  sole::uuid tp_id2 = sole::uuid4();
  auto prog2 = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  prog2->set_name("dyn_probe");
  EXPECT_CALL(stirling_, RegisterTracepoint(tp_id2, _));
  ASSERT_OK(tracepoint_manager_->RegisterLocalTracepoint(tp_id2, std::move(prog2)));

  Publish pub2 = createTestPublishMsg();
  pub2.mutable_published_info_classes(0)->set_id(1);
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id1)).WillRepeatedly(Return(pub1));
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id2)).WillOnce(Return(pub2));
  tracepoint_manager_->Poll();

  // FM-6: relation_info_manager_ must mark has_updates() == true again!
  EXPECT_TRUE(relation_info_manager_->has_updates());
  EXPECT_NE(nullptr, table_store_.GetTable(1));
}

namespace {

Publish MakeCustomProbePublish(uint64_t table_id, const std::string& table_name, bool two_columns) {
  Publish publish_pb;
  auto* info_class = publish_pb.add_published_info_classes();
  info_class->set_id(table_id);
  auto* schema = info_class->mutable_schema();
  schema->set_name(table_name);
  schema->set_tabletized(false);
  schema->set_tabletization_key(std::numeric_limits<uint64_t>::max());

  auto* col1 = schema->add_elements();
  col1->set_name("col1");
  col1->set_type(types::INT64);
  col1->set_stype(types::ST_NONE);
  col1->set_ptype(types::METRIC_COUNTER);

  if (two_columns) {
    auto* col2 = schema->add_elements();
    col2->set_name("col2");
    col2->set_type(types::STRING);
    col2->set_stype(types::ST_NONE);
    col2->set_ptype(types::GENERAL);
  }
  return publish_pb;
}

}  // namespace

TEST_F(TracepointManagerTest, ReplaceTerminatedTracepointOutputSchema) {
  sole::uuid tp_id1 = sole::uuid4();
  auto prog1 = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  prog1->set_name("custom_probe_v1");

  EXPECT_CALL(stirling_, RegisterTracepoint(tp_id1, _));
  ASSERT_OK(tracepoint_manager_->RegisterLocalTracepoint(tp_id1, std::move(prog1)));

  Publish pub1 = MakeCustomProbePublish(/*table_id=*/0, "custom_probe", /*two_columns=*/false);
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id1)).WillRepeatedly(Return(pub1));
  tracepoint_manager_->Poll();

  auto tp1 = tracepoint_manager_->GetTracepointByName("custom_probe_v1");
  ASSERT_TRUE(tp1.has_value());
  EXPECT_EQ(statuspb::RUNNING_STATE, tp1->current_state);
  ASSERT_NE(nullptr, table_store_.GetTable("custom_probe"));
  EXPECT_EQ(1U, table_store_.GetTable("custom_probe")->GetRelation().NumColumns());

  // Terminate tracepoint A before registering tracepoint B with an updated schema.
  EXPECT_CALL(stirling_, RemoveTracepoint(tp_id1)).WillOnce(Return(Status::OK()));
  ASSERT_OK(tracepoint_manager_->RemoveLocalTracepoint(tp_id1));
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id1))
      .WillRepeatedly(Return(error::NotFound("probe removed")));
  tracepoint_manager_->Poll();

  tp1 = tracepoint_manager_->GetTracepointByName("custom_probe_v1");
  ASSERT_TRUE(tp1.has_value());
  EXPECT_EQ(statuspb::TERMINATED_STATE, tp1->current_state);

  // Register tracepoint B outputting "custom_probe" with 2 columns and a new table ID (1).
  sole::uuid tp_id2 = sole::uuid4();
  auto prog2 = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  prog2->set_name("custom_probe_v2");
  EXPECT_CALL(stirling_, RegisterTracepoint(tp_id2, _));
  ASSERT_OK(tracepoint_manager_->RegisterLocalTracepoint(tp_id2, std::move(prog2)));

  Publish pub2 = MakeCustomProbePublish(/*table_id=*/1, "custom_probe", /*two_columns=*/true);
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id2)).WillRepeatedly(Return(pub2));
  tracepoint_manager_->Poll();

  auto tp2 = tracepoint_manager_->GetTracepointByName("custom_probe_v2");
  ASSERT_TRUE(tp2.has_value());
  EXPECT_EQ(statuspb::RUNNING_STATE, tp2->current_state);
  ASSERT_NE(nullptr, table_store_.GetTable("custom_probe"));
  EXPECT_EQ(2U, table_store_.GetTable("custom_probe")->GetRelation().NumColumns());
  EXPECT_FALSE(table_store_.HasTable(0));
  EXPECT_TRUE(table_store_.HasTable(1));

  // Verify relation_info_manager_ also received the updated 2-column schema.
  messages::AgentUpdateInfo hb;
  relation_info_manager_->AddSchemaToUpdateInfo(&hb);
  bool found_updated = false;
  for (const auto& s : hb.schema()) {
    if (s.name() == "custom_probe") {
      EXPECT_EQ(2, s.columns_size());
      found_updated = true;
    }
  }
  EXPECT_TRUE(found_updated);
}

TEST_F(TracepointManagerTest, RejectStaticTableSchemaMismatch) {
  // Pre-populate a static table in table_store_ before any dynamic tracepoint registers it.
  table_store::schema::Relation static_rel({types::DataType::FLOAT64}, {"static_col"});
  table_store_.AddTable(table_store::Table::Create("static_table", static_rel), "static_table", 10);

  sole::uuid tp_id = sole::uuid4();
  auto prog = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  prog->set_name("static_conflict_probe");
  EXPECT_CALL(stirling_, RegisterTracepoint(tp_id, _));
  ASSERT_OK(tracepoint_manager_->RegisterLocalTracepoint(tp_id, std::move(prog)));

  Publish pub = MakeCustomProbePublish(/*table_id=*/20, "static_table", /*two_columns=*/true);
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id)).WillRepeatedly(Return(pub));
  tracepoint_manager_->Poll();

  auto tp = tracepoint_manager_->GetTracepointByName("static_conflict_probe");
  ASSERT_TRUE(tp.has_value());
  EXPECT_EQ(statuspb::FAILED_STATE, tp->current_state);
  EXPECT_EQ(1U, table_store_.GetTable("static_table")->GetRelation().NumColumns());
  EXPECT_TRUE(table_store_.HasTable(10));
}

TEST_F(TracepointManagerTest, RejectActiveTracepointSchemaConflict) {
  sole::uuid tp_id1 = sole::uuid4();
  auto prog1 = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  prog1->set_name("custom_probe_active");
  EXPECT_CALL(stirling_, RegisterTracepoint(tp_id1, _));
  ASSERT_OK(tracepoint_manager_->RegisterLocalTracepoint(tp_id1, std::move(prog1)));

  Publish pub1 = MakeCustomProbePublish(/*table_id=*/0, "custom_probe", /*two_columns=*/false);
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id1)).WillRepeatedly(Return(pub1));
  tracepoint_manager_->Poll();

  auto tp1 = tracepoint_manager_->GetTracepointByName("custom_probe_active");
  ASSERT_TRUE(tp1.has_value());
  EXPECT_EQ(statuspb::RUNNING_STATE, tp1->current_state);

  // Register a second tracepoint with a conflicting schema while tp_id1 is still running.
  sole::uuid tp_id2 = sole::uuid4();
  auto prog2 = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  prog2->set_name("custom_probe_conflict");
  EXPECT_CALL(stirling_, RegisterTracepoint(tp_id2, _));
  ASSERT_OK(tracepoint_manager_->RegisterLocalTracepoint(tp_id2, std::move(prog2)));

  Publish pub2 = MakeCustomProbePublish(/*table_id=*/1, "custom_probe", /*two_columns=*/true);
  EXPECT_CALL(stirling_, GetTracepointInfo(tp_id2)).WillRepeatedly(Return(pub2));
  tracepoint_manager_->Poll();

  auto tp2 = tracepoint_manager_->GetTracepointByName("custom_probe_conflict");
  ASSERT_TRUE(tp2.has_value());
  EXPECT_EQ(statuspb::FAILED_STATE, tp2->current_state);

  // Tracepoint A's 1-column schema must remain intact.
  ASSERT_NE(nullptr, table_store_.GetTable("custom_probe"));
  EXPECT_EQ(1U, table_store_.GetTable("custom_probe")->GetRelation().NumColumns());
  EXPECT_TRUE(table_store_.HasTable(0));
  EXPECT_FALSE(table_store_.HasTable(1));
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
