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

#include "src/carnot/exec/clickhouse_source_node.h"

#include <arrow/array.h>
#include <arrow/builder.h>
#include <clickhouse/columns/lowcardinality.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/strings/numbers.h>
#include <absl/strings/str_join.h>
#include <absl/strings/substitute.h>
#include <sole.hpp>

#include "src/carnot/plan/clickhouse_dsn.h"
#include "src/carnot/planpb/plan.pb.h"
#include "src/common/base/base.h"
#include "src/shared/types/arrow_adapter.h"
#include "src/shared/types/types.h"

DEFINE_string(clickhouse_dsn, gflags::StringFromEnv("PL_CLICKHOUSE_DSN", ""),
              "Authoritative ClickHouse DSN for ClickHouseSourceNode connections. "
              "Format: [clickhouse://][user[:password]@]host[:port][/database].");
DEFINE_string(clickhouse_everyday_dsn, gflags::StringFromEnv("PL_CLICKHOUSE_EVERYDAY_DSN", ""),
              "Optional ClickHouse DSN for redacted/everyday queries. "
              "Format: [clickhouse://][user[:password]@]host[:port][/database].");
DEFINE_bool(allow_unrestricted_clickhouse_dsn,
            gflags::BoolFromEnv("PL_ALLOW_UNRESTRICTED_CLICKHOUSE_DSN", false),
            "If true, allows ClickHouseSourceNode to use plan-supplied DSN parameters when "
            "neither PL_CLICKHOUSE_DSN nor PL_CLICKHOUSE_EVERYDAY_DSN is configured.");
DEFINE_int64(clickhouse_max_rows_per_query,
             gflags::Int64FromEnv("PL_CLICKHOUSE_MAX_ROWS_PER_QUERY", 25000),
             "Maximum number of rows read per ClickHouse source execution; 0 disables the cap.");

