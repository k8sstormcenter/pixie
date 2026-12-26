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

#include <algorithm>
#include <string>
#include <utility>

#include "src/carnot/planner/dynamic_tracing/ir/logicalpb/logical.pb.h"
#include "src/common/base/base.h"
#include "src/shared/tracepoint_translation/translation.h"
#include "src/vizier/services/agent/pem/tracepoint_manager.h"

namespace px {
namespace vizier {
namespace agent {

constexpr auto kUpdateInterval = std::chrono::seconds(2);
constexpr auto kLossPublishInterval = std::chrono::seconds(10);

TracepointManager::TracepointManager(px::event::Dispatcher* dispatcher, Info* agent_info,
                                     Manager::VizierNATSConnector* nats_conn,
                                     stirling::Stirling* stirling,
                                     table_store::TableStore* table_store,
                                     RelationInfoManager* relation_info_manager)
    : MessageHandler(dispatcher, agent_info, nats_conn),
      dispatcher_(dispatcher),
      nats_conn_(nats_conn),
      stirling_(stirling),
      table_store_(table_store),
      relation_info_manager_(relation_info_manager) {
  // Monitor is the background co-routine that monitors the state of the probes and sends
  // updates to the MDS.
  tracepoint_monitor_timer_ =
      dispatcher_->CreateTimer(std::bind(&TracepointManager::Monitor, this));
  // Kick off the background monitor.
  tracepoint_monitor_timer_->EnableTimer(kUpdateInterval);
  PX_UNUSED(nats_conn_);
}

Status TracepointManager::HandleMessage(std::unique_ptr<messages::VizierMessage> msg) {
  // The main purpose of handle message is to update the local state based on updates
  // from the MDS.
  if (!msg->has_tracepoint_message()) {
    return error::InvalidArgument("Can only handle probe requests");
  }

  const messages::TracepointMessage& tracepoint = msg->tracepoint_message();
  switch (tracepoint.msg_case()) {
    case messages::TracepointMessage::kRegisterTracepointRequest: {
      return HandleRegisterTracepointRequest(tracepoint.register_tracepoint_request());
    }
    case messages::TracepointMessage::kRemoveTracepointRequest: {
      return HandleRemoveTracepointRequest(tracepoint.remove_tracepoint_request());
    }
    default:
      LOG(ERROR) << "Unknown message type: " << tracepoint.msg_case() << " skipping";
  }
  return Status::OK();
}

Status TracepointManager::HandleRegisterTracepointRequest(
    const messages::RegisterTracepointRequest& req) {
  PX_ASSIGN_OR_RETURN(auto id, ParseUUID(req.id()));
  auto program = std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
  ::px::tracepoint::ConvertPlannerTracepointToStirlingTracepoint(req.tracepoint_deployment(),
                                                                 program.get());
  return RegisterLocalTracepoint(id, std::move(program), std::chrono::seconds(0));
}

Status TracepointManager::RegisterLocalTracepoint(
    sole::uuid id,
    std::unique_ptr<stirling::dynamic_tracing::ir::logical::TracepointDeployment> program,
    std::chrono::seconds ttl) {
  if (program == nullptr) {
    return error::InvalidArgument("Tracepoint deployment cannot be null");
  }
  const std::string name = program->name();
  const auto now = dispatcher_->GetTimeSource().MonotonicTime();

  TracepointInfo info;
  info.name = name;
  info.id = id;
  info.current_state = statuspb::PENDING_STATE;
  info.expected_state = statuspb::RUNNING_STATE;
  info.status = Status::OK();
  info.last_updated_at = now;
  if (ttl.count() > 0) {
    info.expires_at = now + ttl;
  }

  // Poke Stirling to actually add the tracepoint.
  stirling_->RegisterTracepoint(id, std::move(program));

  {
    std::lock_guard<std::mutex> lock(mu_);
    tracepoints_[id] = std::move(info);
  }
  return Status::OK();
}

std::optional<TracepointInfo> TracepointManager::GetTracepointByName(std::string_view name) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::optional<TracepointInfo> fallback;
  for (const auto& [id, tp] : tracepoints_) {
    if (tp.name != name) {
      continue;
    }
    if (tp.expected_state != statuspb::TERMINATED_STATE &&
        tp.current_state != statuspb::TERMINATED_STATE) {
      return tp;
    }
    fallback = tp;
  }
  return fallback;
}

std::vector<services::metadata::TracepointStatusEntry> TracepointManager::GetTracepointEntries()
    const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<services::metadata::TracepointStatusEntry> entries;
  entries.reserve(tracepoints_.size());
  for (const auto& [id, tp] : tracepoints_) {
    entries.push_back(services::metadata::TracepointStatusEntry{
        id,
        tp.name,
        tp.current_state,
        tp.status,
    });
  }
  return entries;
}

bool TracepointManager::HasPendingTracepoints() const {
  std::lock_guard<std::mutex> lock(mu_);
  for (const auto& [id, tp] : tracepoints_) {
    if (tp.current_state == statuspb::PENDING_STATE &&
        tp.expected_state == statuspb::RUNNING_STATE) {
      return true;
    }
  }
  return false;
}

Status TracepointManager::RemoveLocalTracepoint(sole::uuid id) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = tracepoints_.find(id);
  if (it == tracepoints_.end()) {
    return error::NotFound("Tracepoint with ID: $0, not found", id.str());
  }
  it->second.expected_state = statuspb::TERMINATED_STATE;
  it->second.current_state = statuspb::TERMINATED_STATE;
  return stirling_->RemoveTracepoint(id);
}

