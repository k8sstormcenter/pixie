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

#include <memory>
#include <vector>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

// Turns the messages of a connection into the records of a protocol that the messages carry.
class Decoder {
 public:
  virtual ~Decoder() = default;

  // Takes the messages of both sides, in the order in which they began.
  virtual void Decode(std::vector<Message> messages, std::vector<Record>* records) = 0;

  // Emits the records that wait for messages, once no more messages come.
  virtual void Finish(std::vector<Record>* records) = 0;
};

// The decoder for the messages of a connection, if there is one for what the connection carries.
std::shared_ptr<Decoder> MakeDecoder(const State& state);

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