namespace px {
namespace carnot {
namespace exec {

Status ClickHouseSourceNode::ResolveAndValidateConnectionConfig(
    const plan::ClickHouseSourceOperator& plan_node) {
  const bool has_primary = !FLAGS_clickhouse_dsn.empty();
  const bool has_everyday = !FLAGS_clickhouse_everyday_dsn.empty();

  if (!has_primary && !has_everyday) {
    if (!FLAGS_allow_unrestricted_clickhouse_dsn) {
      LOG_FIRST_N(WARNING, 5) << "ClickHouseSourceNode rejected query: missing required "
                                 "environment variable PL_CLICKHOUSE_DSN (or "
                                 "PL_CLICKHOUSE_EVERYDAY_DSN)";
      return error::PermissionDenied(
          "ClickHouseSourceNode rejected query: missing required environment variable "
          "PL_CLICKHOUSE_DSN (or PL_CLICKHOUSE_EVERYDAY_DSN)");
    }
    host_ = plan_node.host();
    port_ = plan_node.port();
    username_ = plan_node.username();
    password_ = plan_node.password();
    database_ = plan_node.database();
    insecure_ = plan_node.insecure();
    return Status::OK();
  }

  std::optional<plan::ParsedClickHouseDSN> primary_dsn;
  if (has_primary) {
    PX_ASSIGN_OR_RETURN(primary_dsn, plan::ParseClickHouseDSN(FLAGS_clickhouse_dsn));
  }
  std::optional<plan::ParsedClickHouseDSN> everyday_dsn;
  if (has_everyday) {
    PX_ASSIGN_OR_RETURN(everyday_dsn, plan::ParseClickHouseDSN(FLAGS_clickhouse_everyday_dsn));
  }

  const std::string& plan_host = plan_node.host();
  const int plan_port = plan_node.port();
  const std::string& plan_user = plan_node.username();
  const std::string& plan_pass = plan_node.password();

  auto matches_endpoint = [&](const plan::ParsedClickHouseDSN& d) {
    return plan_host == d.host && plan_port == d.port;
  };
  auto matches_primary_auth = [&](const plan::ParsedClickHouseDSN& d) {
    return matches_endpoint(d) && plan_user == d.username && plan_pass == d.password;
  };

  auto apply_dsn = [&](const plan::ParsedClickHouseDSN& selected_dsn) {
    host_ = selected_dsn.host;
    port_ = selected_dsn.port;
    username_ = selected_dsn.username;
    password_ = selected_dsn.password;
    database_ = !plan_node.database().empty() ? plan_node.database() : selected_dsn.database;
    insecure_ = selected_dsn.has_explicit_insecure ? selected_dsn.insecure : false;
  };

  if (primary_dsn.has_value() && everyday_dsn.has_value()) {
    if (matches_primary_auth(*primary_dsn)) {
      apply_dsn(*primary_dsn);
      return Status::OK();
    }
    if (matches_endpoint(*everyday_dsn)) {
      apply_dsn(*everyday_dsn);
      return Status::OK();
    }
    return error::PermissionDenied("ClickHouse endpoint override is not permitted");
  }

  if (everyday_dsn.has_value()) {
    if (!matches_endpoint(*everyday_dsn)) {
      return error::PermissionDenied("ClickHouse endpoint override is not permitted");
    }
    apply_dsn(*everyday_dsn);
    return Status::OK();
  }

  if (primary_dsn.has_value()) {
    if (!matches_endpoint(*primary_dsn)) {
      return error::PermissionDenied("ClickHouse endpoint override is not permitted");
    }
    apply_dsn(*primary_dsn);
    return Status::OK();
  }

  return error::PermissionDenied("ClickHouse endpoint override is not permitted");
}

std::string ClickHouseSourceNode::DebugStringImpl() {
  return absl::Substitute("Exec::ClickHouseSourceNode: <query: $0, output: $1>", base_query_,
                          output_descriptor_->DebugString());
}

Status ClickHouseSourceNode::InitImpl(const plan::Operator& plan_node) {
  CHECK(plan_node.op_type() == planpb::OperatorType::CLICKHOUSE_SOURCE_OPERATOR);
  const auto* source_plan_node = static_cast<const plan::ClickHouseSourceOperator*>(&plan_node);

  // Copy the plan node to local object
  plan_node_ = std::make_unique<plan::ClickHouseSourceOperator>(*source_plan_node);

  // Validate and resolve connection parameters against server-configured DSN flags.
  PX_RETURN_IF_ERROR(ResolveAndValidateConnectionConfig(*plan_node_));

  base_query_ = plan_node_->query();
  batch_size_ = plan_node_->batch_size();
  streaming_ = plan_node_->streaming();

  // Initialize cursor state
  effective_row_cap_ = 0;
  rows_emitted_ = 0;
  has_more_data_ = true;
  truncated_ = false;
  current_block_index_ = 0;
  current_block_row_offset_ = 0;

  // Extract time filtering parameters from plan node
  timestamp_column_ = plan_node_->timestamp_column();
  partition_column_ = plan_node_->partition_column();

  // Convert start/end times from nanoseconds to seconds for ClickHouse DateTime
  if (plan_node_->start_time() > 0) {
    start_time_ = plan_node_->start_time() / 1000000000LL;  // Convert ns to seconds
  }
  if (plan_node_->end_time() > 0) {
    end_time_ = plan_node_->end_time() / 1000000000LL;  // Convert ns to seconds
  }

  return Status::OK();
}

Status ClickHouseSourceNode::PrepareImpl(ExecState*) { return Status::OK(); }

Status ClickHouseSourceNode::OpenImpl(ExecState*) {
  // Create ClickHouse client
  clickhouse::ClientOptions options;
  options.SetHost(host_);
  options.SetPort(port_);
  options.SetUser(username_);
  options.SetPassword(password_);
  options.SetDefaultDatabase(database_);
  PX_RETURN_IF_ERROR(clickhouse_tls::Configure(insecure_, &options, &ssl_ctx_));

  try {
    client_ = std::make_unique<clickhouse::Client>(options);
  } catch (const std::exception& e) {
    return error::Internal("Failed to create ClickHouse client: $0", e.what());
  }

  return Status::OK();
}

Status ClickHouseSourceNode::CloseImpl(ExecState*) {
  client_.reset();
  current_batch_blocks_.clear();

  // Reset cursor state
  effective_row_cap_ = 0;
  rows_emitted_ = 0;
  current_block_index_ = 0;
  current_block_row_offset_ = 0;
  has_more_data_ = true;
  truncated_ = false;

  return Status::OK();
}

StatusOr<types::DataType> ClickHouseSourceNode::ClickHouseTypeToPixieType(
    const clickhouse::TypeRef& ch_type) {
  const auto& type_name = ch_type->GetName();

  // Integer types - Pixie only supports INT64
  if (type_name == "UInt8" || type_name == "UInt16" || type_name == "UInt32" ||
      type_name == "UInt64" || type_name == "Int8" || type_name == "Int16" ||
      type_name == "Int32" || type_name == "Int64") {
    return types::DataType::INT64;
  }

  // UInt128
  if (type_name == "UInt128") {
    return types::DataType::UINT128;
  }

  // Floating point types - Pixie only supports FLOAT64
  if (type_name == "Float32" || type_name == "Float64") {
    return types::DataType::FLOAT64;
  }

  // String types
  if (type_name == "String" || type_name == "FixedString" || type_name.find("FixedString(") == 0 ||
      type_name == "LowCardinality(String)" || type_name.find("LowCardinality(FixedString") == 0) {
    return types::DataType::STRING;
  }

  // Date/time types
  if (type_name == "DateTime" || type_name.find("DateTime64") == 0) {
    return types::DataType::TIME64NS;
  }

  // Boolean
  if (type_name == "Bool") {
    return types::DataType::BOOLEAN;
  }

  return error::InvalidArgument("Unsupported ClickHouse type: $0", type_name);
}

StatusOr<std::unique_ptr<RowBatch>> ClickHouseSourceNode::ConvertClickHouseBlockToRowBatch(
    const clickhouse::Block& block, size_t row_offset, size_t row_count) {
  auto num_rows = row_count;
  auto num_cols = block.GetColumnCount();
  if (output_descriptor_ == nullptr || num_cols != output_descriptor_->size()) {
    return error::Internal(
        "ClickHouse block column count ($0) does not match expected output schema ($1)", num_cols,
        output_descriptor_ == nullptr ? 0U : output_descriptor_->size());
  }
  if (row_offset > block.GetRowCount() || row_count > block.GetRowCount() - row_offset) {
    return error::Internal("ClickHouse block slice [$0, $1) exceeds block row count ($2)",
                           row_offset, row_offset + row_count, block.GetRowCount());
  }

  // Create output row descriptor if this is the first block
  if (current_block_index_ == 0) {
    std::vector<types::DataType> col_types;
    for (size_t i = 0; i < num_cols; ++i) {
      PX_ASSIGN_OR_RETURN(auto pixie_type, ClickHouseTypeToPixieType(block[i]->Type()));
      col_types.push_back(pixie_type);
    }
    // Note: In a real implementation, we would get column names from the plan
    // or from ClickHouse metadata
  }

  auto row_batch = std::make_unique<RowBatch>(*output_descriptor_, num_rows);

  // Convert each column
  for (size_t col_idx = 0; col_idx < num_cols; ++col_idx) {
    const auto& ch_column = block[col_idx];
    const auto& type_name = ch_column->Type()->GetName();

    // Check what the expected output type is for this column
    auto expected_type = output_descriptor_->type(col_idx);

    // For now, implement conversion for common types
    // This is where column type inference happens

    // Special case: String / LowCardinality(String) in ClickHouse that maps to UINT128 in Pixie
    // (accepts both "high:low" and canonical UUID strings such as "00000004-0000-330e-0000-...").
    if ((type_name == "String" || type_name == "LowCardinality(String)" ||
         type_name == "FixedString" || type_name.find("FixedString(") == 0) &&
        expected_type == types::DataType::UINT128) {
      auto builder =
          types::MakeArrowBuilder(types::DataType::UINT128, arrow::default_memory_pool());
      PX_RETURN_IF_ERROR(builder->Reserve(num_rows));

      auto parse_uint128 = [](std::string_view raw) -> StatusOr<absl::uint128> {
        // Trim trailing NULs from FixedString columns.
        while (!raw.empty() && raw.back() == '\0') {
          raw.remove_suffix(1);
        }
        if (raw.empty() || raw == "00000000-0000-0000-0000-000000000000") {
          return absl::MakeUint128(0, 0);
        }
        size_t colon_pos = raw.find(':');
        if (colon_pos != std::string_view::npos) {
          uint64_t high = 0;
          uint64_t low = 0;
          if (!absl::SimpleAtoi(raw.substr(0, colon_pos), &high) ||
              !absl::SimpleAtoi(raw.substr(colon_pos + 1), &low)) {
            return error::InvalidArgument(
                "Invalid UINT128 string format: $0 (expected high:low or UUID)", raw);
          }
          return absl::MakeUint128(high, low);
        }
        if (raw.size() == 36 && raw[8] == '-' && raw[13] == '-' && raw[18] == '-' &&
            raw[23] == '-') {
          sole::uuid u = sole::rebuild(std::string(raw));
          if (u.ab != 0 || u.cd != 0) {
            return absl::MakeUint128(u.ab, u.cd);
          }
        }
        return error::InvalidArgument(
            "Invalid UINT128 string format: $0 (expected high:low or UUID)", raw);
      };

      for (size_t i = 0; i < num_rows; ++i) {
        const size_t row_idx = row_offset + i;
        std::string_view raw;
        if (type_name == "String") {
          auto str_col = ch_column->As<clickhouse::ColumnString>();
          if (str_col == nullptr) {
            return error::InvalidArgument("Expected ColumnString for type: $0", type_name);
          }
          raw = str_col->At(row_idx);
        } else if (type_name == "LowCardinality(String)") {
          auto lc_col = ch_column->As<clickhouse::ColumnLowCardinality>();
          if (lc_col == nullptr) {
            return error::InvalidArgument("Expected ColumnLowCardinality for type: $0", type_name);
          }
          raw = lc_col->GetItem(row_idx).get<std::string_view>();
        } else {
          auto fs_col = ch_column->As<clickhouse::ColumnFixedString>();
          if (fs_col == nullptr) {
            return error::InvalidArgument("Expected ColumnFixedString for type: $0", type_name);
          }
          raw = fs_col->At(row_idx);
        }
        PX_ASSIGN_OR_RETURN(absl::uint128 uint128_val, parse_uint128(raw));
        PX_RETURN_IF_ERROR(
            table_store::schema::CopyValue<types::DataType::UINT128>(builder.get(), uint128_val));
      }

      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder->Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));

      continue;
    }