Status TracepointManager::HandleRemoveTracepointRequest(
    const messages::RemoveTracepointRequest& req) {
  PX_ASSIGN_OR_RETURN(auto id, ParseUUID(req.id()));
  std::lock_guard<std::mutex> lock(mu_);

  auto it = tracepoints_.find(id);
  if (it == tracepoints_.end()) {
    return error::NotFound("Tracepoint with ID: $0, not found", id.str());
  }

  it->second.expected_state = statuspb::TERMINATED_STATE;
  return stirling_->RemoveTracepoint(id);
}

std::string TracepointManager::DebugString() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::stringstream ss;
  auto now = std::chrono::steady_clock::now();
  ss << absl::Substitute("Tracepoint Manager Debug State:\n");
  ss << absl::Substitute("ID\tNAME\tCURRENT_STATE\tEXPECTED_STATE\tlast_updated\n");
  for (const auto& [id, tracepoint] : tracepoints_) {
    ss << absl::Substitute(
        "$0\t$1\t$2\t$3\t$4 seconds\n", id.str(), tracepoint.name,
        statuspb::LifeCycleState_Name(tracepoint.current_state),
        statuspb::LifeCycleState_Name(tracepoint.expected_state),
        std::chrono::duration_cast<std::chrono::seconds>(now - tracepoint.last_updated_at).count());
  }
  return ss.str();
}

void TracepointManager::Monitor() {
  Poll();
  tracepoint_monitor_timer_->EnableTimer(kUpdateInterval);
}

