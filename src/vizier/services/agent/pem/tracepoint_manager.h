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

#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <sole.hpp>

#include "src/stirling/source_connectors/dynamic_tracer/dynamic_tracing/ir/logicalpb/logical.pb.h"
#include "src/stirling/stirling.h"
#include "src/vizier/services/agent/shared/manager/manager.h"
#include "src/vizier/services/metadata/local/local_metadata_service.h"

namespace px {
namespace vizier {
namespace agent {

struct TracepointInfo {
  std::string name;
  sole::uuid id;
  statuspb::LifeCycleState expected_state = statuspb::UNKNOWN_STATE;
  statuspb::LifeCycleState current_state = statuspb::UNKNOWN_STATE;
  bool ever_running = false;
  uint64_t events_lost = 0;
  std::chrono::time_point<std::chrono::steady_clock> last_loss_published_at{};
  Status status = Status::OK();
  std::chrono::time_point<std::chrono::steady_clock> last_updated_at;
  std::optional<std::chrono::time_point<std::chrono::steady_clock>> expires_at;
  absl::flat_hash_set<std::string> output_tables;
};

/**
 * TracepointManager handles the lifecycles management of dynamic probes.
 *
 * This includes tracking all existing probes, listening for new probes from
 * the incoming message stream and replying to status requests.
 */
class TracepointManager : public Manager::MessageHandler {
 public:
  TracepointManager() = delete;
  TracepointManager(px::event::Dispatcher* dispatcher, Info* agent_info,
                    Manager::VizierNATSConnector* nats_conn, stirling::Stirling* stirling,
                    table_store::TableStore* table_store,
                    RelationInfoManager* relation_info_manager);

  Status HandleMessage(std::unique_ptr<messages::VizierMessage> msg) override;

  Status RegisterLocalTracepoint(
      sole::uuid id,
      std::unique_ptr<stirling::dynamic_tracing::ir::logical::TracepointDeployment> program,
      std::chrono::seconds ttl = std::chrono::seconds(0));
  Status RemoveLocalTracepoint(sole::uuid id);

  std::optional<TracepointInfo> GetTracepointByName(std::string_view name) const;
  std::vector<services::metadata::TracepointStatusEntry> GetTracepointEntries() const;
  bool HasPendingTracepoints() const;
  void Poll();

  std::string DebugString() const;

 private:
  // The tracepoint Monitor that is responsible for watching and updating the state of
  // active tracepoints.
  void Monitor();
  Status HandleRegisterTracepointRequest(const messages::RegisterTracepointRequest& req);
  Status HandleRemoveTracepointRequest(const messages::RemoveTracepointRequest& req);
  Status UpdateSchema(const sole::uuid& tracepoint_id,
                      const stirling::stirlingpb::Publish& publish_proto);

  px::event::Dispatcher* dispatcher_;
  Manager::VizierNATSConnector* nats_conn_;
  stirling::Stirling* stirling_;
  table_store::TableStore* table_store_;
  RelationInfoManager* relation_info_manager_;

  event::TimerUPtr tracepoint_monitor_timer_;
  mutable std::mutex mu_;
  // Mapping from UUIDs to tracepoint information.
  absl::flat_hash_map<sole::uuid, TracepointInfo> tracepoints_;
  // Output tables created by dynamic tracepoints (eligible for in-place schema replacement once
  // no other tracepoint writing to the table is active).
  absl::flat_hash_set<std::string> dynamic_output_tables_;
};

}  // namespace agent
}  // namespace vizier
}  // namespace px
