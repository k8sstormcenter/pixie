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
#include <cstdint>
#include <string>
#include <vector>

#include <absl/base/internal/spinlock.h>
#include <absl/container/btree_map.h>

#include "src/shared/schema/utils.h"
#include "src/vizier/messages/messagespb/messages.pb.h"

namespace px {
namespace vizier {
namespace agent {
/**
 * @brief Manager of relation info for a given agent. In the future, this can be used to provide
 * diff-updates of a schema rather than passing the entire schema through the update message.
 */
class RelationInfoManager {
 public:
  /**
   * @brief Upserts the relation info in the agent state and advances the schema version.
   *
   * @param relation_info: The relation to add or update.
   * @return Status::OK().
   */
  Status AddRelationInfo(RelationInfo relation_info);

  /**
   * Checks to see if a relation with the given name exists.
   * @param name The name of the relation.
   * @return true if it exists.
   */
  bool HasRelation(std::string_view name) const;

  /**
   * @brief Adds schema updates to the update_info message and records pending_sent_version_.
   *
   * Does NOT clear has_updates() until AckSchemaUpdates() is called upon HeartbeatAck.
   *
   * @param update_info: the message that should receive the updated schema info.
   */
  void AddSchemaToUpdateInfo(messages::AgentUpdateInfo* update_info) const;

  /**
   * @brief Marks the most recently serialized schema version as acknowledged by MDS.
   */
  void AckSchemaUpdates();

  /**
   * @brief Resets acknowledged schema tracking (e.g., on heartbeat disable / re-registration).
   */
  void ResetSchemaAck();

  bool has_updates() const;

  uint64_t schema_version() const;
  uint64_t acked_version() const;

  bool has_relations() const {
    absl::base_internal::SpinLockHolder lock(&relation_info_map_lock_);
    return !relation_info_map_.empty();
  }

 private:
  uint64_t schema_version_ ABSL_GUARDED_BY(relation_info_map_lock_) = 0;
  mutable uint64_t pending_sent_version_ ABSL_GUARDED_BY(relation_info_map_lock_) = 0;
  uint64_t acked_version_ ABSL_GUARDED_BY(relation_info_map_lock_) = 0;
  mutable absl::base_internal::SpinLock relation_info_map_lock_;
  absl::btree_map<std::string, RelationInfo> relation_info_map_
      ABSL_GUARDED_BY(relation_info_map_lock_);
};

}  // namespace agent
}  // namespace vizier
}  // namespace px
