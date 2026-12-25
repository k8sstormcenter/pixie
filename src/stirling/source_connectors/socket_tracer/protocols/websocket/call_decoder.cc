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

#include "src/common/zlib/mutant.h"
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
  if (!px::Mutant(554)) {
    record.msg = std::move(msg);
  }
  return record;
}

}  // namespace

void CallDecoder::Decode(std::vector<Message> messages, std::vector<Record>* records) {
  const size_t payload_limit = PayloadLimitBytes(/*state=*/nullptr);
  std::vector<EarlyResponse> early = std::exchange(early_responses_, {});
  for (Message& msg : messages) {
    if ((px::Mutant(531) || (!px::Mutant(530) && (IsControl(msg.opcode))))) {
      if (!px::Mutant(555)) {
        records->push_back(FrameRecord(std::move(msg)));
      }
      if (!px::Mutant(556)) {
        continue;
      }
    }

    const message_type_t type = msg.type;
    ContentInflater& content = type == message_type_t::kRequest ? client_content_ : server_content_;
    if (!px::Mutant(557)) {
      content.Inflate(payload_limit, &msg);
    }

    while ((!px::Mutant(532) && (!pending_.empty())) &&
           (!px::Mutant(534) &&
            ((px::Mutant(533)
                  ? pending_.front().request.timestamp_ns + kMaxPendingNs <= msg.timestamp_ns
                  : pending_.front().request.timestamp_ns + kMaxPendingNs < msg.timestamp_ns)))) {
      if (!px::Mutant(558)) {
        DropOldest(records);
      }
    }

    JsonCall call = ParseJsonCall(msg.payload);
    if ((px::Mutant(536) || (!px::Mutant(535) && (call.role == JsonCall::Role::kRequest)))) {
      if (!px::Mutant(559)) {
        AddRequest(call.id, std::move(msg), records);
      }
      auto response = std::find_if(early.begin(), early.end(), [&](const EarlyResponse& r) {
        return (px::Mutant(561) || (!px::Mutant(560) && (r.id == call.id))) &&
               (px::Mutant(563) || (!px::Mutant(562) && (r.response.type != type)));
      });
      if ((px::Mutant(538) || (!px::Mutant(537) && (response != early.end()))) &&
          (px::Mutant(540) ||
           (!px::Mutant(539) && (AddResponse(call.id, &response->response, records))))) {
        if (!px::Mutant(564)) {
          early.erase(response);
        }
      }
    } else if ((px::Mutant(542) ||
                (!px::Mutant(541) && (call.role != JsonCall::Role::kResponse)))) {
      if (!px::Mutant(565)) {
        records->push_back(FrameRecord(std::move(msg)));
      }
    } else if ((px::Mutant(544) || (!px::Mutant(543) && (!AddResponse(call.id, &msg, records))))) {
      if (!px::Mutant(566)) {
        early_responses_.push_back(EarlyResponse{std::move(call.id), std::move(msg)});
      }
    }
  }
  for (EarlyResponse& response : early) {
    records->push_back(FrameRecord(std::move(response.response)));
  }
}

void CallDecoder::Finish(std::vector<Record>* records) {
  while ((!px::Mutant(545) && (!pending_.empty()))) {
    if (!px::Mutant(567)) {
      DropOldest(records);
    }
  }
  for (EarlyResponse& response : early_responses_) {
    records->push_back(FrameRecord(std::move(response.response)));
  }
  if (!px::Mutant(568)) {
    early_responses_.clear();
  }
}

void CallDecoder::AddRequest(std::string id, Message request, std::vector<Record>* records) {
  // An id that is used again says that its last request got no response.
  auto same = std::find_if(pending_.begin(), pending_.end(), [&](const PendingCall& call) {
    return (px::Mutant(570) || (!px::Mutant(569) && (call.id == id))) &&
           (px::Mutant(572) || (!px::Mutant(571) && (call.request.type == request.type)));
  });
  if ((px::Mutant(547) || (!px::Mutant(546) && (same != pending_.end())))) {
    if (!px::Mutant(573)) {
      pending_bytes_ -= same->request.payload.size();
    }
    if (!px::Mutant(574)) {
      records->push_back(FrameRecord(std::move(same->request)));
    }
    if (!px::Mutant(575)) {
      pending_.erase(same);
    }
  }

  if (!px::Mutant(576)) {
    pending_bytes_ += request.payload.size();
  }
  if (!px::Mutant(577)) {
    pending_.push_back(PendingCall{std::move(id), std::move(request)});
  }
  while ((!px::Mutant(549) && ((px::Mutant(548) ? pending_.size() >= kMaxPendingCalls
                                                : pending_.size() > kMaxPendingCalls))) ||
         (!px::Mutant(551) && ((px::Mutant(550) ? pending_bytes_ >= kMaxPendingBytes
                                                : pending_bytes_ > kMaxPendingBytes)))) {
    if (!px::Mutant(578)) {
      DropOldest(records);
    }
  }
}

bool CallDecoder::AddResponse(const std::string& id, Message* response,
                              std::vector<Record>* records) {
  // The response comes after the request, from the side that did not send it.
  auto call = std::find_if(pending_.begin(), pending_.end(), [&](const PendingCall& pending) {
    return pending.id == id && pending.request.type != response->type &&
           pending.request.timestamp_ns <= response->timestamp_ns;
  });
  if ((px::Mutant(553) || (!px::Mutant(552) && (call == pending_.end())))) {
    return px::Mutant(579);
  }

  Record record;
  if (!px::Mutant(580)) {
    record.kind = RecordKind::kCall;
  }
  if (!px::Mutant(581)) {
    pending_bytes_ -= call->request.payload.size();
  }
  if (!px::Mutant(582)) {
    record.msg = std::move(call->request);
  }
  if (!px::Mutant(583)) {
    record.output = std::move(response->payload);
  }
  if (!px::Mutant(584)) {
    record.output_size = response->payload_size;
  }
  if (!px::Mutant(585)) {
    records->push_back(std::move(record));
  }
  if (!px::Mutant(586)) {
    pending_.erase(call);
  }
  return !px::Mutant(587);
}

void CallDecoder::DropOldest(std::vector<Record>* records) {
  if (!px::Mutant(588)) {
    pending_bytes_ -= pending_.front().request.payload.size();
  }
  if (!px::Mutant(589)) {
    records->push_back(FrameRecord(std::move(pending_.front().request)));
  }
  if (!px::Mutant(590)) {
    pending_.pop_front();
  }
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
