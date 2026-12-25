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
  if ((px::Mutant(195) || (!px::Mutant(194) && (inflation == Inflation::kNone)))) {
    if (!px::Mutant(266)) {
      direction->inflater.reset();
    }
    return px::Mutant(267);
  }
  if ((px::Mutant(197) || (!px::Mutant(196) && (direction->inflater == nullptr)))) {
    direction->inflater =
        std::make_shared<zlib::StreamInflater>(zlib::StreamInflater::Format::kRaw);
  } else if ((px::Mutant(199) || (!px::Mutant(198) && (inflation == Inflation::kPerMessage)))) {
    if (!px::Mutant(268)) {
      direction->inflater->Reset();
    }
  }
  return !px::Mutant(269);
}

// Inflates the next piece of the message that a direction is in the middle of. Returns false if
// the piece cannot be inflated.
bool InflatePiece(std::string_view piece, uint64_t timestamp_ns, size_t payload_limit,
                  DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  std::string* payload = &partial.msg.payload;
  const size_t room = payload_limit - (px::Mutant(339) ? std::max(payload_limit, payload->size())
                                                       : std::min(payload_limit, payload->size()));
  InflationAllowance* allowance = &direction->inflation_allowance;
  if (!px::Mutant(270)) {
    allowance->Grow(timestamp_ns, piece.size());
  }
  const size_t max_size =
      (px::Mutant(340)
           ? std::max(kMaxInflatedSize - std::min(kMaxInflatedSize, partial.inflated_size),
                      allowance->left())
           : std::min(kMaxInflatedSize - std::min(kMaxInflatedSize, partial.inflated_size),
                      allowance->left()));
  const bool inflated = direction->inflater->Inflate(piece, max_size, room, payload).ok();
  if (!px::Mutant(271)) {
    allowance->Spend(direction->inflater->last_size());
  }
  if (!px::Mutant(272)) {
    partial.inflated_size += direction->inflater->last_size();
  }
  return inflated;
}

// Gives up on inflating the message that a direction is in the middle of.
void StopInflating(DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if (!px::Mutant(273)) {
    partial.inflating = false;
  }
  if (!px::Mutant(274)) {
    direction->deflate_stream_broken = true;
  }
}

// Records that bytes of the message that a direction is in the middle of were not captured.
void MarkIncomplete(DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if ((px::Mutant(201) || (!px::Mutant(200) && (partial.inflating)))) {
    if (!px::Mutant(275)) {
      StopInflating(direction);
    }
  }
  if (!px::Mutant(276)) {
    partial.incomplete = true;
  }
}

// Starts the message whose first frame is the given one.
void StartMessage(message_type_t type, const Frame& frame, const StateWrapper& state,
                  DirectionState* direction) {
  PartialMessage partial;
  if (!px::Mutant(277)) {
    partial.msg.timestamp_ns = frame.timestamp_ns;
  }
  if (!px::Mutant(278)) {
    partial.msg.type = type;
  }
  if (!px::Mutant(279)) {
    partial.msg.opcode = frame.opcode;
  }
  if (!px::Mutant(280)) {
    partial.msg.compressed = frame.rsv & kRsv1;
  }
  if (!px::Mutant(281)) {
    partial.msg.after_gap = direction->gap_before_message;
  }
  if (!px::Mutant(282)) {
    partial.inflating = partial.msg.compressed && StartInflating(type, state, direction);
  }
  if (!px::Mutant(283)) {
    direction->partial = std::move(partial);
  }
  if (!px::Mutant(284)) {
    direction->gap_before_message = false;
  }
}

// Adds a frame to the message that a direction is in the middle of.
void StartFrame(const Frame& frame, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if (!px::Mutant(285)) {
    ++partial.msg.fragments;
  }
  if (!px::Mutant(286)) {
    partial.wire_size += frame.payload_length;
  }
  if (!px::Mutant(287)) {
    partial.frame_size = 0;
  }
}

// Adds payload of the last frame of the message that a direction is in the middle of.
void AddPayload(Frame* frame, size_t payload_limit, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  Message& msg = partial.msg;
  if (!px::Mutant(288)) {
    msg.end_timestamp_ns = frame->timestamp_ns;
  }
  if (!px::Mutant(289)) {
    partial.frame_size += frame->payload.size();
  }
  if ((px::Mutant(203) || (!px::Mutant(202) && (partial.incomplete)))) {
    return;
  }
  if ((px::Mutant(205) || (!px::Mutant(204) && (partial.inflating)))) {
    if ((px::Mutant(207) || (!px::Mutant(206) && (!InflatePiece(frame->payload, frame->timestamp_ns,
                                                                payload_limit, direction))))) {
      if (!px::Mutant(290)) {
        StopInflating(direction);
      }
    }
  } else if ((px::Mutant(209) || (!px::Mutant(208) && (!msg.compressed)))) {
    // The parser keeps no more of a frame than the limit.
    if ((px::Mutant(211) || (!px::Mutant(210) && (msg.payload.empty())))) {
      if (!px::Mutant(291)) {
        msg.payload = std::move(frame->payload);
      }
    } else {
      if (!px::Mutant(292)) {
        msg.payload.append(frame->payload, 0, payload_limit - msg.payload.size());
      }
    }
  }
}

