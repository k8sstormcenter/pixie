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

#include "src/carnot/plan/clickhouse_dsn.h"

#include <string>
#include <string_view>

#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_split.h>

#include "src/common/base/error.h"

namespace px {
namespace carnot {
namespace plan {

StatusOr<ParsedClickHouseDSN> ParseClickHouseDSN(std::string_view dsn_str) {
  ParsedClickHouseDSN dsn;
  std::string_view remaining = dsn_str;

  if (absl::StartsWith(remaining, "clickhouses://")) {
    remaining = remaining.substr(14);
    dsn.insecure = false;
    dsn.has_explicit_insecure = true;
  } else if (absl::StartsWith(remaining, "clickhouse://")) {
    remaining = remaining.substr(13);
  }

  size_t at_pos = remaining.rfind('@');
  if (at_pos != std::string_view::npos) {
    std::string_view auth_part = remaining.substr(0, at_pos);
    remaining = remaining.substr(at_pos + 1);

    size_t colon_pos = auth_part.find(':');
    if (colon_pos != std::string_view::npos) {
      dsn.username = std::string(auth_part.substr(0, colon_pos));
      dsn.password = std::string(auth_part.substr(colon_pos + 1));
    } else {
      dsn.username = std::string(auth_part);
    }
  }

  size_t q_pos = remaining.find('?');
  if (q_pos != std::string_view::npos) {
    std::string_view query_part = remaining.substr(q_pos + 1);
    remaining = remaining.substr(0, q_pos);
    for (std::string_view param : absl::StrSplit(query_part, '&', absl::SkipEmpty())) {
      size_t eq_pos = param.find('=');
      if (eq_pos == std::string_view::npos) {
        continue;
      }
      std::string_view key = param.substr(0, eq_pos);
      std::string_view val = param.substr(eq_pos + 1);
      bool is_true = (val == "1" || absl::EqualsIgnoreCase(val, "true"));
      bool is_false = (val == "0" || absl::EqualsIgnoreCase(val, "false"));
      if (key == "secure" && (is_true || is_false)) {
        dsn.insecure = is_false;
        dsn.has_explicit_insecure = true;
      } else if (key == "insecure" && (is_true || is_false)) {
        dsn.insecure = is_true;
        dsn.has_explicit_insecure = true;
      }
    }
  }

  size_t slash_pos = remaining.find('/');
  std::string_view host_port;
  if (slash_pos != std::string_view::npos) {
    host_port = remaining.substr(0, slash_pos);
    std::string_view db_part = remaining.substr(slash_pos + 1);
    if (!db_part.empty()) {
      dsn.database = std::string(db_part);
      dsn.has_explicit_database = true;
    }
  } else {
    host_port = remaining;
  }

  size_t colon_pos = host_port.find(':');
  if (colon_pos != std::string_view::npos) {
    dsn.host = std::string(host_port.substr(0, colon_pos));
    std::string_view port_str = host_port.substr(colon_pos + 1);
    if (!absl::SimpleAtoi(port_str, &dsn.port) || dsn.port < 1 || dsn.port > 65535) {
      return error::InvalidArgument("Invalid port in ClickHouse DSN: $0", port_str);
    }
  } else {
    dsn.host = std::string(host_port);
  }

  if (dsn.host.empty()) {
    return error::InvalidArgument("Empty host in ClickHouse DSN.");
  }

  return dsn;
}

}  // namespace plan
}  // namespace carnot
}  // namespace px