    // Integer types - all map to INT64 in Pixie

    // TODO(ddelnano): UInt8 is a special case since it can map to Pixie's boolean type.
    // Figure out how to handle that properly
    if (type_name == "UInt8") {
      auto typed_col = ch_column->As<clickhouse::ColumnUInt8>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnUInt8 for type: $0", type_name);
      }
      if (expected_type == types::DataType::BOOLEAN) {
        arrow::BooleanBuilder builder;
        PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
        for (size_t i = 0; i < num_rows; ++i) {
          builder.UnsafeAppend(typed_col->At(row_offset + i) != 0);
        }
        std::shared_ptr<arrow::Array> array;
        PX_RETURN_IF_ERROR(builder.Finish(&array));
        PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
      } else {
        arrow::Int64Builder builder;
        PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
        for (size_t i = 0; i < num_rows; ++i) {
          builder.UnsafeAppend(static_cast<int64_t>(typed_col->At(row_offset + i)));
        }
        std::shared_ptr<arrow::Array> array;
        PX_RETURN_IF_ERROR(builder.Finish(&array));
        PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
      }
    } else if (type_name == "UInt16") {
      auto typed_col = ch_column->As<clickhouse::ColumnUInt16>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnUInt16 for type: $0", type_name);
      }
      arrow::Int64Builder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(static_cast<int64_t>(typed_col->At(row_offset + i)));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "UInt32") {
      auto typed_col = ch_column->As<clickhouse::ColumnUInt32>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnUInt32 for type: $0", type_name);
      }
      arrow::Int64Builder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(static_cast<int64_t>(typed_col->At(row_offset + i)));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "UInt64") {
      auto typed_col = ch_column->As<clickhouse::ColumnUInt64>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnUInt64 for type: $0", type_name);
      }
      arrow::Int64Builder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(static_cast<int64_t>(typed_col->At(row_offset + i)));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "Int8") {
      auto typed_col = ch_column->As<clickhouse::ColumnInt8>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnInt8 for type: $0", type_name);
      }
      arrow::Int64Builder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(static_cast<int64_t>(typed_col->At(row_offset + i)));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "Int16") {
      auto typed_col = ch_column->As<clickhouse::ColumnInt16>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnInt16 for type: $0", type_name);
      }
      arrow::Int64Builder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(static_cast<int64_t>(typed_col->At(row_offset + i)));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "Int32") {
      auto typed_col = ch_column->As<clickhouse::ColumnInt32>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnInt32 for type: $0", type_name);
      }
      arrow::Int64Builder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(static_cast<int64_t>(typed_col->At(row_offset + i)));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "Int64") {
      auto typed_col = ch_column->As<clickhouse::ColumnInt64>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnInt64 for type: $0", type_name);
      }
      arrow::Int64Builder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(typed_col->At(row_offset + i));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "String") {
      auto typed_col = ch_column->As<clickhouse::ColumnString>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnString for type: $0", type_name);
      }
      arrow::StringBuilder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));

      for (size_t i = 0; i < num_rows; ++i) {
        // Convert string_view to string
        std::string value(typed_col->At(row_offset + i));
        PX_RETURN_IF_ERROR(builder.Append(value));
      }

      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));

    } else if (type_name == "FixedString" || type_name.find("FixedString(") == 0) {
      auto typed_col = ch_column->As<clickhouse::ColumnFixedString>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnFixedString for type: $0", type_name);
      }
      arrow::StringBuilder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));

      for (size_t i = 0; i < num_rows; ++i) {
        std::string value(typed_col->At(row_offset + i));
        PX_RETURN_IF_ERROR(builder.Append(value));
      }

      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));

    } else if (type_name == "LowCardinality(String)" ||
               type_name.find("LowCardinality(FixedString") == 0) {
      auto typed_col = ch_column->As<clickhouse::ColumnLowCardinality>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnLowCardinality for type: $0", type_name);
      }
      arrow::StringBuilder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        std::string value(typed_col->GetItem(row_offset + i).get<std::string_view>());
        PX_RETURN_IF_ERROR(builder.Append(value));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));

    } else if (type_name == "Float32") {
      auto typed_col = ch_column->As<clickhouse::ColumnFloat32>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnFloat32 for type: $0", type_name);
      }
      arrow::DoubleBuilder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(static_cast<double>(typed_col->At(row_offset + i)));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "Float64") {
      auto typed_col = ch_column->As<clickhouse::ColumnFloat64>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnFloat64 for type: $0", type_name);
      }
      arrow::DoubleBuilder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(typed_col->At(row_offset + i));
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "Bool") {
      auto typed_col = ch_column->As<clickhouse::ColumnUInt8>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnUInt8 for type: $0", type_name);
      }
      arrow::BooleanBuilder builder;
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));
      for (size_t i = 0; i < num_rows; ++i) {
        builder.UnsafeAppend(typed_col->At(row_offset + i) != 0);
      }
      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));
    } else if (type_name == "DateTime") {
      auto typed_col = ch_column->As<clickhouse::ColumnDateTime>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnDateTime for type: $0", type_name);
      }
      arrow::Time64Builder builder(arrow::time64(arrow::TimeUnit::NANO),
                                   arrow::default_memory_pool());
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));

      for (size_t i = 0; i < num_rows; ++i) {
        // Convert DateTime (seconds since epoch) to nanoseconds
        int64_t ns = static_cast<int64_t>(typed_col->At(row_offset + i)) * 1000000000LL;
        builder.UnsafeAppend(ns);
      }

      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));

    } else if (type_name.find("DateTime64") == 0) {
      auto typed_col = ch_column->As<clickhouse::ColumnDateTime64>();
      if (typed_col == nullptr) {
        return error::InvalidArgument("Expected ColumnDateTime64 for type: $0", type_name);
      }
      arrow::Time64Builder builder(arrow::time64(arrow::TimeUnit::NANO),
                                   arrow::default_memory_pool());
      PX_RETURN_IF_ERROR(builder.Reserve(num_rows));

      // Extract precision from type name (e.g., "DateTime64(9)" or "DateTime64(9, 'UTC')" -> 9)
      size_t precision = 3;  // default to milliseconds
      size_t start = type_name.find('(');
      if (start != std::string::npos) {
        size_t end = type_name.find_first_of(",)", start + 1);
        if (end != std::string::npos) {
          size_t parsed_prec = 0;
          if (absl::SimpleAtoi(std::string_view(type_name).substr(start + 1, end - start - 1),
                               &parsed_prec)) {
            precision = parsed_prec;
          }
        }
      }
      int64_t multiplier = 1;
      int64_t divisor = 1;
      if (precision < 9) {
        for (size_t p = precision; p < 9; ++p) {
          multiplier *= 10;
        }
      } else if (precision > 9) {
        for (size_t p = 9; p < precision; ++p) {
          divisor *= 10;
        }
      }

      for (size_t i = 0; i < num_rows; ++i) {
        int64_t value = typed_col->At(row_offset + i);
        int64_t ns = value;
        if (precision < 9) {
          ns = value * multiplier;
        } else if (precision > 9) {
          ns = value / divisor;
        }
        builder.UnsafeAppend(ns);
      }

      std::shared_ptr<arrow::Array> array;
      PX_RETURN_IF_ERROR(builder.Finish(&array));
      PX_RETURN_IF_ERROR(row_batch->AddColumn(array));

    } else {
      return error::InvalidArgument("Unsupported ClickHouse type for conversion: $0", type_name);
    }
  }

  // Set end-of-window and end-of-stream flags
  // Don't set them here - they should be set in GenerateNextImpl
  row_batch->set_eow(false);
  row_batch->set_eos(false);

  return row_batch;
}

