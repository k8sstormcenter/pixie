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

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <sole.hpp>

#include "src/carnot/udf/udf.h"
#include "src/carnot/udf/udf_wrapper.h"
#include "src/common/event/real_time_system.h"
#include "src/common/testing/testing.h"
#include "src/shared/metadata/metadata_state.h"
#include "src/shared/types/types.h"
#include "src/shared/upid/upid.h"
#include "src/vizier/funcs/md_udtfs/md_udtfs_impl.h"

namespace px {
namespace vizier {
namespace funcs {
namespace md {

TEST(GetProcessParentsTest, ListsParentsOfProcesses) {
  event::RealTimeSystem time_system;
  auto state = std::make_shared<px::md::AgentMetadataState>("myhost", 1, 123, sole::uuid4(),
                                                            "mypod", sole::uuid4(), "myvizier",
                                                            "myviziernamespace", &time_system);
  px::md::UPID child(1, 300, 3000);
  px::md::UPID parent(1, 100, 1000);
  state->AddProcessParent(child, parent);
  carnot::udf::FunctionContext ctx(state, nullptr);

  carnot::udf::UDTFWrapper<GetProcessParents> wrapper;
  auto udtf = wrapper.Make();
  arrow::UInt128Builder upids;
  arrow::UInt128Builder parent_upids;
  std::vector<arrow::ArrayBuilder*> outs{&upids, &parent_upids};
  EXPECT_FALSE(wrapper.ExecBatchUpdate(udtf.get(), &ctx, 100, &outs));

  std::shared_ptr<arrow::Array> upid_col;
  std::shared_ptr<arrow::Array> parent_upid_col;
  ASSERT_TRUE(upids.Finish(&upid_col).ok());
  ASSERT_TRUE(parent_upids.Finish(&parent_upid_col).ok());
  ASSERT_EQ(upid_col->length(), 1);
  EXPECT_EQ(static_cast<arrow::UInt128Array*>(upid_col.get())->Value(0), child.value());
  EXPECT_EQ(static_cast<arrow::UInt128Array*>(parent_upid_col.get())->Value(0), parent.value());
}

namespace {

class FakeMetadataTracepointService final
    : public vizier::services::metadata::MetadataTracepointService::Service {
 public:
  explicit FakeMetadataTracepointService(vizier::services::metadata::GetTracepointInfoResponse resp)
      : resp_(std::move(resp)) {}

  grpc::Status GetTracepointInfo(
      grpc::ServerContext*, const vizier::services::metadata::GetTracepointInfoRequest*,
      vizier::services::metadata::GetTracepointInfoResponse* response) override {
    *response = resp_;
    return grpc::Status::OK;
  }

 private:
  vizier::services::metadata::GetTracepointInfoResponse resp_;
};

void AddTracepoint(vizier::services::metadata::GetTracepointInfoResponse* resp,
                   const std::string& name, statuspb::LifeCycleState state,
                   statuspb::LifeCycleState expected_state, bool ever_running,
                   uint64_t events_lost = 0) {
  auto* tp = resp->add_tracepoints();
  auto id = sole::uuid4();
  tp->mutable_id()->set_high_bits(id.ab);
  tp->mutable_id()->set_low_bits(id.cd);
  tp->set_name(name);
  tp->set_state(state);
  tp->set_expected_state(expected_state);
  tp->set_ever_running(ever_running);
  tp->set_events_lost(events_lost);
  tp->add_schema_names("tbl_" + name);
}

}  // namespace

TEST(GetTracepointStatusTest, MapsEverRunningFailedToCrashed) {
  vizier::services::metadata::GetTracepointInfoResponse resp;
  AddTracepoint(&resp, "tp_running", statuspb::RUNNING_STATE, statuspb::RUNNING_STATE, true, 12);
  AddTracepoint(&resp, "tp_pending", statuspb::PENDING_STATE, statuspb::RUNNING_STATE, false);
  AddTracepoint(&resp, "tp_failed", statuspb::FAILED_STATE, statuspb::RUNNING_STATE, false);
  AddTracepoint(&resp, "tp_crashed", statuspb::FAILED_STATE, statuspb::RUNNING_STATE, true, 99);
  AddTracepoint(&resp, "tp_terminating", statuspb::TERMINATED_STATE, statuspb::RUNNING_STATE, true);
  AddTracepoint(&resp, "tp_terminated", statuspb::TERMINATED_STATE, statuspb::TERMINATED_STATE,
                true);

  FakeMetadataTracepointService service(std::move(resp));
  int selected_port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &selected_port);
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);