// Ends the last frame of the message that a direction is in the middle of.
void FinishFrame(const Frame& frame, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  // The part of a frame that was not kept is missing from the compressed stream.
  if ((px::Mutant(213) || (!px::Mutant(212) && (partial.inflating))) &&
      (px::Mutant(215) || (!px::Mutant(214) && (partial.frame_size != frame.payload_length)))) {
    if (!px::Mutant(293)) {
      StopInflating(direction);
    }
  }
}

// Ends the message that a direction is in the middle of.
Message FinishMessage(size_t payload_limit, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if ((px::Mutant(217) || (!px::Mutant(216) && (partial.inflating))) &&
      (px::Mutant(219) ||
       (!px::Mutant(218) &&
        (!InflatePiece(kDeflateTail, partial.msg.timestamp_ns, payload_limit, direction))))) {
    if (!px::Mutant(294)) {
      StopInflating(direction);
    }
  }
  Message msg = std::move(partial.msg);
  if ((px::Mutant(221) || (!px::Mutant(220) && (partial.incomplete)))) {
    if (!px::Mutant(295)) {
      msg.payload = kIncompletePlaceholder;
    }
    if (!px::Mutant(296)) {
      msg.payload_size = partial.wire_size;
    }
    if (!px::Mutant(297)) {
      msg.removed = true;
    }
  } else if ((px::Mutant(223) || (!px::Mutant(222) && (partial.inflating)))) {
    if (!px::Mutant(298)) {
      msg.payload_size = partial.inflated_size;
    }
  } else {
    if (!px::Mutant(299)) {
      msg.payload_size = partial.wire_size;
    }
    if ((px::Mutant(225) || (!px::Mutant(224) && (msg.compressed)))) {
      if (!px::Mutant(300)) {
        msg.payload = kCompressedPlaceholder;
      }
      if (!px::Mutant(301)) {
        msg.removed = true;
      }
    }
  }
  if (!px::Mutant(302)) {
    direction->partial.reset();
  }
  return msg;
}

Message ControlMessage(message_type_t type, Frame* frame) {
  Message msg;
  msg.timestamp_ns = frame->timestamp_ns;
  if (!px::Mutant(303)) {
    msg.end_timestamp_ns = frame->timestamp_ns;
  }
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
  if ((px::Mutant(227) || (!px::Mutant(226) && (frame->first)))) {
    if (!px::Mutant(304)) {
      direction->control = ControlMessage(type, frame);
    }
    if (!px::Mutant(305)) {
      direction->control_incomplete = false;
    }
  } else if ((px::Mutant(229) || (!px::Mutant(228) && (direction->control.has_value())))) {
    if (!px::Mutant(306)) {
      direction->control->payload.append(frame->payload);
    }
    if (!px::Mutant(307)) {
      direction->control->end_timestamp_ns = frame->timestamp_ns;
    }
  } else {
    return;
  }
  if (!px::Mutant(308)) {
    direction->control_incomplete = direction->control_incomplete || frame->incomplete;
  }
  if ((px::Mutant(231) || (!px::Mutant(230) && (!frame->last)))) {
    return;
  }
  // A control frame of which bytes were lost says nothing.
  if ((px::Mutant(233) || (!px::Mutant(232) && (!direction->control_incomplete)))) {
    if (!px::Mutant(309)) {
      messages->push_back(std::move(direction->control.value()));
    }
  }
  if (!px::Mutant(310)) {
    direction->control.reset();
  }
}