namespace {

// The rows of a node carry its Kubernetes node name. PL_NODE_NAME holds that name on an agent
// whose manifest sets it from spec.nodeName. Without it the machine's hostname is used.
std::string PartitionValue() {
  const char* node_name = std::getenv("PL_NODE_NAME");
  if (node_name != nullptr && node_name[0] != '\0') {
    const std::string name(node_name);
    const bool plain = std::all_of(name.begin(), name.end(), [](unsigned char c) {
      return std::isalnum(c) || c == '-' || c == '.' || c == '_';
    });
    if (plain) {
      return name;
    }
  }
  char hostname[256] = {};
  gethostname(hostname, sizeof(hostname) - 1);
  return hostname;
}

}  // namespace

size_t FindTopLevelSQLKeyword(std::string_view sql, std::string_view lower_keyword) {
  bool in_single_quote = false;
  bool in_backtick = false;
  int paren_depth = 0;

  for (size_t i = 0; i < sql.size(); ++i) {
    const char c = sql[i];
    if (in_single_quote) {
      if (c == '\\') {
        ++i;
        continue;
      }
      if (c == '\'') {
        if (i + 1 < sql.size() && sql[i + 1] == '\'') {
          ++i;
          continue;
        }
        in_single_quote = false;
      }
      continue;
    }
    if (in_backtick) {
      if (c == '`') {
        if (i + 1 < sql.size() && sql[i + 1] == '`') {
          ++i;
          continue;
        }
        in_backtick = false;
      }
      continue;
    }
    if (c == '\'') {
      in_single_quote = true;
      continue;
    }
    if (c == '`') {
      in_backtick = true;
      continue;
    }
    if (c == '(') {
      ++paren_depth;
      continue;
    }
    if (c == ')') {
      if (paren_depth > 0) {
        --paren_depth;
      }
      continue;
    }
    if (paren_depth == 0 && i + lower_keyword.size() <= sql.size()) {
      bool match = true;
      for (size_t k = 0; k < lower_keyword.size(); ++k) {
        if (std::tolower(static_cast<unsigned char>(sql[i + k])) !=
            static_cast<unsigned char>(lower_keyword[k])) {
          match = false;
          break;
        }
      }
      if (match) {
        return i;
      }
    }
  }
  return std::string::npos;
}

