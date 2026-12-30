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

#include "src/vizier/services/agent/kelvin/kelvin_manager.h"

#include <chrono>
#include <string>
#include <utility>

#include "src/common/metrics/metrics.h"
#include "src/vizier/services/agent/shared/manager/exec.h"
#include "src/vizier/services/agent/shared/manager/manager.h"
#include "src/vizier/services/agent/shared/manager/memory_guard.h"
#include "src/vizier/services/agent/shared/manager/ssl.h"

namespace px {
namespace vizier {
namespace agent {

namespace {
constexpr auto kWorkloadProfileResyncRetryInterval = std::chrono::seconds(5);
}  // namespace

Status KelvinManager::InitImpl() {
  workload_profile_store_ = std::make_unique<WorkloadProfileStore>(
      table_store(), relation_info_manager(), &GetMetricsRegistry());
  return workload_profile_store_->Init();
}

Status KelvinManager::PostRegisterHookImpl() {
  const size_t max_concurrent_queries =
      FLAGS_kelvin_max_concurrent_queries > 0
          ? static_cast<size_t>(FLAGS_kelvin_max_concurrent_queries)
          : 0U;
  auto execute_query_handler = std::make_shared<ExecuteQueryMessageHandler>(
      dispatcher(), info(), agent_nats_connector(), carnot(), max_concurrent_queries);
  PX_RETURN_IF_ERROR(RegisterMessageHandler(messages::VizierMessage::MsgCase::kExecuteQueryRequest,
                                            execute_query_handler));

  workload_profile_nats_connector_ = std::make_unique<WorkloadProfileNATSConnector>(
      nats_addr_, kWorkloadProfileSyncRequestTopic, kWorkloadProfileUpdatesTopic,
      SSL::DefaultNATSCreds());
  PX_RETURN_IF_ERROR(workload_profile_nats_connector_->Connect(dispatcher()));
  workload_profile_nats_connector_->RegisterMessageHandler(
      [this](WorkloadProfileNATSConnector::MsgType msg) {
        if (!msg) {
          return;
        }
        std::string payload = std::move(*msg->mutable_value());
        dispatcher()->Post([this, payload = std::move(payload)]() {
          if (!workload_profile_store_) {
            return;
          }
          Status s = workload_profile_store_->HandleSyncEnvelope(payload);
          LOG_IF(WARNING, !s.ok()) << "Failed to apply workload profile sync envelope: " << s.msg();
        });
      });

  workload_profile_resync_timer_ =
      dispatcher()->CreateTimer([this]() { RequestWorkloadProfileResync(); });
  workload_profile_resync_timer_->EnableTimer(std::chrono::milliseconds(0));

  return Status::OK();
}

void KelvinManager::RequestWorkloadProfileResync() {
  if (!workload_profile_store_ || workload_profile_store_->initial_sync_complete()) {
    return;
  }
  if (workload_profile_nats_connector_) {
    google::protobuf::StringValue req;
    req.set_value(R"({"type":"resync"})");
    Status s = workload_profile_nats_connector_->Publish(req);
    LOG_IF(WARNING, !s.ok()) << "Failed to publish workload profile resync request: " << s.msg();
  }
  if (workload_profile_resync_timer_) {
    workload_profile_resync_timer_->EnableTimer(kWorkloadProfileResyncRetryInterval);
  }
}

Status KelvinManager::StopImpl(std::chrono::milliseconds) {
  if (workload_profile_resync_timer_) {
    workload_profile_resync_timer_->DisableTimer();
  }
  if (workload_profile_nats_connector_) {
    workload_profile_nats_connector_->RemoveMessageHandler();
  }
  return Status::OK();
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