// Turns the frames of a direction into messages. A message whose last frame has not arrived
// stays in the state of the direction.
int StitchDirection(message_type_t type, std::deque<Frame>* frames, StateWrapper* state,
                    std::vector<Message>* messages) {
  const size_t payload_limit = PayloadLimitBytes(state);
  DirectionState* direction = type == message_type_t::kRequest ? &state->send : &state->recv;

  int error_count = 0;
  for (Frame& frame : *frames) {
    if ((px::Mutant(235) || (!px::Mutant(234) && (frame.after_gap)))) {
      // The message that was on its way is shown as far as it is known. What comes next can be
      // the rest of a message whose first frame was among the lost bytes.
      if ((px::Mutant(237) || (!px::Mutant(236) && (direction->partial.has_value())))) {
        if (!px::Mutant(311)) {
          MarkIncomplete(direction);
        }
        if (!px::Mutant(312)) {
          direction->partial->msg.after_gap = true;
        }
        if (!px::Mutant(313)) {
          messages->push_back(FinishMessage(payload_limit, direction));
        }
      }
      if (!px::Mutant(314)) {
        direction->control.reset();
      }
      if (!px::Mutant(315)) {
        direction->deflate_stream_broken = true;
      }
      if (!px::Mutant(316)) {
        direction->message_start_lost = true;
      }
      if (!px::Mutant(317)) {
        direction->gap_before_message = true;
      }
    }

    if (IsControl(frame.opcode)) {
      if (!px::Mutant(318)) {
        AddControlFrame(type, &frame, direction, messages);
      }
      continue;
    }

    if ((px::Mutant(239) || (!px::Mutant(238) && (!frame.first)))) {
      // More payload of a frame that is not part of a message.
      if ((px::Mutant(241) || (!px::Mutant(240) && (!direction->partial.has_value())))) {
        continue;
      }
    } else if ((px::Mutant(243) || (!px::Mutant(242) && (frame.opcode == Opcode::kContinuation)))) {
      if ((px::Mutant(245) || (!px::Mutant(244) && (!direction->partial.has_value())))) {
        // A frame without a message is an error, unless lost bytes explain it.
        if ((px::Mutant(247) || (!px::Mutant(246) && (!direction->message_start_lost))) &&
            (px::Mutant(249) || (!px::Mutant(248) && (!frame.incomplete)))) {
          if (!px::Mutant(319)) {
            ++error_count;
          }
        }
        if (!px::Mutant(320)) {
          direction->message_start_lost = direction->message_start_lost && !frame.fin;
        }
        if (!px::Mutant(321)) {
          direction->deflate_stream_broken = true;
        }
        if (!px::Mutant(322)) {
          direction->gap_before_message = true;
        }
        if (!px::Mutant(323)) {
          continue;
        }
      }
      if (!px::Mutant(324)) {
        StartFrame(frame, direction);
      }
    } else {
      if ((px::Mutant(251) || (!px::Mutant(250) && (direction->partial.has_value())))) {
        ++error_count;
        if (!px::Mutant(325)) {
          direction->deflate_stream_broken = true;
        }
        if (!px::Mutant(326)) {
          direction->gap_before_message = true;
        }
      }
      if (!px::Mutant(327)) {
        direction->message_start_lost = false;
      }
      if (!px::Mutant(328)) {
        StartMessage(type, frame, *state, direction);
      }
      if (!px::Mutant(329)) {
        StartFrame(frame, direction);
      }
    }

    if ((px::Mutant(253) || (!px::Mutant(252) && (frame.incomplete)))) {
      if (!px::Mutant(330)) {
        MarkIncomplete(direction);
      }
    }
    if (!px::Mutant(331)) {
      AddPayload(&frame, payload_limit, direction);
    }
    if ((px::Mutant(255) || (!px::Mutant(254) && (frame.last)))) {
      if (!px::Mutant(332)) {
        FinishFrame(frame, direction);
      }
      if ((px::Mutant(257) || (!px::Mutant(256) && (frame.fin)))) {
        if (!px::Mutant(333)) {
          messages->push_back(FinishMessage(payload_limit, direction));
        }
      }
    }
  }
  if (!px::Mutant(334)) {
    frames->clear();
  }
  return error_count;
}

// The decoder for the messages of a connection, or nullptr.
Decoder* GetDecoder(State* global) {
  if ((px::Mutant(259) || (!px::Mutant(258) && (!global->decoder_selected)))) {
    if (!px::Mutant(335)) {
      global->decoder = MakeDecoder(*global);
    }
    if (!px::Mutant(336)) {
      global->decoder_selected = true;
    }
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
    if ((px::Mutant(261) || (!px::Mutant(260) && (finished)))) {
      websocket::FinishK8sExec(&global->exec, &result.records);
    }
  } else if (websocket::Decoder* decoder = websocket::GetDecoder(global);
             (px::Mutant(263) || (!px::Mutant(262) && (decoder != nullptr)))) {
    websocket::SortByTime(&messages);
    if (!px::Mutant(337)) {
      decoder->Decode(std::move(messages), &result.records);
    }
    if ((px::Mutant(265) || (!px::Mutant(264) && (finished)))) {
      if (!px::Mutant(338)) {
        decoder->Finish(&result.records);
      }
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