namespace {

bool FindSimpleTopLevelLimitSpan(std::string_view query, size_t* num_start_out, size_t* num_end_out,
                                 int64_t* value_out) {
  constexpr std::string_view kLimitKw = " limit ";
  const size_t limit_pos = FindTopLevelSQLKeyword(query, kLimitKw);
  if (limit_pos == std::string::npos) {
    return false;
  }
  size_t num_start = limit_pos + kLimitKw.size();
  while (num_start < query.size() && std::isspace(static_cast<unsigned char>(query[num_start]))) {
    ++num_start;
  }
  size_t num_end = num_start;
  while (num_end < query.size() && std::isdigit(static_cast<unsigned char>(query[num_end]))) {
    ++num_end;
  }
  if (num_end == num_start) {
    return false;
  }
  if (num_end < query.size()) {
    const unsigned char next = static_cast<unsigned char>(query[num_end]);
    if (!std::isspace(next) && next != ';') {
      return false;
    }
  }
  int64_t parsed = 0;
  if (!absl::SimpleAtoi(query.substr(num_start, num_end - num_start), &parsed)) {
    return false;
  }
  if (num_start_out != nullptr) *num_start_out = num_start;
  if (num_end_out != nullptr) *num_end_out = num_end;
  if (value_out != nullptr) *value_out = parsed;
  return true;
}

}  // namespace

