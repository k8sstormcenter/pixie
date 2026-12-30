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

#include <clickhouse/client.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "src/carnot/clickhouse/tls.h"
#include "src/carnot/exec/exec_node.h"
#include "src/carnot/exec/exec_state.h"
#include "src/carnot/plan/operators.h"
#include "src/common/base/base.h"
#include "src/common/base/status.h"
#include "src/shared/types/types.h"
#include "src/table_store/schema/row_batch.h"

namespace px {
namespace carnot {
namespace exec {

using table_store::schema::RowBatch;
using table_store::schema::RowDescriptor;

// Case-insensitive search for `lower_keyword` (e.g. " where ", " order by ", " limit ") outside
// single-quoted string literals, backtick-quoted identifiers, and parenthesized subexpressions.
size_t FindTopLevelSQLKeyword(std::string_view sql, std::string_view lower_keyword);

// Apply a single-query row cap to a ClickHouse SELECT statement without OFFSET pagination.
// Adds `ORDER BY <timestamp_column> DESC` (or `ORDER BY 1 DESC`) when no top-level ORDER BY is
// present, and always fetches at most `effective_cap + 1` rows whenever an explicit top-level
// LIMIT or `max_rows > 0` applies so callers can detect truncation.
std::string ApplyClickHouseRowCap(std::string_view query, std::string_view timestamp_column,
                                  int64_t max_rows);

// Parse a simple non-negative integer top-level LIMIT literal if present.
std::optional<int64_t> ParseExplicitTopLevelLimit(std::string_view query);

// Decide whether an incoming block should be buffered under `max_rows`, setting `*truncated` to
// true once more than `max_rows` total rows are observed.
bool ShouldBufferClickHouseBlock(size_t rows_received, size_t block_rows, int64_t max_rows,
                                 bool* truncated);

class ClickHouseSourceNode : public SourceNode {
 public:
  ClickHouseSourceNode() = default;
  virtual ~ClickHouseSourceNode() = default;

  bool NextBatchReady() override;

 protected:
  std::string DebugStringImpl() override;
  Status InitImpl(const plan::Operator& plan_node) override;
  Status PrepareImpl(ExecState* exec_state) override;
  Status OpenImpl(ExecState* exec_state) override;
  Status CloseImpl(ExecState* exec_state) override;
  Status GenerateNextImpl(ExecState* exec_state) override;

  const std::string& host() const { return host_; }
  int port() const { return port_; }
  const std::string& username() const { return username_; }
  const std::string& password() const { return password_; }
  const std::string& database() const { return database_; }
  bool insecure() const { return insecure_; }

  // Build the query with time filtering and pagination
  std::string BuildQuery();

  virtual void RunSelectQuery(const std::string& query,
                              const std::function<void(const clickhouse::Block&)>& on_block);

  size_t num_buffered_blocks() const { return current_batch_blocks_.size(); }

 private:
  // Validate and resolve connection parameters against server-configured DSN flags.
  Status ResolveAndValidateConnectionConfig(const plan::ClickHouseSourceOperator& plan_node);

  // Convert ClickHouse column types to Pixie data types
  StatusOr<types::DataType> ClickHouseTypeToPixieType(const clickhouse::TypeRef& ch_type);

  // Convert a slice of a ClickHouse block to a Pixie RowBatch
  StatusOr<std::unique_ptr<RowBatch>> ConvertClickHouseBlockToRowBatch(
      const clickhouse::Block& block, size_t row_offset, size_t row_count);

  // Execute a batch query
  Status ExecuteBatchQuery();

  // Connection information
  std::string host_;
  int port_;
  std::string username_;
  std::string password_;
  std::string database_;
  bool insecure_ = false;
  std::string base_query_;

  // Batch size and cursor tracking
  size_t batch_size_ = 1024;
  int64_t effective_row_cap_ = 0;
  size_t rows_emitted_ = 0;
  bool has_more_data_ = true;
  bool truncated_ = false;

  // Time filtering
  std::optional<int64_t> start_time_;
  std::optional<int64_t> end_time_;
  std::string timestamp_column_;  // Column to use for timestamp-based filtering and ordering
  std::string partition_column_;  // Column used for partitioning

  // ClickHouse client
  clickhouse_tls::SSLContext ssl_ctx_;
  std::unique_ptr<clickhouse::Client> client_;

  // Current batch results
  std::vector<clickhouse::Block> current_batch_blocks_;
  size_t current_block_index_ = 0;
  size_t current_block_row_offset_ = 0;

  // Streaming support
  bool streaming_ = false;

  // Plan node
  std::unique_ptr<plan::ClickHouseSourceOperator> plan_node_;
};

}  // namespace exec
}  // namespace carnot
}  // namespace px
