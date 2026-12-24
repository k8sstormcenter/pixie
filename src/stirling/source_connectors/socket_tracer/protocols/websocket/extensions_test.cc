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

#include "src/common/testing/testing.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

TEST(WebSocketExtensionsTest, NoExtensions) {
  EXPECT_FALSE(ParseDeflateParams("").negotiated);
  EXPECT_FALSE(ParseDeflateParams("x-custom; permessage-deflate=1").negotiated);
}

TEST(WebSocketExtensionsTest, PermessageDeflate) {
  DeflateParams params = ParseDeflateParams("permessage-deflate");
  EXPECT_TRUE(params.negotiated);
  EXPECT_FALSE(params.client_no_context_takeover);
  EXPECT_FALSE(params.server_no_context_takeover);
}

TEST(WebSocketExtensionsTest, ContextTakeoverOfEachSide) {
  DeflateParams client =
      ParseDeflateParams("permessage-deflate; client_no_context_takeover; client_max_window_bits");
  EXPECT_TRUE(client.negotiated);
  EXPECT_TRUE(client.client_no_context_takeover);
  EXPECT_FALSE(client.server_no_context_takeover);

  DeflateParams server =
      ParseDeflateParams("permessage-deflate;server_max_window_bits=10;server_no_context_takeover");
  EXPECT_FALSE(server.client_no_context_takeover);
  EXPECT_TRUE(server.server_no_context_takeover);
}

TEST(WebSocketExtensionsTest, OneOfSeveralExtensions) {
  DeflateParams params = ParseDeflateParams(
      "x-custom; server_no_context_takeover, Permessage-Deflate; Client_No_Context_Takeover");
  EXPECT_TRUE(params.negotiated);
  EXPECT_TRUE(params.client_no_context_takeover);
  EXPECT_FALSE(params.server_no_context_takeover);
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