std::optional<int64_t> ParseExplicitTopLevelLimit(std::string_view query) {
  int64_t parsed = 0;
  if (FindSimpleTopLevelLimitSpan(query, nullptr, nullptr, &parsed)) {
    return parsed;
  }
  return std::nullopt;
}

std::string ApplyClickHouseRowCap(std::string_view raw_query, std::string_view timestamp_column,
                                  int64_t max_rows) {
  std::string query(raw_query);
  constexpr std::string_view kLimitKw = " limit ";
  const size_t limit_pos = FindTopLevelSQLKeyword(query, kLimitKw);

  auto append_default_order_by = [&]() {
    if (FindTopLevelSQLKeyword(query, " order by ") == std::string::npos) {
      if (!timestamp_column.empty()) {
        query += absl::Substitute(" ORDER BY $0 DESC", timestamp_column);
      } else {
        query += " ORDER BY 1 DESC";
      }
    }
  };

  if (limit_pos == std::string::npos) {
    append_default_order_by();
    if (max_rows <= 0) {
      return query;
    }
    const int64_t fetch_limit =
        (max_rows < std::numeric_limits<int64_t>::max()) ? (max_rows + 1) : max_rows;
    query += absl::Substitute(" LIMIT $0", fetch_limit);
    return query;
  }

  // Query already has a top-level LIMIT. Always fetch effective_cap + 1 so truncation is detected
  // even when an explicit LIMIT is <= max_rows.
  size_t num_start = 0;
  size_t num_end = 0;
  int64_t explicit_limit = 0;
  if (FindSimpleTopLevelLimitSpan(query, &num_start, &num_end, &explicit_limit)) {
    const int64_t effective_cap =
        (max_rows > 0) ? std::min(explicit_limit, max_rows) : explicit_limit;
    const int64_t fetch_limit =
        (effective_cap < std::numeric_limits<int64_t>::max()) ? (effective_cap + 1) : effective_cap;
    query.replace(num_start, num_end - num_start, std::to_string(fetch_limit));
    return query;
  }

  if (max_rows <= 0) {
    return query;
  }

  // Non-simple LIMIT (e.g. LIMIT offset, count or LIMIT ... BY ...): wrap to enforce the cap.
  const int64_t fetch_limit =
      (max_rows < std::numeric_limits<int64_t>::max()) ? (max_rows + 1) : max_rows;
  std::string_view trimmed(query);
  while (!trimmed.empty() &&
         (std::isspace(static_cast<unsigned char>(trimmed.back())) || trimmed.back() == ';')) {
    trimmed.remove_suffix(1);
  }
  return absl::Substitute("SELECT * FROM ($0) LIMIT $1", trimmed, fetch_limit);
}

