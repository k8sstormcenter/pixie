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

#include "src/carnot/planner/ir/clickhouse_source_ir.h"

#include <clickhouse/client.h>

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "src/carnot/clickhouse/tls.h"
#include "src/carnot/planner/ir/ir.h"

namespace px {
namespace carnot {
namespace planner {

namespace {

std::string QuoteClickHouseTableIfNeeded(const std::string& name) {
  if (name.find('.') == std::string::npos && name.find('-') == std::string::npos) {
    return name;
  }
  std::string escaped;
  escaped.reserve(name.size() + 2);
  escaped.push_back('`');
  for (char c : name) {
    if (c == '`') escaped.push_back('`');
    escaped.push_back(c);
  }
  escaped.push_back('`');
  return escaped;
}

}  // namespace

std::string ClickHouseSourceIR::DebugString() const {
  return absl::Substitute("$0(id=$1, table=$2)", type_string(), id(), table_name_);
}

Status ClickHouseSourceIR::ToProto(planpb::Operator* op) const {
  auto pb = op->mutable_clickhouse_source_op();
  op->set_op_type(planpb::CLICKHOUSE_SOURCE_OPERATOR);

  // Set ClickHouse connection parameters from stored values
  pb->set_host(host_);
  pb->set_port(port_);
  pb->set_username(username_);
  pb->set_password(password_);
  pb->set_database(database_);
  pb->set_insecure(insecure_);

  if (!column_index_map_set()) {
    return error::InvalidArgument("ClickHouseSource columns are not set.");
  }

  DCHECK(is_type_resolved());
  DCHECK_EQ(column_index_map_.size(), resolved_table_type()->ColumnNames().size());

  // Build the query with explicit column list to match output_descriptor_ order
  std::vector<std::string> column_list;
  for (const auto& [idx, col_name] : Enumerate(resolved_table_type()->ColumnNames())) {
    column_list.push_back(col_name);
    pb->add_column_names(col_name);
    auto val_type = std::static_pointer_cast<ValueType>(
        resolved_table_type()->GetColumnType(col_name).ConsumeValueOrDie());
    pb->add_column_types(val_type->data_type());
  }

  // Generate SELECT with explicit columns instead of SELECT * to ensure correct column ordering
  std::string query = absl::Substitute("SELECT $0 FROM $1", absl::StrJoin(column_list, ", "),
                                       QuoteClickHouseTableIfNeeded(table_name_));

  std::vector<std::string> where_clauses;
  bool embed_time_in_query = false;
  if (!timestamp_column_.empty()) {
    if (timestamp_ch_type_ == "UInt64" || timestamp_ch_type_ == "Int64") {
      embed_time_in_query = true;
      if (IsTimeStartSet()) {
        where_clauses.push_back(
            absl::Substitute("$0 >= $1", timestamp_column_, std::max<int64_t>(0, time_start_ns())));
      }
      if (IsTimeStopSet()) {
        where_clauses.push_back(
            absl::Substitute("$0 <= $1", timestamp_column_, std::max<int64_t>(0, time_stop_ns())));
      }
    } else if (absl::StartsWith(timestamp_ch_type_, "DateTime64")) {
      embed_time_in_query = true;
      if (IsTimeStartSet()) {
        where_clauses.push_back(absl::Substitute("$0 >= fromUnixTimestamp64Nano($1)",
                                                 timestamp_column_,
                                                 std::max<int64_t>(0, time_start_ns())));
      }
      if (IsTimeStopSet()) {
        where_clauses.push_back(absl::Substitute("$0 <= fromUnixTimestamp64Nano($1)",
                                                 timestamp_column_,
                                                 std::max<int64_t>(0, time_stop_ns())));
      }
    }
  }

  for (const auto& clause : pushed_where_clauses_) {
    where_clauses.push_back(absl::Substitute("($0)", clause));
  }
  if (!where_clauses.empty()) {
    query += " WHERE " + absl::StrJoin(where_clauses, " AND ");
  }

  if (embed_time_in_query && !timestamp_column_.empty()) {
    query += absl::Substitute(" ORDER BY $0 DESC", timestamp_column_);
  }

  constexpr int32_t kDefaultClickHouseBatchSize = 65536;
  if (HasPushedLimit()) {
    const int64_t lim = std::max<int64_t>(0, pushed_limit());
    query += absl::Substitute(" LIMIT $0", lim);
    pb->set_batch_size(
        static_cast<int32_t>(std::clamp<int64_t>(lim, 1, kDefaultClickHouseBatchSize)));
  } else {
    pb->set_batch_size(kDefaultClickHouseBatchSize);
  }

  pb->set_query(query);

  if (IsTimeStartSet()) {
    pb->set_start_time(time_start_ns());
  }

  if (IsTimeStopSet()) {
    pb->set_end_time(time_stop_ns());
  }

  // Set timestamp and partition columns from stored values
  pb->set_timestamp_column(embed_time_in_query ? "" : timestamp_column_);
  pb->set_partition_column("hostname");

  return Status::OK();
}

Status ClickHouseSourceIR::Init(const std::string& table_name,
                                const std::vector<std::string>& select_columns,
                                const std::string& host, int port, const std::string& username,
                                const std::string& password, const std::string& database,
                                const std::string& timestamp_column) {
  table_name_ = table_name;
  column_names_ = select_columns;
  host_ = host;
  port_ = port;
  username_ = username;
  password_ = password;
  database_ = database;
  timestamp_column_ = timestamp_column;
  return Status::OK();
}

StatusOr<absl::flat_hash_set<std::string>> ClickHouseSourceIR::PruneOutputColumnsToImpl(
    const absl::flat_hash_set<std::string>& output_colnames) {
  DCHECK(column_index_map_set());
  DCHECK(is_type_resolved());
  std::vector<std::string> new_col_names;
  std::vector<int64_t> new_col_index_map;

  auto col_names = resolved_table_type()->ColumnNames();
  for (const auto& [idx, name] : Enumerate(col_names)) {
    if (output_colnames.contains(name)) {
      new_col_names.push_back(name);
      new_col_index_map.push_back(column_index_map_[idx]);
    }
  }
  if (new_col_names != resolved_table_type()->ColumnNames()) {
    column_names_ = new_col_names;
  }
  column_index_map_ = new_col_index_map;
  return output_colnames;
}

Status ClickHouseSourceIR::CopyFromNodeImpl(const IRNode* node,
                                            absl::flat_hash_map<const IRNode*, IRNode*>*) {
  const ClickHouseSourceIR* source_ir = static_cast<const ClickHouseSourceIR*>(node);

  table_name_ = source_ir->table_name_;
  time_start_ns_ = source_ir->time_start_ns_;
  time_stop_ns_ = source_ir->time_stop_ns_;
  column_names_ = source_ir->column_names_;
  column_index_map_set_ = source_ir->column_index_map_set_;
  column_index_map_ = source_ir->column_index_map_;

  username_ = source_ir->username_;
  password_ = source_ir->password_;
  database_ = source_ir->database_;
  port_ = source_ir->port_;
  host_ = source_ir->host_;
  insecure_ = source_ir->insecure_;
  timestamp_column_ = source_ir->timestamp_column_;
  timestamp_ch_type_ = source_ir->timestamp_ch_type_;
  nullable_columns_ = source_ir->nullable_columns_;
  pushed_where_clauses_ = source_ir->pushed_where_clauses_;
  pushed_limit_ = source_ir->pushed_limit_;

  return Status::OK();
}

StatusOr<types::DataType> ClickHouseSourceIR::ClickHouseTypeToPixieType(
    const std::string& ch_type_name) {
  // Integer types - Pixie only supports INT64
  if (ch_type_name == "UInt8" || ch_type_name == "UInt16" || ch_type_name == "UInt32" ||
      ch_type_name == "UInt64" || ch_type_name == "Int8" || ch_type_name == "Int16" ||
      ch_type_name == "Int32" || ch_type_name == "Int64") {
    return types::DataType::INT64;
  }
  // UInt128
  if (ch_type_name == "UInt128") {
    return types::DataType::UINT128;
  }
  // Floating point types - Pixie only supports FLOAT64
  if (ch_type_name == "Float32" || ch_type_name == "Float64") {
    return types::DataType::FLOAT64;
  }
  // String types
  if (ch_type_name == "String" || ch_type_name == "FixedString" ||
      absl::StartsWith(ch_type_name, "FixedString(")) {
    return types::DataType::STRING;
  }
  // Date/time types
  if (ch_type_name == "DateTime" || absl::StartsWith(ch_type_name, "DateTime64")) {
    return types::DataType::TIME64NS;
  }
  // Boolean type (stored as UInt8 in ClickHouse)
  if (ch_type_name == "Bool") {
    return types::DataType::BOOLEAN;
  }
  return types::DataType::STRING;
}

StatusOr<table_store::schema::Relation> ClickHouseSourceIR::InferRelationFromClickHouse(
    CompilerState* compiler_state, const std::string& table_name) {
  // Check if ClickHouse config is available
  // TODO(ddelnano): Add this check in when the configuration plumbing is done.
  auto* ch_config = compiler_state->clickhouse_config();
  PX_UNUSED(ch_config);

  const std::string cache_key =
      insecure_
          ? absl::Substitute("$0:$1/$2/$3/$4?insecure=1", host_, port_, username_, database_,
                             table_name)
          : absl::Substitute("$0:$1/$2/$3/$4", host_, port_, username_, database_, table_name);
  if (compiler_state != nullptr) {
    auto cache_it = compiler_state->clickhouse_schema_cache()->find(cache_key);
    if (cache_it != compiler_state->clickhouse_schema_cache()->end()) {
      auto ts_it = cache_it->second.column_ch_types.find(timestamp_column_);
      if (ts_it != cache_it->second.column_ch_types.end()) {
        timestamp_ch_type_ = ts_it->second;
      }
      nullable_columns_.clear();
      for (const auto& [col_name, col_type] : cache_it->second.column_ch_types) {
        if (col_type.find("Nullable(") != std::string::npos) {
          nullable_columns_.insert(col_name);
        }
      }
      return cache_it->second.relation;
    }
  }

  // Use stored connection parameters from Init()

  clickhouse::ClientOptions options;
  options.SetHost(host_);
  options.SetPort(port_);
  options.SetUser(username_);
  options.SetPassword(password_);
  options.SetDefaultDatabase(database_);
  clickhouse_tls::SSLContext ssl_ctx;
  PX_RETURN_IF_ERROR(clickhouse_tls::Configure(insecure_, &options, &ssl_ctx));

  // Create ClickHouse client
  std::unique_ptr<clickhouse::Client> client;
  try {
    client = std::make_unique<clickhouse::Client>(options);
  } catch (const std::exception& e) {
    return error::Internal("Failed to connect to ClickHouse at $0:$1 - $2", host_, port_, e.what());
  }

  // Query ClickHouse for table schema using DESCRIBE TABLE
  std::string describe_query =
      absl::Substitute("DESCRIBE TABLE $0", QuoteClickHouseTableIfNeeded(table_name));

  table_store::schema::Relation relation;
  absl::flat_hash_map<std::string, std::string> column_ch_types;
  bool query_executed = false;

  try {
    client->Select(describe_query, [&](const clickhouse::Block& block) {
      query_executed = true;
      // DESCRIBE TABLE returns columns: name, type, default_type, default_expression, comment,
      // codec_expression, ttl_expression
      size_t num_rows = block.GetRowCount();

      if (num_rows == 0) {
        return;
      }

      // Get the column name and type columns
      auto name_column = block[0]->As<clickhouse::ColumnString>();
      auto type_column = block[1]->As<clickhouse::ColumnString>();

      for (size_t i = 0; i < num_rows; ++i) {
        std::string col_name = std::string(name_column->At(i));
        std::string col_type = std::string(type_column->At(i));
        column_ch_types[col_name] = col_type;

        // Convert ClickHouse type to Pixie type
        auto pixie_type_or = ClickHouseTypeToPixieType(col_type);
        if (!pixie_type_or.ok()) {
          LOG(WARNING) << "Failed to convert ClickHouse type '" << col_type << "' for column '"
                       << col_name << "'. Using STRING as fallback.";
          relation.AddColumn(types::DataType::STRING, col_name, types::SemanticType::ST_NONE);
        } else {
          types::DataType pixie_type = pixie_type_or.ConsumeValueOrDie();
          // Determine semantic type based on column name or type
          types::SemanticType semantic_type = types::SemanticType::ST_NONE;
          if (pixie_type == types::DataType::TIME64NS) {
            semantic_type = types::SemanticType::ST_TIME_NS;
          }
          relation.AddColumn(pixie_type, col_name, semantic_type);
        }
      }
    });
  } catch (const std::exception& e) {
    return error::Internal("Failed to query ClickHouse table schema for '$0': $1", table_name,
                           e.what());
  }

  if (!query_executed || relation.NumColumns() == 0) {
    return error::Internal("Table '$0' not found in ClickHouse or has no columns.", table_name);
  }

  auto ts_it = column_ch_types.find(timestamp_column_);
  if (ts_it != column_ch_types.end()) {
    timestamp_ch_type_ = ts_it->second;
  }
  nullable_columns_.clear();
  for (const auto& [col_name, col_type] : column_ch_types) {
    if (col_type.find("Nullable(") != std::string::npos) {
      nullable_columns_.insert(col_name);
    }
  }
  if (compiler_state != nullptr) {
    (*compiler_state->clickhouse_schema_cache())[cache_key] =
        CachedClickHouseSchema{relation, std::move(column_ch_types)};
  }

  return relation;
}

Status ClickHouseSourceIR::ResolveType(CompilerState* compiler_state) {
  table_store::schema::Relation table_relation;

  auto existing_relation = false;
  auto relation_it = compiler_state->relation_map()->find(table_name());
  const bool in_relation_map = (relation_it != compiler_state->relation_map()->end());

  StatusOr<table_store::schema::Relation> relation_or =
      error::Internal("ClickHouse host is not configured.");
  if (!host_.empty()) {
    relation_or = InferRelationFromClickHouse(compiler_state, table_name());
  }

  if (relation_or.ok()) {
    auto ch_relation = relation_or.ConsumeValueOrDie();
    if (in_relation_map) {
      const auto& mem_rel = relation_it->second;
      for (size_t i = 0; i < ch_relation.NumColumns(); ++i) {
        const auto& col_name = ch_relation.GetColumnName(i);
        const auto ch_type = ch_relation.GetColumnType(i);
        const auto ch_sem = ch_relation.GetColumnSemanticType(i);

        types::DataType out_type = ch_type;
        types::SemanticType out_sem = ch_sem;
        if (mem_rel.HasColumn(col_name)) {
          const auto mem_type = mem_rel.GetColumnType(col_name);
          const auto mem_sem = mem_rel.GetColumnSemanticType(col_name);
          if (mem_type == types::DataType::UINT128 && ch_type == types::DataType::STRING) {
            out_type = types::DataType::UINT128;
            out_sem = mem_sem;
          } else if (mem_type == types::DataType::BOOLEAN && ch_type == types::DataType::INT64) {
            out_type = types::DataType::BOOLEAN;
            out_sem = mem_sem;
          } else if (mem_type == ch_type) {
            out_type = ch_type;
            out_sem = (mem_sem != types::SemanticType::ST_NONE) ? mem_sem : ch_sem;
          }
        }
        table_relation.AddColumn(out_type, col_name, out_sem);
      }
    } else {
      table_relation = std::move(ch_relation);
    }
    existing_relation = false;
  } else if (in_relation_map) {
    VLOG(1) << absl::Substitute(
        "Failed to infer schema from ClickHouse for '$0' ($1); falling back to relation_map.",
        table_name(), relation_or.status().msg());
    table_relation = relation_it->second;
    existing_relation = true;
  } else {
    return CreateIRNodeError(
        "Table '$0' not found in relation_map and failed to infer from ClickHouse: $1", table_name_,
        relation_or.status().msg());
  }
  auto full_table_type = TableType::Create(table_relation);
  if (select_all()) {
    // For select_all, add all table columns plus ClickHouse-added columns (hostname, event_time)
    std::vector<int64_t> column_indices;
    int64_t table_column_count = static_cast<int64_t>(table_relation.NumColumns());

    // Add all table columns
    for (int64_t i = 0; i < table_column_count; ++i) {
      column_indices.push_back(i);
    }

    // Add ClickHouse-added columns
    if (existing_relation) {
      full_table_type->AddColumn(
          "hostname", ValueType::Create(types::DataType::STRING, types::SemanticType::ST_NONE));
      column_indices.push_back(table_column_count);  // hostname is after all table columns

      full_table_type->AddColumn("event_time", ValueType::Create(types::DataType::TIME64NS,
                                                                 types::SemanticType::ST_TIME_NS));
      column_indices.push_back(table_column_count + 1);  // event_time is after hostname
    }

    SetColumnIndexMap(column_indices);
    return SetResolvedType(full_table_type);
  }

  std::vector<int64_t> column_indices;
  auto new_table = TableType::Create();

  // Calculate the index offset for ClickHouse-added columns (after all table columns)
  int64_t table_column_count = static_cast<int64_t>(table_relation.NumColumns());
  auto next_count = 0;

  for (const auto& col_name : column_names_) {
    // Handle special ClickHouse-added columns that don't exist in the source table
    if (existing_relation && col_name == "hostname") {
      new_table->AddColumn(
          col_name, ValueType::Create(types::DataType::STRING, types::SemanticType::ST_NONE));
      // hostname is added by ClickHouse after all table columns
      column_indices.push_back(table_column_count + (next_count++));
      continue;
    }
    if (existing_relation && col_name == "event_time") {
      new_table->AddColumn(
          col_name, ValueType::Create(types::DataType::TIME64NS, types::SemanticType::ST_TIME_NS));
      // event_time is added by ClickHouse after hostname
      column_indices.push_back(table_column_count + (next_count++));
      continue;
    }

    PX_ASSIGN_OR_RETURN(auto col_type, full_table_type->GetColumnType(col_name));
    new_table->AddColumn(col_name, col_type);
    column_indices.push_back(table_relation.GetColumnIndex(col_name));
  }

  SetColumnIndexMap(column_indices);
  return SetResolvedType(new_table);
}

}  // namespace planner
}  // namespace carnot
}  // namespace px
