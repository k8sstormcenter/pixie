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

#include <prometheus/counter.h>
#include <prometheus/gauge.h>
#include <prometheus/registry.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "src/common/base/base.h"
#include "src/table_store/schema/relation.h"
#include "src/table_store/table/table_store.h"
#include "src/vizier/services/agent/shared/manager/relation_info_manager.h"

namespace px {
namespace vizier {
namespace agent {

constexpr char kDefaultWorkloadProfilesTableName[] = "workload_profiles";
constexpr char kDefaultWorkloadProfileRulesTableName[] = "workload_profile_rules";
constexpr uint64_t kWorkloadProfilesTableID = 10001;
constexpr uint64_t kWorkloadProfileRulesTableID = 10002;
constexpr size_t kDefaultMaxWorkloadProfileArrowBytes = 64ULL * 1024ULL * 1024ULL;

constexpr char kWorkloadProfileUpdatesTopic[] = "KelvinWorkloadProfileUpdates";
constexpr char kWorkloadProfileSyncRequestTopic[] = "KelvinWorkloadProfileSyncRequest";

struct WorkloadProfileStoreConfig {
  std::string profiles_table_name = kDefaultWorkloadProfilesTableName;
  std::string rules_table_name = kDefaultWorkloadProfileRulesTableName;
  std::string role_annotation = "profile-role";
  std::string exclude_role = "";
  std::string binding_key = "runtime-profile";
  size_t max_arrow_bytes = kDefaultMaxWorkloadProfileArrowBytes;

  static WorkloadProfileStoreConfig FromEnv();
};

struct WorkloadProfileRow {
  int64_t time_ns = 0;
  std::string profile_ns;
  std::string profile_name;
  std::string workload_kind;
  std::string workload_name;
  std::string subject;
  std::string managed_by;
  std::string version;
  std::string inferred_app_type;
  std::string ecosystems;
  std::string labels;
  std::string annotations;
  int64_t suspicious_subtracted = 0;
  std::string subtract_summary;
  int64_t byte_size = 0;
  std::string container_name;
  std::string fragment_type;
  std::string fragment_class;
  std::string bundle;
};

struct WorkloadProfileRuleRow {
  int64_t time_ns = 0;
  std::string profile_ns;
  std::string profile_name;
  std::string container_name;
  std::string surface;
  std::string match_mode;
  std::string path;
  std::string args_expr;
  bool is_subtract = false;
  std::string fragment_type;
  std::string fragment_class;
  std::string bundle;
  std::string version;
};

struct ParsedWorkloadProfile {
  WorkloadProfileRow profile;
  std::vector<WorkloadProfileRuleRow> rules;
  size_t estimated_arrow_bytes = 0;
  bool is_bound = false;
};

/**
 * WorkloadProfileStore maintains the singleton Kelvin Arrow snapshot tables
 * (`workload_profiles` and `workload_profile_rules` by default, or env-configured names),
 * enforces the hard 64 MB Arrow memory cap across both tables, and exposes Prometheus metrics
 * (`kelvin_workload_profile_arrow_bytes`, `kelvin_workload_profiles_rejected_total`, etc.).
 */
class WorkloadProfileStore {
 public:
  WorkloadProfileStore(table_store::TableStore* table_store,
                       RelationInfoManager* relation_info_manager,
                       prometheus::Registry* metrics_registry,
                       WorkloadProfileStoreConfig config = WorkloadProfileStoreConfig::FromEnv());

  Status Init();

  /**
   * Processes a JSON sync envelope published on `KelvinWorkloadProfileUpdates`.
   */
  Status HandleSyncEnvelope(std::string_view envelope_json);

  /**
   * Directly upserts or deletes a RuntimeProfile JSON document and rebuilds the Arrow snapshot.
   */
  Status UpsertProfileJSON(std::string_view raw_json);
  Status DeleteProfile(std::string_view ns, std::string_view name);

  bool initial_sync_complete() const { return initial_sync_complete_; }
  size_t current_arrow_bytes() const { return current_arrow_bytes_; }
  size_t profiles_loaded() const { return profiles_loaded_; }
  size_t rules_loaded() const { return rules_loaded_; }
  size_t profiles_rejected() const { return profiles_rejected_; }
  const std::string& profiles_table_name() const { return config_.profiles_table_name; }
  const std::string& rules_table_name() const { return config_.rules_table_name; }

  static table_store::schema::Relation ProfilesRelation();
  static table_store::schema::Relation RulesRelation();
  static StatusOr<ParsedWorkloadProfile> ParseRuntimeProfileJSON(
      std::string_view raw_json, int64_t fallback_time_ns,
      const WorkloadProfileStoreConfig& config = WorkloadProfileStoreConfig{});

 private:
  struct ChunkBuffer {
    std::string epoch;
    std::string rv;
    size_t chunk_count = 0;
    size_t received = 0;
    size_t total_bytes = 0;
    std::chrono::steady_clock::time_point last_updated{};
    std::vector<std::string> chunks;
  };

  void PruneChunkBuffers(std::chrono::steady_clock::time_point now);
  Status RebuildTables();
  Status HandleChunkedUpsert(const std::string& epoch, const std::string& ns,
                             const std::string& name, const std::string& rv, size_t chunk_idx,
                             size_t chunk_count, std::string_view data);
  Status ApplyCompleteUpsert(const std::string& epoch, const std::string& key,
                             std::string_view raw_json);

  table_store::TableStore* table_store_;
  RelationInfoManager* relation_info_manager_;
  WorkloadProfileStoreConfig config_;

  table_store::schema::Relation profiles_rel_;
  table_store::schema::Relation rules_rel_;

  std::map<std::string, ParsedWorkloadProfile> active_profiles_;
  std::string pending_epoch_;
  std::map<std::string, ParsedWorkloadProfile> staging_profiles_;
  absl::flat_hash_map<std::string, ChunkBuffer> chunk_buffers_;
  absl::flat_hash_set<std::string> cap_rejected_keys_;
  size_t pending_chunk_bytes_ = 0;

  bool initial_sync_complete_ = false;
  size_t current_arrow_bytes_ = 0;
  size_t profiles_loaded_ = 0;
  size_t rules_loaded_ = 0;
  size_t profiles_rejected_ = 0;

  prometheus::Gauge& arrow_bytes_gauge_;
  prometheus::Gauge& profiles_loaded_gauge_;
  prometheus::Gauge& rules_loaded_gauge_;
  prometheus::Gauge& profiles_rejected_gauge_;
  prometheus::Counter& profiles_rejected_total_counter_;
};

}  // namespace agent
}  // namespace vizier
}  // namespace px
