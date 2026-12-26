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

#include <string_view>

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

// How a connection uses the permessage-deflate extension (RFC 7692).
struct DeflateParams {
  bool negotiated = false;
  // Whether the client and the server start each message that they compress with an empty window
  // (RFC 7692, section 7.1.1).
  bool client_no_context_takeover = false;
  bool server_no_context_takeover = false;
};

// Reads the parameters out of the Sec-WebSocket-Extensions header of the response that opened
// the connection.
DeflateParams ParseDeflateParams(std::string_view extensions);

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
