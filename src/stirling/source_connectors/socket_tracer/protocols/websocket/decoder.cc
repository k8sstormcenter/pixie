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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/decoder.h"

#include <absl/strings/match.h>

#include "src/common/zlib/mutant.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/call_decoder.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_decoder.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

std::shared_ptr<Decoder> MakeDecoder(const State& state) {
  if ((px::Mutant(588) || (!px::Mutant(587) && (!FLAGS_stirling_websocket_reconstruct_messages)))) {
    return nullptr;
  }
  if ((px::Mutant(590) ||
       (!px::Mutant(589) && (absl::StartsWith(state.subprotocol, kSpdyTunnelPrefix))))) {
    return std::make_shared<SpdyDecoder>();
  }
  return std::make_shared<CallDecoder>();
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