bool ShouldBufferClickHouseBlock(size_t rows_received, size_t block_rows, int64_t max_rows,
                                 bool* truncated) {
  if (block_rows == 0) {
    return false;
  }
  if (max_rows <= 0) {
    return true;
  }
  const size_t max_rows_u = static_cast<size_t>(max_rows);
  if (rows_received >= max_rows_u) {
    *truncated = true;
    return false;
  }
  if (block_rows > max_rows_u - rows_received) {
    *truncated = true;
  }
  return true;
}

std::string ClickHouseSourceNode::BuildQuery() {
  std::string query = base_query_;
  std::vector<std::string> conditions;

  // Add time filtering if start/end times are specified and timestamp column is set
  if (!timestamp_column_.empty()) {
    if (start_time_.has_value()) {
      conditions.push_back(absl::Substitute("$0 >= $1", timestamp_column_, start_time_.value()));
    }
    if (end_time_.has_value()) {
      conditions.push_back(absl::Substitute("$0 <= $1", timestamp_column_, end_time_.value()));
    }
  }

  // Add partition column filtering if specified
  if (!partition_column_.empty()) {
    conditions.push_back(absl::Substitute("$0 = '$1'", partition_column_, PartitionValue()));
  }

  size_t where_pos = FindTopLevelSQLKeyword(query, " where ");
  size_t order_by_pos = FindTopLevelSQLKeyword(query, " order by ");
  size_t limit_pos = FindTopLevelSQLKeyword(query, " limit ");

  // Determine insertion point for conditions
  if (!conditions.empty()) {
    std::string conditions_clause = absl::StrJoin(conditions, " AND ");

    if (where_pos != std::string::npos) {
      // Query already has WHERE clause
      size_t insert_pos = std::string::npos;

      // Find where to insert the additional conditions
      if (order_by_pos != std::string::npos && order_by_pos > where_pos) {
        insert_pos = order_by_pos;
      } else if (limit_pos != std::string::npos && limit_pos > where_pos) {
        insert_pos = limit_pos;
      } else {
        insert_pos = query.length();
      }

      query.insert(insert_pos, " AND " + conditions_clause);
    } else {
      // No WHERE clause, need to add one
      size_t insert_pos = std::string::npos;

      if (order_by_pos != std::string::npos) {
        insert_pos = order_by_pos;
      } else if (limit_pos != std::string::npos) {
        insert_pos = limit_pos;
      } else {
        insert_pos = query.length();
      }

      query.insert(insert_pos, " WHERE " + conditions_clause);
    }
  }

  return ApplyClickHouseRowCap(query, timestamp_column_, FLAGS_clickhouse_max_rows_per_query);
}

void ClickHouseSourceNode::RunSelectQuery(
    const std::string& query, const std::function<void(const clickhouse::Block&)>& on_block) {
  if (!client_) {
    throw std::runtime_error("ClickHouse client is not initialized");
  }
  client_->Select(query, on_block);
}

Status ClickHouseSourceNode::ExecuteBatchQuery() {
  // Clear previous batch results
  current_batch_blocks_.clear();
  current_block_index_ = 0;
  current_block_row_offset_ = 0;

  if (!has_more_data_) {
    return Status::OK();
  }

  std::string query = BuildQuery();
  VLOG(1) << "Executing ClickHouse query: " << query;

  const int64_t max_rows = FLAGS_clickhouse_max_rows_per_query;
  const std::optional<int64_t> explicit_limit = ParseExplicitTopLevelLimit(base_query_);
  if (explicit_limit.has_value() && max_rows > 0) {
    effective_row_cap_ = std::min(*explicit_limit, max_rows);
  } else if (explicit_limit.has_value()) {
    effective_row_cap_ = *explicit_limit;
  } else if (max_rows > 0) {
    effective_row_cap_ = max_rows;
  } else {
    effective_row_cap_ = 0;
  }

  auto reset_on_error = [this]() {
    current_batch_blocks_.clear();
    current_block_index_ = 0;
    current_block_row_offset_ = 0;
    has_more_data_ = false;
    client_.reset();
  };

  try {
    size_t rows_received = 0;
    RunSelectQuery(query, [this, &rows_received](const clickhouse::Block& block) {
      const size_t block_rows = block.GetRowCount();
      if (!ShouldBufferClickHouseBlock(rows_received, block_rows, effective_row_cap_,
                                       &truncated_)) {
        return;
      }
      VLOG(1) << "Received block with " << block_rows << " rows";
      current_batch_blocks_.push_back(block);
      rows_received += block_rows;
    });

    VLOG(1) << "Total rows received: " << rows_received << ", truncated: " << truncated_;
    has_more_data_ = false;
  } catch (const std::exception& e) {
    reset_on_error();
    return error::Internal("Failed to execute ClickHouse batch query: $0", e.what());
  } catch (...) {
    reset_on_error();
    return error::Internal("Failed to execute ClickHouse batch query: unknown exception");
  }

  return Status::OK();
}