  auto channel = grpc::CreateChannel(absl::StrCat("127.0.0.1:", selected_port),
                                     grpc::InsecureChannelCredentials());
  std::shared_ptr<GetTracepointStatus::MDTPStub> stub(
      vizier::services::metadata::MetadataTracepointService::NewStub(channel).release());

  carnot::udf::UDTFWrapper<GetTracepointStatus> wrapper;
  auto udtf = std::make_unique<GetTracepointStatus>(stub, [](grpc::ClientContext*) {});
  carnot::udf::FunctionContext ctx(nullptr, nullptr);
  ASSERT_OK(udtf->Init(&ctx));

  arrow::UInt128Builder id_builder;
  arrow::StringBuilder name_builder;
  arrow::StringBuilder state_builder;
  arrow::StringBuilder status_builder;
  arrow::StringBuilder tables_builder;
  arrow::Int64Builder events_lost_builder;
  std::vector<arrow::ArrayBuilder*> outs{&id_builder,     &name_builder,   &state_builder,
                                         &status_builder, &tables_builder, &events_lost_builder};
  EXPECT_FALSE(wrapper.ExecBatchUpdate(udtf.get(), &ctx, 10, &outs));

  std::shared_ptr<arrow::Array> name_col;
  std::shared_ptr<arrow::Array> state_col;
  std::shared_ptr<arrow::Array> events_lost_col;
  ASSERT_TRUE(name_builder.Finish(&name_col).ok());
  ASSERT_TRUE(state_builder.Finish(&state_col).ok());
  ASSERT_TRUE(events_lost_builder.Finish(&events_lost_col).ok());
  auto* names = static_cast<arrow::StringArray*>(name_col.get());
  auto* states = static_cast<arrow::StringArray*>(state_col.get());
  auto* events_lost = static_cast<arrow::Int64Array*>(events_lost_col.get());

  ASSERT_EQ(names->length(), 6);
  EXPECT_EQ(names->GetString(0), "tp_running");
  EXPECT_EQ(states->GetString(0), "running");
  EXPECT_EQ(events_lost->Value(0), 12);
  EXPECT_EQ(names->GetString(1), "tp_pending");
  EXPECT_EQ(states->GetString(1), "pending");
  EXPECT_EQ(events_lost->Value(1), 0);
  EXPECT_EQ(names->GetString(2), "tp_failed");
  EXPECT_EQ(states->GetString(2), "failed");
  EXPECT_EQ(events_lost->Value(2), 0);
  EXPECT_EQ(names->GetString(3), "tp_crashed");
  EXPECT_EQ(states->GetString(3), "crashed");
  EXPECT_EQ(events_lost->Value(3), 99);
  EXPECT_EQ(names->GetString(4), "tp_terminating");
  EXPECT_EQ(states->GetString(4), "terminating");
  EXPECT_EQ(events_lost->Value(4), 0);
  EXPECT_EQ(names->GetString(5), "tp_terminated");
  EXPECT_EQ(states->GetString(5), "terminated");
  EXPECT_EQ(events_lost->Value(5), 0);

  server->Shutdown();
}

TEST(GetAgentTracepointStatusTest, ReturnsPerAgentStatusAndLoss) {
  vizier::services::metadata::GetTracepointInfoResponse resp;
  auto* tp = resp.add_tracepoints();
  auto tp_id = sole::uuid4();
  tp->mutable_id()->set_high_bits(tp_id.ab);
  tp->mutable_id()->set_low_bits(tp_id.cd);
  tp->set_name("dt_trace");
  tp->set_state(statuspb::FAILED_STATE);
  tp->set_expected_state(statuspb::RUNNING_STATE);
  tp->set_ever_running(true);
  tp->set_events_lost(85902);

  auto add_agent = [&](const std::string& hostname, statuspb::LifeCycleState state,
                       bool ever_running, const std::string& msg, uint64_t events_lost) {
    auto* as = tp->add_agent_statuses();
    auto agt_id = sole::uuid4();
    as->mutable_agent_id()->set_high_bits(agt_id.ab);
    as->mutable_agent_id()->set_low_bits(agt_id.cd);
    as->set_hostname(hostname);
    as->set_state(state);
    as->set_ever_running(ever_running);
    as->set_events_lost(events_lost);
    if (!msg.empty()) {
      as->mutable_status()->set_msg(msg);
    }
    return absl::MakeUint128(agt_id.ab, agt_id.cd);
  };

  auto agt1 = add_agent("node-1", statuspb::RUNNING_STATE, true, "", 0);
  auto agt2 = add_agent("node-2", statuspb::FAILED_STATE, true, "runtime error", 85902);
  auto agt3 = add_agent("node-3", statuspb::RUNNING_STATE, true, "", 0);

  FakeMetadataTracepointService service(std::move(resp));
  int selected_port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &selected_port);
  builder.RegisterService(&service);
  auto server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);

