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

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

// What a message is in a protocol that pairs a request with its response by an id that both
// carry at the top level of a JSON object, like JSON-RPC 2.0 or the Chrome DevTools Protocol.
struct JsonCall {
  enum class Role {
    kNone,
    // An id and a method.
    kRequest,
    // An id and a result or an error.
    kResponse,
  };

  Role role = Role::kNone;
  // The id, after a letter that tells a number (n) from a string (s). Two numbers are the same id
  // if they are equal, however each of them is written.
  std::string id;
};

// Reads off a payload what the message is. A payload that was cut can still be read, if the id
// and what gives the role come before the cut.
JsonCall ParseJsonCall(std::string_view payload);

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
