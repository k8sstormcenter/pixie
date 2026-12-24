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

#include <absl/base/internal/spinlock.h>
#include "src/shared/metadata/standalone_state_manager.h"

namespace px {
namespace md {

std::shared_ptr<const AgentMetadataState>
StandaloneAgentMetadataStateManager::CurrentAgentMetadataState() {
  absl::base_internal::SpinLockHolder lock(&agent_metadata_state_lock_);
  return std::const_pointer_cast<const AgentMetadataState>(agent_metadata_state_);
}

void StandaloneAgentMetadataStateManager::AddProcessParent(UPID upid, UPID parent_upid) {
  process_parents_.enqueue({upid, parent_upid});
}

void StandaloneAgentMetadataStateManager::AddProcessCgroup(UPID upid, uint64_t cgroup_id,
                                                           std::string cgroup_path) {
  process_cgroups_.enqueue({upid, cgroup_id, std::move(cgroup_path)});
}

Status StandaloneAgentMetadataStateManager::PerformMetadataStateUpdate() {
  // There should never be more than one update, but this just here for safety.
  std::lock_guard<std::mutex> state_update_lock(metadata_state_update_lock_);

  /*
   * Performing a state update involves:
   *   1. Create a copy of the current metadata state.
   *   2. Scan proc for changes and apply process parent / cgroup updates.
   *   3. Set current update time and increment the epoch.
   *   4. Replace the current agent_metadata_state_ ptr.
   */
  uint64_t epoch_id = 0;
  std::shared_ptr<AgentMetadataState> shadow_state;
  {
    absl::base_internal::SpinLockHolder lock(&agent_metadata_state_lock_);
    // Copy the current state into the shadow state.
    shadow_state = agent_metadata_state_->CloneToShared();
    epoch_id = agent_metadata_state_->epoch_id();
  }

  int64_t ts = agent_metadata_state_->current_time();
  UpdateStandalonePIDs(ts, proc_parser_, shadow_state.get(), /*pid_updates=*/nullptr);
  ApplyProcessParents(shadow_state.get(), &process_parents_);
  ApplyProcessCgroups(shadow_state.get(), &process_cgroups_);

  {
    absl::base_internal::SpinLockHolder lock(&cidr_lock_);
    if (service_cidr_.has_value()) {
      shadow_state->k8s_metadata_state()->set_service_cidr(std::move(service_cidr_.value()));
      service_cidr_.reset();
    }
    if (pod_cidrs_.has_value()) {
      shadow_state->k8s_metadata_state()->set_pod_cidrs(std::move(pod_cidrs_.value()));
      pod_cidrs_.reset();
    }
    if (control_plane_cidrs_.has_value()) {
      shadow_state->k8s_metadata_state()->set_control_plane_cidrs(
          std::move(control_plane_cidrs_.value()));
      control_plane_cidrs_.reset();
    }
  }

  if (shadow_state->k8s_metadata_state()->pod_cidrs().empty()) {
    // Set Pod CIDR to be as exclusive as possible, because client-side tracing will be
    // disabled for any addresses that fall in the CIDR.
    px::CIDRBlock pod_cidr;
    PX_RETURN_IF_ERROR(px::ParseCIDRBlock("0.0.0.1/32", &pod_cidr));
    shadow_state->k8s_metadata_state()->set_pod_cidrs({pod_cidr});
  }

  // Increment epoch and update ts before periodic sweeps so epoch 0 -> 1 does not
  // immediately reap short-lived BPF-reported PIDs queued for this update tick.
  ++epoch_id;
  shadow_state->set_epoch_id(epoch_id);
  shadow_state->set_last_update_ts_ns(ts);

  if (epoch_id % kEpochsBetweenPIDLivenessSweep == 0) {
    shadow_state->ReapDeadPIDsByLiveness(ts, [&](const UPID& upid, const PIDInfo*) {
      auto start_or = proc_parser_.GetPIDStartTimeTicks(static_cast<int32_t>(upid.pid()));
      return start_or.ok() && start_or.ValueOrDie() == upid.start_ts();
    });
  }

  if (epoch_id % kEpochsBetweenObjectDeletion == 0 ||
      (FLAGS_mds_max_dead_pids > 0 && shadow_state->NumStoppedPIDs() > FLAGS_mds_max_dead_pids)) {
    shadow_state->CleanupExpiredPIDs(ts, DeadPIDRetentionTimeNS(kMinObjectRetentionAfterDeathNS),
                                     static_cast<size_t>(FLAGS_mds_max_dead_pids));
  }
  VLOG(1) << absl::Substitute("Starting update of current MDS, epoch_id=$0", epoch_id);
  VLOG(2) << "Current State: \n" << shadow_state->DebugString(1 /* indent_level */);

  {
    absl::base_internal::SpinLockHolder lock(&agent_metadata_state_lock_);
    agent_metadata_state_ = std::move(shadow_state);
    shadow_state.reset();
  }

  VLOG(1) << "State Update Complete";
  VLOG(2) << "New MDS State: " << agent_metadata_state_->DebugString();
  return Status::OK();
}

}  // namespace md
}  // namespace px