Status ClickHouseSourceNode::GenerateNextImpl(ExecState* exec_state) {
  // If we need to fetch more data
  if (current_block_index_ >= current_batch_blocks_.size()) {
    current_block_index_ = 0;
    current_block_row_offset_ = 0;
    current_batch_blocks_.clear();

    if (!has_more_data_) {
      // No more data available - send empty batch with eos=true
      PX_ASSIGN_OR_RETURN(auto empty_batch,
                          RowBatch::WithZeroRows(*output_descriptor_, true, true));
      empty_batch->set_truncated(truncated_);
      PX_RETURN_IF_ERROR(SendRowBatchToChildren(exec_state, *empty_batch));
      return Status::OK();
    }

    // Fetch results from ClickHouse in a single bounded query.
    PX_RETURN_IF_ERROR(ExecuteBatchQuery());

    // If still no blocks after fetching, we're done
    if (current_batch_blocks_.empty()) {
      PX_ASSIGN_OR_RETURN(auto empty_batch,
                          RowBatch::WithZeroRows(*output_descriptor_, true, true));
      empty_batch->set_truncated(truncated_);
      PX_RETURN_IF_ERROR(SendRowBatchToChildren(exec_state, *empty_batch));
      return Status::OK();
    }
  }

  const auto& block = current_batch_blocks_[current_block_index_];
  const size_t block_rows = block.GetRowCount();
  const size_t remaining_in_block = block_rows - current_block_row_offset_;

  size_t emit_rows = remaining_in_block;
  if (batch_size_ > 0 && emit_rows > batch_size_) {
    emit_rows = batch_size_;
  }
  if (effective_row_cap_ > 0) {
    const size_t cap_u = static_cast<size_t>(effective_row_cap_);
    const size_t remaining_cap = (rows_emitted_ < cap_u) ? (cap_u - rows_emitted_) : 0;
    if (emit_rows > remaining_cap) {
      emit_rows = remaining_cap;
    }
  }

  const size_t row_offset = current_block_row_offset_;
  // Convert the block slice before releasing `current_batch_blocks_` on row-cap completion.
  PX_ASSIGN_OR_RETURN(auto row_batch,
                      ConvertClickHouseBlockToRowBatch(block, row_offset, emit_rows));

  current_block_row_offset_ += emit_rows;
  rows_emitted_ += emit_rows;

  if (current_block_row_offset_ >= block_rows) {
    ++current_block_index_;
    current_block_row_offset_ = 0;
  }

  const bool hit_row_cap =
      (effective_row_cap_ > 0) && (rows_emitted_ >= static_cast<size_t>(effective_row_cap_));
  if (hit_row_cap) {
    current_batch_blocks_.clear();
    current_block_index_ = 0;
    current_block_row_offset_ = 0;
    has_more_data_ = false;
  }

  const bool is_last_batch =
      hit_row_cap || ((current_block_index_ >= current_batch_blocks_.size()) && !has_more_data_);
  row_batch->set_eow(is_last_batch);
  row_batch->set_eos(is_last_batch);
  row_batch->set_truncated(is_last_batch && truncated_);

  rows_processed_ += row_batch->num_rows();
  bytes_processed_ += row_batch->NumBytes();

  if (current_block_index_ >= current_batch_blocks_.size()) {
    current_batch_blocks_.clear();
    current_block_index_ = 0;
    current_block_row_offset_ = 0;
  }

  return SendRowBatchToChildren(exec_state, *row_batch);
}

bool ClickHouseSourceNode::NextBatchReady() {
  // Ready if downstream has not terminated the source and blocks or pages remain.
  return HasBatchesRemaining() &&
         ((current_block_index_ < current_batch_blocks_.size()) || has_more_data_);
}

}  // namespace exec
}  // namespace carnot
}  // namespace px