  auto channel = grpc::CreateChannel(absl::StrCat("127.0.0.1:", selected_port),
                                     grpc::InsecureChannelCredentials());
  std::shared_ptr<GetAgentTracepointStatus::MDTPStub> stub(
      vizier::services::metadata::MetadataTracepointService::NewStub(channel).release());

  carnot::udf::UDTFWrapper<GetAgentTracepointStatus> wrapper;
  auto udtf = std::make_unique<GetAgentTracepointStatus>(stub, [](grpc::ClientContext*) {});
  carnot::udf::FunctionContext ctx(nullptr, nullptr);
  ASSERT_OK(udtf->Init(&ctx));

  arrow::UInt128Builder tp_id_builder;
  arrow::StringBuilder name_builder;
  arrow::UInt128Builder agent_id_builder;
  arrow::StringBuilder hostname_builder;
  arrow::StringBuilder state_builder;
  arrow::StringBuilder status_builder;
  arrow::Int64Builder events_lost_builder;
  std::vector<arrow::ArrayBuilder*> outs{&tp_id_builder,      &name_builder,  &agent_id_builder,
                                         &hostname_builder,   &state_builder, &status_builder,
                                         &events_lost_builder};
  EXPECT_FALSE(wrapper.ExecBatchUpdate(udtf.get(), &ctx, 10, &outs));

  std::shared_ptr<arrow::Array> tp_id_col;
  std::shared_ptr<arrow::Array> name_col;
  std::shared_ptr<arrow::Array> agent_id_col;
  std::shared_ptr<arrow::Array> hostname_col;
  std::shared_ptr<arrow::Array> state_col;
  std::shared_ptr<arrow::Array> status_col;
  std::shared_ptr<arrow::Array> events_lost_col;
  ASSERT_TRUE(tp_id_builder.Finish(&tp_id_col).ok());
  ASSERT_TRUE(name_builder.Finish(&name_col).ok());
  ASSERT_TRUE(agent_id_builder.Finish(&agent_id_col).ok());
  ASSERT_TRUE(hostname_builder.Finish(&hostname_col).ok());
  ASSERT_TRUE(state_builder.Finish(&state_col).ok());
  ASSERT_TRUE(status_builder.Finish(&status_col).ok());
  ASSERT_TRUE(events_lost_builder.Finish(&events_lost_col).ok());

  auto* agent_ids = static_cast<arrow::UInt128Array*>(agent_id_col.get());
  auto* hostnames = static_cast<arrow::StringArray*>(hostname_col.get());
  auto* states = static_cast<arrow::StringArray*>(state_col.get());
  auto* statuses = static_cast<arrow::StringArray*>(status_col.get());
  auto* events_lost = static_cast<arrow::Int64Array*>(events_lost_col.get());

  ASSERT_EQ(hostnames->length(), 3);
  EXPECT_EQ(agent_ids->Value(0), agt1);
  EXPECT_EQ(hostnames->GetString(0), "node-1");
  EXPECT_EQ(states->GetString(0), "running");
  EXPECT_EQ(statuses->GetString(0), "");
  EXPECT_EQ(events_lost->Value(0), 0);

  EXPECT_EQ(agent_ids->Value(1), agt2);
  EXPECT_EQ(hostnames->GetString(1), "node-2");
  EXPECT_EQ(states->GetString(1), "crashed");
  EXPECT_EQ(statuses->GetString(1), "runtime error");
  EXPECT_EQ(events_lost->Value(1), 85902);

  EXPECT_EQ(agent_ids->Value(2), agt3);
  EXPECT_EQ(hostnames->GetString(2), "node-3");
  EXPECT_EQ(states->GetString(2), "running");
  EXPECT_EQ(statuses->GetString(2), "");
  EXPECT_EQ(events_lost->Value(2), 0);

  server->Shutdown();
}

}  // namespace md
}  // namespace funcs
}  // namespace vizier
}  // namespace px
