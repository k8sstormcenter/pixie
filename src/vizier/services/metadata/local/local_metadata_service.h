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

#pragma once

#include <grpcpp/grpcpp.h>

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include "src/common/base/base.h"
#include "src/common/system/kernel_version.h"
#include "src/common/uuid/uuid.h"
#include "src/table_store/table_store.h"
#include "src/vizier/services/metadata/metadatapb/service.grpc.pb.h"
#include "src/vizier/services/metadata/metadatapb/service.pb.h"

namespace px {
namespace vizier {
namespace services {
namespace metadata {

struct LocalAgentInfo {
  sole::uuid agent_id;
  std::string hostname;
  std::string pod_name;
  std::string host_ip;
  px::system::KernelInfo kernel_info;
};

struct TracepointStatusEntry {
  sole::uuid id;
  std::string name;
  statuspb::LifeCycleState state = statuspb::UNKNOWN_STATE;
  Status status = Status::OK();
};

using TracepointStatusCallback = std::function<std::vector<TracepointStatusEntry>()>;

/**
 * LocalMetadataServiceImpl implements a local stub for the MetadataService.
 * GetSchemas reads from the table store and GetAgentInfo returns either the
 * caller-supplied LocalAgentInfo or static defaults for local test setups.
 * All other methods return UNIMPLEMENTED status.
 */
class LocalMetadataServiceImpl final : public MetadataService::Service {
 public:
  LocalMetadataServiceImpl() = delete;
  explicit LocalMetadataServiceImpl(table_store::TableStore* table_store,
                                    std::optional<LocalAgentInfo> agent_info = std::nullopt)
      : table_store_(table_store), agent_info_(std::move(agent_info)) {}

  void SetAgentInfo(LocalAgentInfo agent_info) {
    std::lock_guard<std::mutex> lock(agent_info_mu_);
    agent_info_ = std::move(agent_info);
  }

  ::grpc::Status GetSchemas(::grpc::ServerContext*, const SchemaRequest*,
                            SchemaResponse* response) override {
    auto table_ids = table_store_->GetTableIDs();
    auto* schema = response->mutable_schema();

    for (const auto& table_id : table_ids) {
      std::string table_name = table_store_->GetTableName(table_id);
      if (table_name.empty()) {
        LOG(WARNING) << "Failed to get table name for ID: " << table_id;
        continue;
      }

      auto* table = table_store_->GetTable(table_id);
      if (table == nullptr) {
        LOG(WARNING) << "Failed to get table for ID: " << table_id;
        continue;
      }

      auto relation = table->GetRelation();
      auto& rel_proto = (*schema->mutable_relation_map())[table_name];

      for (size_t i = 0; i < relation.NumColumns(); ++i) {
        auto* col = rel_proto.add_columns();
        col->set_column_name(relation.GetColumnName(i));
        col->set_column_type(relation.GetColumnType(i));
        col->set_column_desc("");
        col->set_pattern_type(types::PatternType::GENERAL);
      }

      rel_proto.set_desc("");
    }

    return ::grpc::Status::OK;
  }

  ::grpc::Status GetAgentUpdates(::grpc::ServerContext*, const AgentUpdatesRequest*,
                                 ::grpc::ServerWriter<AgentUpdatesResponse>*) override {
    return ::grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "GetAgentUpdates not implemented");
  }

