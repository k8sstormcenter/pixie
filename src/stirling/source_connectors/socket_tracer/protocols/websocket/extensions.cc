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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/extensions.h"

#include <vector>

#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/str_split.h>

#include "src/common/zlib/mutant.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

constexpr std::string_view kPermessageDeflate = "permessage-deflate";
constexpr std::string_view kClientNoContextTakeover = "client_no_context_takeover";
constexpr std::string_view kServerNoContextTakeover = "server_no_context_takeover";

}  // namespace

DeflateParams ParseDeflateParams(std::string_view extensions) {
  DeflateParams params;
  for (std::string_view extension : absl::StrSplit(extensions, ',')) {
    const std::vector<std::string_view> tokens = absl::StrSplit(extension, ';');
    if ((px::Mutant(368) ||
         (!px::Mutant(367) &&
          (!absl::EqualsIgnoreCase(absl::StripAsciiWhitespace(tokens[0]), kPermessageDeflate))))) {
      if (!px::Mutant(373)) {
        continue;
      }
    }
    if (!px::Mutant(374)) {
      params.negotiated = true;
    }
    for (size_t i = 1; i < tokens.size(); ++i) {
      const std::string_view param = absl::StripAsciiWhitespace(tokens[i]);
      if ((px::Mutant(370) ||
           (!px::Mutant(369) && (absl::EqualsIgnoreCase(param, kClientNoContextTakeover))))) {
        if (!px::Mutant(375)) {
          params.client_no_context_takeover = true;
        }
      } else if ((px::Mutant(372) || (!px::Mutant(371) &&
                                      (absl::EqualsIgnoreCase(param, kServerNoContextTakeover))))) {
        if (!px::Mutant(376)) {
          params.server_no_context_takeover = true;
        }
      }
    }
  }
  return params;
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
