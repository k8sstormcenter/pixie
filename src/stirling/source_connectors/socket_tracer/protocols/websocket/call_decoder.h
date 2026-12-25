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

#include <deque>
#include <string>
#include <vector>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/content_inflater.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/decoder.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

// Decodes messages that each stand for themselves: inflates the ones that an application
// compressed by itself, and joins a JSON request and its response (see JsonCall) into one record.
// The other messages become one record each.
class CallDecoder : public Decoder {
 public:
  void Decode(std::vector<Message> messages, std::vector<Record>* records) override;
  void Finish(std::vector<Record>* records) override;

 private:
  // A request that waits for its response.
  struct PendingCall {
    std::string id;
    Message request;
  };
  // A response without a request. The bytes of the two sides reach the tracer separately, so that
  // the request can come one round after its response.
  struct EarlyResponse {
    std::string id;
    Message response;
  };

  void AddRequest(std::string id, Message request, std::vector<Record>* records);
  bool AddResponse(const std::string& id, Message* response, std::vector<Record>* records);
  // Gives up on the response to the oldest request.
  void DropOldest(std::vector<Record>* records);

  ContentInflater client_content_;
  ContentInflater server_content_;
  // The requests that wait, oldest first, and the size of their payloads.
  std::deque<PendingCall> pending_;
  size_t pending_bytes_ = 0;
  // The responses of the last round whose requests did not arrive yet.
  std::vector<EarlyResponse> early_responses_;
};

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