void TracepointManager::Poll() {
  std::lock_guard<std::mutex> lock(mu_);
  const auto now = dispatcher_->GetTimeSource().MonotonicTime();

  for (auto& [id, tracepoint] : tracepoints_) {
    if (tracepoint.expires_at.has_value() &&
        tracepoint.expected_state != statuspb::TERMINATED_STATE && now >= *tracepoint.expires_at) {
      tracepoint.expected_state = statuspb::TERMINATED_STATE;
      auto rm_s = stirling_->RemoveTracepoint(id);
      LOG_IF(WARNING, !rm_s.ok()) << absl::Substitute("Failed to remove expired tracepoint $0: $1",
                                                      id.str(), rm_s.msg());
    }

    auto s_or_publish = stirling_->GetTracepointInfo(id);
    statuspb::LifeCycleState current_state;
    // Get the latest current state according to stirling.
    if (s_or_publish.ok()) {
      current_state = statuspb::RUNNING_STATE;
    } else {
      switch (s_or_publish.code()) {
        case statuspb::FAILED_PRECONDITION:
          // Means the binary has not been found.
          current_state = statuspb::FAILED_STATE;
          break;
        case statuspb::RESOURCE_UNAVAILABLE:
          current_state = statuspb::PENDING_STATE;
          break;
        case statuspb::NOT_FOUND:
          // Means we didn't actually find the probe. If we requested termination,
          // it's because the probe has been removed.
          current_state = (tracepoint.expected_state == statuspb::TERMINATED_STATE)
                              ? statuspb::TERMINATED_STATE
                              : statuspb::UNKNOWN_STATE;
          break;
        default:
          current_state = statuspb::FAILED_STATE;
          break;
      }
    }

    if (current_state != statuspb::RUNNING_STATE &&
        tracepoint.expected_state == statuspb::TERMINATED_STATE) {
      current_state = statuspb::TERMINATED_STATE;
    }

    uint64_t latest_events_lost = tracepoint.events_lost;
    if (s_or_publish.ok()) {
      latest_events_lost = std::max(latest_events_lost, s_or_publish.ValueOrDie().events_lost());
    }

    if (current_state == tracepoint.current_state) {
      // No state transition; publish throttled loss-count updates when events_lost grows.
      if (latest_events_lost > tracepoint.events_lost &&
          (tracepoint.events_lost == 0 ||
           (now - tracepoint.last_loss_published_at) >= kLossPublishInterval)) {
        tracepoint.events_lost = latest_events_lost;
        tracepoint.last_loss_published_at = now;
        if (nats_conn_ != nullptr) {
          px::vizier::messages::VizierMessage msg;
          auto tracepoint_msg = msg.mutable_tracepoint_message();
          auto update_msg = tracepoint_msg->mutable_tracepoint_info_update();
          ToProto(agent_info()->agent_id, update_msg->mutable_agent_id());
          ToProto(id, update_msg->mutable_id());
          update_msg->set_state(tracepoint.current_state);
          tracepoint.status.ToProto(update_msg->mutable_status());
          update_msg->set_events_lost(tracepoint.events_lost);
          auto s = nats_conn_->Publish(msg);
          if (!s.ok()) {
            LOG(ERROR) << "Failed to update nats";
          }
        }
      }
      continue;
    }

    // The following transitions are legal:
    // 1. Pending -> Terminated: Probe is stopped before starting.
    // 2. Pending -> Running : Probe starts up.
    // 3. Running -> Terminated: Probe is stopped.
    // 4. Running -> Failed: Probe got dettached because binary died.
    // 5. Failed -> Running: Probe started up because binary came back to life.
    //
    // In all cases we basically inform the MDS.
    // In the cases where we transition to running, we need to update the schemas.

    Status probe_status = Status::OK();
    LOG(INFO) << absl::Substitute("Tracepoint[$0]::$1 has transitioned $2 -> $3", id.str(),
                                  tracepoint.name,
                                  statuspb::LifeCycleState_Name(tracepoint.current_state),
                                  statuspb::LifeCycleState_Name(current_state));
    // Check if running now, then update the schema.
    if (current_state == statuspb::RUNNING_STATE) {
      // We must have just transitioned into running. We try to apply the new schema.
      // If it fails we will trigger an error and report that to MDS.
      auto publish_pb = s_or_publish.ConsumeValueOrDie();
      auto s = UpdateSchema(id, publish_pb);
      if (!s.ok()) {
        current_state = statuspb::FAILED_STATE;
        probe_status = s;
      } else {
        tracepoint.ever_running = true;
      }
    } else if (tracepoint.current_state == statuspb::PENDING_STATE &&
               current_state == statuspb::TERMINATED_STATE) {
      probe_status = error::Cancelled(
          "Tracepoint terminated before reaching RUNNING_STATE "
          "(queued behind PEM initialization or prior compilation)");
      LOG(WARNING) << absl::Substitute("Tracepoint[$0]::$1: $2", id.str(), tracepoint.name,
                                       probe_status.msg());
    } else {
      probe_status = s_or_publish.status();
    }

    tracepoint.current_state = current_state;
    tracepoint.status = probe_status;
    tracepoint.last_updated_at = now;
    if (latest_events_lost > tracepoint.events_lost) {
      tracepoint.events_lost = latest_events_lost;
      tracepoint.last_loss_published_at = now;
    }
    if (nats_conn_ != nullptr) {
      // Update MDS with the latest status.
      px::vizier::messages::VizierMessage msg;
      auto tracepoint_msg = msg.mutable_tracepoint_message();
      auto update_msg = tracepoint_msg->mutable_tracepoint_info_update();
      ToProto(agent_info()->agent_id, update_msg->mutable_agent_id());
      ToProto(id, update_msg->mutable_id());
      update_msg->set_state(tracepoint.current_state);
      probe_status.ToProto(update_msg->mutable_status());
      update_msg->set_events_lost(tracepoint.events_lost);
      auto s = nats_conn_->Publish(msg);
      if (!s.ok()) {
        LOG(ERROR) << "Failed to update nats";
      }
    }
  }
}

