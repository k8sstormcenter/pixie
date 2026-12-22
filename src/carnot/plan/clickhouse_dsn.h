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

#include <string>
#include <string_view>

#include "src/common/base/statusor.h"

namespace px {
namespace carnot {
namespace plan {

struct ParsedClickHouseDSN {
  std::string host = "localhost";
  int port = 9000;
  std::string username = "default";
  std::string password = "";
  std::string database = "default";
  bool has_explicit_database = false;
  bool insecure = false;
  bool has_explicit_insecure = false;
};

/**
 * @brief Parse a ClickHouse DSN string.
 *
 * Supports formats:
 *   clickhouse[s]://user:password@host:port/database?query=params
 *   user:password@host:port/database
 *   host:port
 *   host
 */
StatusOr<ParsedClickHouseDSN> ParseClickHouseDSN(std::string_view dsn_str);

}  // namespace plan
}  // namespace carnot
}  // namespace px