  ::grpc::Status GetAgentInfo(::grpc::ServerContext*, const AgentInfoRequest*,
                              AgentInfoResponse* response) override {
    std::optional<LocalAgentInfo> info_copy;
    {
      std::lock_guard<std::mutex> lock(agent_info_mu_);
      info_copy = agent_info_;
    }

    auto* agent_metadata = response->add_info();
    auto* agent = agent_metadata->mutable_agent();
    auto* agent_info = agent->mutable_info();

    auto* agent_id = agent_info->mutable_agent_id();
    auto* host_info = agent_info->mutable_host_info();
    auto* kernel = host_info->mutable_kernel();
    auto* carnot_info = agent_metadata->mutable_carnot_info();
    auto* carnot_agent_id = carnot_info->mutable_agent_id();

    if (info_copy.has_value()) {
      ToProto(info_copy->agent_id, agent_id);
      ToProto(info_copy->agent_id, carnot_agent_id);
      host_info->set_hostname(info_copy->hostname);
      host_info->set_pod_name(info_copy->pod_name);
      host_info->set_host_ip(info_copy->host_ip);
      kernel->set_version(info_copy->kernel_info.version.version);
      kernel->set_major_rev(info_copy->kernel_info.version.major_rev);
      kernel->set_minor_rev(info_copy->kernel_info.version.minor_rev);
      host_info->set_kernel_headers_installed(info_copy->kernel_info.kernel_headers_installed);
      agent_info->set_ip_address(info_copy->host_ip);
    } else {
      // Fallback fixed UUID: 12345678-1234-1234-1234-123456789abc
      agent_id->set_high_bits(0x1234567812341234);
      agent_id->set_low_bits(0x1234123456789abc);
      carnot_agent_id->set_high_bits(0x1234567812341234);
      carnot_agent_id->set_low_bits(0x1234123456789abc);
      host_info->set_hostname("local-test-host");
      host_info->set_pod_name("local-pem-pod");
      host_info->set_host_ip("127.0.0.1");
      kernel->set_version(5);
      kernel->set_major_rev(15);
      kernel->set_minor_rev(0);
      host_info->set_kernel_headers_installed(true);
      agent_info->set_ip_address("127.0.0.1");
    }

    auto* capabilities = agent_info->mutable_capabilities();
    capabilities->set_collects_data(true);

    auto* parameters = agent_info->mutable_parameters();
    parameters->set_profiler_stack_trace_sample_period_ms(100);

    auto current_time_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    agent->set_create_time_ns(current_time_ns);
    agent->set_last_heartbeat_ns(current_time_ns);
    agent->set_asid(0);

    auto* status = agent_metadata->mutable_status();
    status->set_ns_since_last_heartbeat(0);
    status->set_state(px::vizier::services::shared::agent::AgentState::AGENT_STATE_HEALTHY);

    carnot_info->set_query_broker_address("local-pem:50300");
    carnot_info->set_has_grpc_server(true);
    carnot_info->set_grpc_address("local-pem:50300");
    carnot_info->set_has_data_store(true);
    carnot_info->set_processes_data(true);
    carnot_info->set_accepts_remote_sources(false);
    carnot_info->set_asid(0);

    return ::grpc::Status::OK;
  }

  ::grpc::Status GetWithPrefixKey(::grpc::ServerContext*, const WithPrefixKeyRequest*,
                                  WithPrefixKeyResponse*) override {
    return ::grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "GetWithPrefixKey not implemented");
  }

 private:
  table_store::TableStore* table_store_;
  mutable std::mutex agent_info_mu_;
  std::optional<LocalAgentInfo> agent_info_;
};

/**
 * LocalMetadataTracepointServiceImpl implements GetTracepointInfo using an optional
 * caller-supplied callback. If no callback is configured, it returns an empty OK response.
 */
class LocalMetadataTracepointServiceImpl final : public MetadataTracepointService::Service {
 public:
  explicit LocalMetadataTracepointServiceImpl(TracepointStatusCallback callback = {})
      : callback_(std::move(callback)) {}

  void SetTracepointStatusCallback(TracepointStatusCallback callback) {
    std::lock_guard<std::mutex> lock(mu_);
    callback_ = std::move(callback);
  }

  ::grpc::Status RegisterTracepoint(::grpc::ServerContext*, const RegisterTracepointRequest*,
                                    RegisterTracepointResponse*) override {
    return ::grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "RegisterTracepoint not implemented");
  }