Status TracepointManager::UpdateSchema(const sole::uuid& tracepoint_id,
                                       const stirling::stirlingpb::Publish& publish_pb) {
  auto relation_info_vec = ConvertPublishPBToRelationInfo(publish_pb);

  // Validate all output tables before mutating any state so partial updates cannot occur.
  for (const auto& relation_info : relation_info_vec) {
    auto existing_table = table_store_->GetTableShared(relation_info.name);
    if (existing_table != nullptr && relation_info.relation != existing_table->GetRelation()) {
      if (!dynamic_output_tables_.contains(relation_info.name)) {
        return error::Internal(
            "Tracepoint is not compatible with the schema of the specified output table. "
            "[table_name=$0]",
            relation_info.name);
      }
      for (const auto& [other_id, other_tp] : tracepoints_) {
        if (other_id != tracepoint_id && other_tp.current_state == statuspb::RUNNING_STATE &&
            other_tp.expected_state != statuspb::TERMINATED_STATE &&
            other_tp.output_tables.contains(relation_info.name)) {
          return error::Internal(
              "Tracepoint is not compatible with the schema of the specified output table. "
              "[table_name=$0]",
              relation_info.name);
        }
      }
    }
  }

  for (const auto& relation_info : relation_info_vec) {
    auto existing_table = table_store_->GetTableShared(relation_info.name);
    if (existing_table == nullptr) {
      table_store_->AddTable(table_store::Table::Create(relation_info.name, relation_info.relation),
                             relation_info.name, relation_info.id);
      dynamic_output_tables_.insert(relation_info.name);
    } else if (relation_info.relation == existing_table->GetRelation()) {
      PX_RETURN_IF_ERROR(table_store_->AddTableAlias(relation_info.id, relation_info.name));
    } else {
      LOG(INFO) << absl::Substitute(
          "Replacing dynamic tracepoint output table schema [table_name=$0]", relation_info.name);
      table_store_->ReplaceTable(
          table_store::Table::Create(relation_info.name, relation_info.relation),
          relation_info.name, relation_info.id);
    }
    tracepoints_[tracepoint_id].output_tables.insert(relation_info.name);
    if (relation_info_manager_ != nullptr) {
      PX_RETURN_IF_ERROR(relation_info_manager_->AddRelationInfo(relation_info));
    }
  }
  return Status::OK();
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
