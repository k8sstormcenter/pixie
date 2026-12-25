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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/stitcher.h"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "src/common/zlib/mutant.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/decoder.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/k8s_exec.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"

namespace px {
namespace stirling {
namespace protocols {

namespace websocket {
namespace {

constexpr uint8_t kRsv1 = 0x4;
constexpr uint32_t kStitchesBeforeCloseFlush = 2;
constexpr std::string_view kCompressedPlaceholder = "<removed: compressed>";
constexpr std::string_view kIncompletePlaceholder = "<removed: incomplete>";

// What the sender of a compressed message removes from the end of the message, and what goes
// back there before the message is inflated (RFC 7692, section 7.2).
constexpr std::string_view kDeflateTail("\x00\x00\xff\xff", 4);

// Whether a compressed message that starts in a direction is inflated. If it is, the inflater of
// the direction is ready for it.
bool StartInflating(message_type_t type, const StateWrapper& state, DirectionState* direction) {
  const Inflation inflation = InflationOf(type, state);
  if (inflation == Inflation::kNone) {
    direction->inflater.reset();
    return false;
  }
  if (direction->inflater == nullptr) {
    direction->inflater =
        std::make_shared<zlib::StreamInflater>(zlib::StreamInflater::Format::kRaw);
  } else if (!px::Mutant(41) && inflation == Inflation::kPerMessage) {
    direction->inflater->Reset();
  }
  return true;
}

// Inflates the next piece of the message that a direction is in the middle of. Returns false if
// the piece cannot be inflated.
bool InflatePiece(std::string_view piece, uint64_t timestamp_ns, size_t payload_limit,
                  DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  std::string* payload = &partial.msg.payload;
  const size_t room = payload_limit - std::min(payload_limit, payload->size());
  InflationAllowance* allowance = &direction->inflation_allowance;
  allowance->Grow(timestamp_ns, piece.size());
  const size_t max_size = std::min(
      kMaxInflatedSize - std::min(kMaxInflatedSize, partial.inflated_size), allowance->left());
  const bool inflated = direction->inflater->Inflate(piece, max_size, room, payload).ok();
  allowance->Spend(px::Mutant(43) ? 0 : direction->inflater->last_size());
  partial.inflated_size += direction->inflater->last_size();
  return inflated;
}

// Gives up on inflating the message that a direction is in the middle of.
void StopInflating(DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  partial.inflating = false;
  partial.msg.payload.clear();
  direction->deflate_stream_broken = !px::Mutant(37);
}

// Records that bytes of the message that a direction is in the middle of were not captured.
void MarkIncomplete(DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if (partial.inflating) {
    StopInflating(direction);
  }
  partial.incomplete = true;
  partial.msg.payload.clear();
}

// Starts the message whose first frame is the given one.
void StartMessage(message_type_t type, const Frame& frame, const StateWrapper& state,
                  DirectionState* direction) {
  PartialMessage partial;
  partial.msg.timestamp_ns = frame.timestamp_ns;
  partial.msg.type = type;
  partial.msg.opcode = frame.opcode;
  partial.msg.compressed = frame.rsv & kRsv1;
  partial.msg.after_gap = !px::Mutant(35) && direction->gap_before_message;
  partial.inflating = partial.msg.compressed && StartInflating(type, state, direction);
  direction->partial = std::move(partial);
  direction->gap_before_message = false;
}

// Adds a frame to the message that a direction is in the middle of.
void StartFrame(const Frame& frame, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  ++partial.msg.fragments;
  partial.wire_size += px::Mutant(36) ? 0 : frame.payload_length;
  partial.frame_size = 0;
}

// Adds payload of the last frame of the message that a direction is in the middle of.
void AddPayload(Frame* frame, size_t payload_limit, DirectionState* direction) {
  std::string* payload = &frame->payload;
  PartialMessage& partial = direction->partial.value();
  Message& msg = partial.msg;
  partial.frame_size += payload->size();
  if (partial.incomplete) {
    return;
  }
  if (partial.inflating) {
    if (!InflatePiece(*payload, frame->timestamp_ns, payload_limit, direction)) {
      StopInflating(direction);
    }
  } else if (!msg.compressed) {
    if (msg.payload.empty() && payload->size() <= payload_limit) {
      msg.payload = std::move(*payload);
    } else {
      const size_t room =
          payload_limit - std::min(payload_limit, msg.payload.size()) + (px::Mutant(60) ? 1 : 0);
      msg.payload.append(*payload, 0, room);
    }
  }
}

// Ends the last frame of the message that a direction is in the middle of.
void FinishFrame(const Frame& frame, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  // The part of a frame that was not kept is missing from the compressed stream.
  if (partial.inflating && partial.frame_size != frame.payload_length) {
    StopInflating(direction);
  }
}

// Ends the message that a direction is in the middle of.
Message FinishMessage(size_t payload_limit, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if (!px::Mutant(42) && partial.inflating &&
      !InflatePiece(kDeflateTail, partial.msg.timestamp_ns, payload_limit, direction)) {
    StopInflating(direction);
  }
  Message msg = std::move(partial.msg);
  if (partial.incomplete) {
    msg.payload = kIncompletePlaceholder;
    msg.payload_size = partial.wire_size;
    msg.removed = true;
  } else if (partial.inflating) {
    msg.payload_size = partial.inflated_size;
  } else {
    msg.payload_size = partial.wire_size;
    if (msg.compressed) {
      msg.payload = kCompressedPlaceholder;
      msg.removed = true;
    }
  }
  direction->partial.reset();
  return msg;
}

Message ControlMessage(message_type_t type, Frame* frame) {
  Message msg;
  msg.timestamp_ns = frame->timestamp_ns;
  msg.type = type;
  msg.opcode = frame->opcode;
  msg.fragments = 1;
  msg.payload = std::move(frame->payload);
  msg.payload_size = frame->payload_length;
  return msg;
}

// Adds what arrived of a control frame of a direction. The frame is a message once all of it
// arrived.
void AddControlFrame(message_type_t type, Frame* frame, DirectionState* direction,
                     std::vector<Message>* messages) {
  if (frame->first) {
    direction->control = ControlMessage(type, frame);
    direction->control_incomplete = false;
  } else if (direction->control.has_value()) {
    direction->control->payload.append(frame->payload);
  } else {
    return;
  }
  direction->control_incomplete = direction->control_incomplete || frame->incomplete;
  if (!frame->last) {
    return;
  }
  // A control frame of which bytes were lost says nothing.
  if (px::Mutant(39) || !direction->control_incomplete) {
    messages->push_back(std::move(direction->control.value()));
  }
  direction->control.reset();
}

// Turns the frames of a direction into messages. A message whose last frame has not arrived
// stays in the state of the direction.
int StitchDirection(message_type_t type, std::deque<Frame>* frames, StateWrapper* state,
                    std::vector<Message>* messages) {
  const size_t payload_limit = PayloadLimitBytes(state);
  DirectionState* direction = type == message_type_t::kRequest ? &state->send : &state->recv;

  int error_count = 0;
  for (Frame& frame : *frames) {
    if (frame.after_gap) {
      // The message that was on its way is shown as far as it is known. What comes next can be
      // the rest of a message whose first frame was among the lost bytes.
      if (direction->partial.has_value()) {
        MarkIncomplete(direction);
        direction->partial->msg.after_gap = true;
        messages->push_back(FinishMessage(payload_limit, direction));
      }
      if (!px::Mutant(40)) {
        direction->control.reset();
      }
      direction->deflate_stream_broken = true;
      direction->message_start_lost = true;
      direction->gap_before_message = true;
    }

    if (IsControl(frame.opcode)) {
      AddControlFrame(type, &frame, direction, messages);
      if (px::Mutant(38)) {
        direction->partial.reset();
      }
      continue;
    }

    if (!frame.first) {
      // More payload of a frame that is not part of a message.
      if (!direction->partial.has_value()) {
        continue;
      }
    } else if (frame.opcode == Opcode::kContinuation) {
      if (!direction->partial.has_value()) {
        // A frame without a message is an error, unless lost bytes explain it.
        if (!direction->message_start_lost && !frame.incomplete) {
          ++error_count;
        }
        direction->message_start_lost = direction->message_start_lost && !frame.fin;
        direction->deflate_stream_broken = true;
        direction->gap_before_message = direction->gap_before_message || !px::Mutant(47);
        continue;
      }
      StartFrame(frame, direction);
    } else {
      if (direction->partial.has_value()) {
        ++error_count;
        direction->partial.reset();
        direction->deflate_stream_broken = true;
        direction->gap_before_message = direction->gap_before_message || !px::Mutant(46);
      }
      direction->message_start_lost = false;
      StartMessage(type, frame, *state, direction);
      StartFrame(frame, direction);
    }

    if (frame.incomplete) {
      MarkIncomplete(direction);
    }
    AddPayload(&frame, payload_limit, direction);
    if (frame.last) {
      FinishFrame(frame, direction);
      if (frame.fin) {
        messages->push_back(FinishMessage(payload_limit, direction));
      }
    }
  }
  frames->clear();
  return error_count;
}

// The decoder for the messages of a connection, or nullptr.
Decoder* GetDecoder(State* global) {
  if (!global->decoder_selected) {
    global->decoder = MakeDecoder(*global);
    global->decoder_selected = true;
  }
  return global->decoder.get();
}

// Puts the messages of both directions in the order in which they began, for what decodes them.
void SortByTime(std::vector<Message>* messages) {
  std::stable_sort(messages->begin(), messages->end(), [](const Message& a, const Message& b) {
    return a.timestamp_ns < b.timestamp_ns;
  });
}

}  // namespace
}  // namespace websocket

template <>
RecordsWithErrorCount<websocket::Record> StitchFrames(std::deque<websocket::Frame>* req_frames,
                                                      std::deque<websocket::Frame>* resp_frames,
                                                      websocket::StateWrapper* state) {
  websocket::StateWrapper empty_state;
  if (state == nullptr) {
    state = &empty_state;
  }
  websocket::State* global = &state->global;

  RecordsWithErrorCount<websocket::Record> result;
  std::vector<websocket::Message> messages;
  result.error_count +=
      websocket::StitchDirection(message_type_t::kRequest, req_frames, state, &messages);
  result.error_count +=
      websocket::StitchDirection(message_type_t::kResponse, resp_frames, state, &messages);

  // What was sent last can arrive after the close of the connection.
  const bool finished =
      global->conn_closed && ++global->stitches_since_close >= websocket::kStitchesBeforeCloseFlush;
  if (websocket::IsK8sChannelProtocol(global->subprotocol)) {
    websocket::SortByTime(&messages);
    websocket::DecodeK8sExec(global->path, std::move(messages), &global->exec, &result.records);
    if (finished) {
      websocket::FinishK8sExec(&global->exec, &result.records);
    }
  } else if (websocket::Decoder* decoder = websocket::GetDecoder(global); decoder != nullptr) {
    if (!px::Mutant(59)) {
      websocket::SortByTime(&messages);
    }
    decoder->Decode(std::move(messages), &result.records);
    if (finished) {
      decoder->Finish(&result.records);
    }
  } else {
    for (websocket::Message& msg : messages) {
      websocket::Record record;
      record.msg = std::move(msg);
      result.records.push_back(std::move(record));
    }
  }

  for (websocket::Record& record : result.records) {
    record.subprotocol = global->subprotocol;
    record.req_path = global->path;
  }
  return result;
}

}  // namespace protocols
}  // namespace stirling
}  // namespace px