  ::grpc::Status GetTracepointInfo(::grpc::ServerContext*, const GetTracepointInfoRequest* request,
                                   GetTracepointInfoResponse* response) override {
    TracepointStatusCallback cb;
    {
      std::lock_guard<std::mutex> lock(mu_);
      cb = callback_;
    }
    if (!cb) {
      return ::grpc::Status::OK;
    }

    absl::flat_hash_set<sole::uuid> filter_ids;
    for (const auto& id_pb : request->ids()) {
      auto id_or_s = ParseUUID(id_pb);
      if (id_or_s.ok()) {
        filter_ids.insert(id_or_s.ConsumeValueOrDie());
      }
    }

    for (const auto& entry : cb()) {
      if (!filter_ids.empty() && !filter_ids.contains(entry.id)) {
        continue;
      }
      auto* tp_state = response->add_tracepoints();
      ToProto(entry.id, tp_state->mutable_id());
      tp_state->set_name(entry.name);
      tp_state->set_state(entry.state);
      tp_state->set_expected_state(entry.state);
      if (!entry.status.ok()) {
        entry.status.ToProto(tp_state->add_statuses());
      }
    }

    return ::grpc::Status::OK;
  }

  ::grpc::Status RemoveTracepoint(::grpc::ServerContext*, const RemoveTracepointRequest*,
                                  RemoveTracepointResponse*) override {
    return ::grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "RemoveTracepoint not implemented");
  }

 private:
  mutable std::mutex mu_;
  TracepointStatusCallback callback_;
};

/**
 * LocalMetadataGRPCServer wraps LocalMetadataServiceImpl and
 * LocalMetadataTracepointServiceImpl on a single in-process gRPC server.
 */
class LocalMetadataGRPCServer {
 public:
  LocalMetadataGRPCServer() = delete;
  explicit LocalMetadataGRPCServer(table_store::TableStore* table_store)
      : LocalMetadataGRPCServer(table_store, std::nullopt, {}) {}

  LocalMetadataGRPCServer(table_store::TableStore* table_store,
                          std::optional<LocalAgentInfo> agent_info,
                          TracepointStatusCallback tracepoint_status_cb = {})
      : metadata_service_(
            std::make_unique<LocalMetadataServiceImpl>(table_store, std::move(agent_info))),
        tracepoint_service_(
            std::make_unique<LocalMetadataTracepointServiceImpl>(std::move(tracepoint_status_cb))) {
    grpc::ServerBuilder builder;

    builder.RegisterService(metadata_service_.get());
    builder.RegisterService(tracepoint_service_.get());

    grpc_server_ = builder.BuildAndStart();
    CHECK(grpc_server_ != nullptr);

    grpc::ChannelArguments args;
    inproc_channel_ = grpc_server_->InProcessChannel(args);
    CHECK(inproc_channel_ != nullptr);

    LOG(INFO) << "Starting Local Metadata service (in-process)";
  }

  void SetAgentInfo(LocalAgentInfo agent_info) {
    metadata_service_->SetAgentInfo(std::move(agent_info));
  }

  void SetTracepointStatusCallback(TracepointStatusCallback callback) {
    tracepoint_service_->SetTracepointStatusCallback(std::move(callback));
  }

  void Stop() {
    inproc_channel_.reset();
    if (grpc_server_) {
      grpc_server_->Shutdown();
    }
    grpc_server_.reset(nullptr);
  }

  ~LocalMetadataGRPCServer() { Stop(); }

  std::shared_ptr<MetadataService::Stub> StubGenerator() const {
    return std::shared_ptr<MetadataService::Stub>(MetadataService::NewStub(inproc_channel_));
  }

  std::shared_ptr<MetadataTracepointService::Stub> MdtpStubGenerator(
      const std::string& = "") const {
    return std::shared_ptr<MetadataTracepointService::Stub>(
        MetadataTracepointService::NewStub(inproc_channel_));
  }

 private:
  std::unique_ptr<grpc::Server> grpc_server_;
  std::shared_ptr<grpc::Channel> inproc_channel_;
  std::unique_ptr<LocalMetadataServiceImpl> metadata_service_;
  std::unique_ptr<LocalMetadataTracepointServiceImpl> tracepoint_service_;
};

}  // namespace metadata
}  // namespace services
}  // namespace vizier
}  // namespace px
