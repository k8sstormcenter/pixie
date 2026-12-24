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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/call_decoder.h"

#include <algorithm>
#include <utility>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/json_call.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

// How many requests wait for their responses, how large their payloads are in total, and how
// long a request waits. A request beyond that becomes a record without a response.
constexpr size_t kMaxPendingCalls = 128;
constexpr size_t kMaxPendingBytes = 1024 * 1024;
constexpr uint64_t kMaxPendingNs = 30ULL * 1000 * 1000 * 1000;

Record FrameRecord(Message msg) {
  Record record;
  record.msg = std::move(msg);
  return record;
}

}  // namespace

void CallDecoder::Decode(std::vector<Message> messages, std::vector<Record>* records) {
  const size_t payload_limit = FLAGS_websocket_reconstruction_limit_bytes;
  for (Message& msg : messages) {
    if (IsControl(msg.opcode)) {
      records->push_back(FrameRecord(std::move(msg)));
      continue;
    }

    const bool request = msg.type == message_type_t::kRequest;
    (request ? client_content_ : server_content_).Inflate(payload_limit, &msg);

    while (!pending_.empty() &&
           pending_.front().request.timestamp_ns + kMaxPendingNs < msg.timestamp_ns) {
      DropOldest(records);
    }

    JsonCall call = ParseJsonCall(msg.payload);
    if (call.role == JsonCall::Role::kRequest) {
      AddRequest(std::move(call.id), std::move(msg), records);
    } else if (call.role != JsonCall::Role::kResponse || !AddResponse(call.id, &msg, records)) {
      records->push_back(FrameRecord(std::move(msg)));
    }
  }
}

void CallDecoder::Finish(std::vector<Record>* records) {
  while (!pending_.empty()) {
    DropOldest(records);
  }
}

void CallDecoder::AddRequest(std::string id, Message request, std::vector<Record>* records) {
  // An id that is used again says that its last request got no response.
  auto same = std::find_if(pending_.begin(), pending_.end(), [&](const PendingCall& call) {
    return call.id == id && call.request.type == request.type;
  });
  if (same != pending_.end()) {
    pending_bytes_ -= same->request.payload.size();
    records->push_back(FrameRecord(std::move(same->request)));
    pending_.erase(same);
  }

  pending_bytes_ += request.payload.size();
  pending_.push_back(PendingCall{std::move(id), std::move(request)});
  while (pending_.size() > kMaxPendingCalls || pending_bytes_ > kMaxPendingBytes) {
    DropOldest(records);
  }
}

bool CallDecoder::AddResponse(const std::string& id, Message* response,
                              std::vector<Record>* records) {
  // The response comes from the side that did not send the request.
  auto call = std::find_if(pending_.begin(), pending_.end(), [&](const PendingCall& pending) {
    return pending.id == id && pending.request.type != response->type;
  });
  if (call == pending_.end()) {
    return false;
  }

  Record record;
  record.kind = RecordKind::kCall;
  pending_bytes_ -= call->request.payload.size();
  record.msg = std::move(call->request);
  record.output = std::move(response->payload);
  record.output_size = response->payload_size;
  records->push_back(std::move(record));
  pending_.erase(call);
  return true;
}

void CallDecoder::DropOldest(std::vector<Record>* records) {
  pending_bytes_ -= pending_.front().request.payload.size();
  records->push_back(FrameRecord(std::move(pending_.front().request)));
  pending_.pop_front();
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
