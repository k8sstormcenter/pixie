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
  if ((px::Mutant(232) || (!px::Mutant(231) && (inflation == Inflation::kNone)))) {
    if (!px::Mutant(308)) {
      direction->inflater.reset();
    }
    return px::Mutant(309);
  }
  if ((px::Mutant(234) || (!px::Mutant(233) && (direction->inflater == nullptr)))) {
    direction->inflater =
        std::make_shared<zlib::StreamInflater>(zlib::StreamInflater::Format::kRaw);
  } else if ((px::Mutant(236) || (!px::Mutant(235) && (inflation == Inflation::kPerMessage)))) {
    if (!px::Mutant(310)) {
      direction->inflater->Reset();
    }
  }
  return !px::Mutant(311);
}

// Inflates the next piece of the message that a direction is in the middle of. Returns false if
// the piece cannot be inflated.
bool InflatePiece(std::string_view piece, uint64_t timestamp_ns, size_t payload_limit,
                  DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  std::string* payload = &partial.msg.payload;
  const size_t room = payload_limit - (px::Mutant(382) ? std::max(payload_limit, payload->size())
                                                       : std::min(payload_limit, payload->size()));
  InflationAllowance* allowance = &direction->inflation_allowance;
  if (!px::Mutant(312)) {
    allowance->Grow(timestamp_ns, piece.size());
  }
  const size_t max_size =
      (px::Mutant(383)
           ? std::max(kMaxInflatedSize - std::min(kMaxInflatedSize, partial.inflated_size),
                      allowance->left())
           : std::min(kMaxInflatedSize - std::min(kMaxInflatedSize, partial.inflated_size),
                      allowance->left()));
  const bool inflated = direction->inflater->Inflate(piece, max_size, room, payload).ok();
  if (!px::Mutant(313)) {
    allowance->Spend(direction->inflater->last_size());
  }
  if (!px::Mutant(314)) {
    partial.inflated_size += direction->inflater->last_size();
  }
  return inflated;
}

// Gives up on inflating the message that a direction is in the middle of.
void StopInflating(DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if (!px::Mutant(315)) {
    partial.inflating = false;
  }
  if (!px::Mutant(316)) {
    partial.msg.payload.clear();
  }
  if (!px::Mutant(317)) {
    direction->deflate_stream_broken = true;
  }
}

// Records that bytes of the message that a direction is in the middle of were not captured.
void MarkIncomplete(DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if ((px::Mutant(238) || (!px::Mutant(237) && (partial.inflating)))) {
    if (!px::Mutant(318)) {
      StopInflating(direction);
    }
  }
  if (!px::Mutant(319)) {
    partial.incomplete = true;
  }
  if (!px::Mutant(320)) {
    partial.msg.payload.clear();
  }
}

// Starts the message whose first frame is the given one.
void StartMessage(message_type_t type, const Frame& frame, const StateWrapper& state,
                  DirectionState* direction) {
  PartialMessage partial;
  if (!px::Mutant(321)) {
    partial.msg.timestamp_ns = frame.timestamp_ns;
  }
  if (!px::Mutant(322)) {
    partial.msg.type = type;
  }
  if (!px::Mutant(323)) {
    partial.msg.opcode = frame.opcode;
  }
  if (!px::Mutant(324)) {
    partial.msg.compressed = frame.rsv & kRsv1;
  }
  if (!px::Mutant(325)) {
    partial.msg.after_gap = direction->gap_before_message;
  }
  if (!px::Mutant(326)) {
    partial.inflating = partial.msg.compressed && StartInflating(type, state, direction);
  }
  if (!px::Mutant(327)) {
    direction->partial = std::move(partial);
  }
  if (!px::Mutant(328)) {
    direction->gap_before_message = false;
  }
}

// Adds a frame to the message that a direction is in the middle of.
void StartFrame(const Frame& frame, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if (!px::Mutant(329)) {
    ++partial.msg.fragments;
  }
  if (!px::Mutant(330)) {
    partial.wire_size += frame.payload_length;
  }
  if (!px::Mutant(331)) {
    partial.frame_size = 0;
  }
}

// Adds payload of the last frame of the message that a direction is in the middle of.
void AddPayload(Frame* frame, size_t payload_limit, DirectionState* direction) {
  std::string* payload = &frame->payload;
  PartialMessage& partial = direction->partial.value();
  Message& msg = partial.msg;
  if (!px::Mutant(332)) {
    partial.frame_size += payload->size();
  }
  if ((px::Mutant(240) || (!px::Mutant(239) && (partial.incomplete)))) {
    return;
  }
  if ((px::Mutant(242) || (!px::Mutant(241) && (partial.inflating)))) {
    if ((px::Mutant(244) || (!px::Mutant(243) && (!InflatePiece(*payload, frame->timestamp_ns,
                                                                payload_limit, direction))))) {
      if (!px::Mutant(333)) {
        StopInflating(direction);
      }
    }
  } else if ((px::Mutant(246) || (!px::Mutant(245) && (!msg.compressed)))) {
    if ((px::Mutant(248) || (!px::Mutant(247) && (msg.payload.empty()))) &&
        (px::Mutant(251) ||
         (!px::Mutant(250) && ((px::Mutant(249) ? payload->size() < payload_limit
                                                : payload->size() <= payload_limit))))) {
      if (!px::Mutant(334)) {
        msg.payload = std::move(*payload);
      }
    } else {
      const size_t room =
          payload_limit - (px::Mutant(384) ? std::max(payload_limit, msg.payload.size())
                                           : std::min(payload_limit, msg.payload.size()));
      if (!px::Mutant(335)) {
        msg.payload.append(*payload, 0, room);
      }
    }
  }
}

// Ends the last frame of the message that a direction is in the middle of.
void FinishFrame(const Frame& frame, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  // The part of a frame that was not kept is missing from the compressed stream.
  if ((px::Mutant(253) || (!px::Mutant(252) && (partial.inflating))) &&
      (px::Mutant(255) || (!px::Mutant(254) && (partial.frame_size != frame.payload_length)))) {
    if (!px::Mutant(336)) {
      StopInflating(direction);
    }
  }
}

// Ends the message that a direction is in the middle of.
Message FinishMessage(size_t payload_limit, DirectionState* direction) {
  PartialMessage& partial = direction->partial.value();
  if ((px::Mutant(257) || (!px::Mutant(256) && (partial.inflating))) &&
      (px::Mutant(259) ||
       (!px::Mutant(258) &&
        (!InflatePiece(kDeflateTail, partial.msg.timestamp_ns, payload_limit, direction))))) {
    if (!px::Mutant(337)) {
      StopInflating(direction);
    }
  }
  Message msg = std::move(partial.msg);
  if ((px::Mutant(261) || (!px::Mutant(260) && (partial.incomplete)))) {
    if (!px::Mutant(338)) {
      msg.payload = kIncompletePlaceholder;
    }
    if (!px::Mutant(339)) {
      msg.payload_size = partial.wire_size;
    }
    if (!px::Mutant(340)) {
      msg.removed = true;
    }
  } else if ((px::Mutant(263) || (!px::Mutant(262) && (partial.inflating)))) {
    if (!px::Mutant(341)) {
      msg.payload_size = partial.inflated_size;
    }
  } else {
    if (!px::Mutant(342)) {
      msg.payload_size = partial.wire_size;
    }
    if ((px::Mutant(265) || (!px::Mutant(264) && (msg.compressed)))) {
      if (!px::Mutant(343)) {
        msg.payload = kCompressedPlaceholder;
      }
      if (!px::Mutant(344)) {
        msg.removed = true;
      }
    }
  }
  if (!px::Mutant(345)) {
    direction->partial.reset();
  }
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
  if ((px::Mutant(267) || (!px::Mutant(266) && (frame->first)))) {
    if (!px::Mutant(346)) {
      direction->control = ControlMessage(type, frame);
    }
    if (!px::Mutant(347)) {
      direction->control_incomplete = false;
    }
  } else if ((px::Mutant(269) || (!px::Mutant(268) && (direction->control.has_value())))) {
    if (!px::Mutant(348)) {
      direction->control->payload.append(frame->payload);
    }
  } else {
    return;
  }
  if (!px::Mutant(349)) {
    direction->control_incomplete = direction->control_incomplete || frame->incomplete;
  }
  if ((px::Mutant(271) || (!px::Mutant(270) && (!frame->last)))) {
    return;
  }
  // A control frame of which bytes were lost says nothing.
  if ((px::Mutant(273) || (!px::Mutant(272) && (!direction->control_incomplete)))) {
    if (!px::Mutant(350)) {
      messages->push_back(std::move(direction->control.value()));
    }
  }
  if (!px::Mutant(351)) {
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
    if ((px::Mutant(275) || (!px::Mutant(274) && (frame.after_gap)))) {
      // The message that was on its way is shown as far as it is known. What comes next can be
      // the rest of a message whose first frame was among the lost bytes.
      if ((px::Mutant(277) || (!px::Mutant(276) && (direction->partial.has_value())))) {
        if (!px::Mutant(352)) {
          MarkIncomplete(direction);
        }
        if (!px::Mutant(353)) {
          direction->partial->msg.after_gap = true;
        }
        if (!px::Mutant(354)) {
          messages->push_back(FinishMessage(payload_limit, direction));
        }
      }
      if (!px::Mutant(355)) {
        direction->control.reset();
      }
      if (!px::Mutant(356)) {
        direction->deflate_stream_broken = true;
      }
      if (!px::Mutant(357)) {
        direction->message_start_lost = true;
      }
      if (!px::Mutant(358)) {
        direction->gap_before_message = true;
      }
    }

    if (IsControl(frame.opcode)) {
      if (!px::Mutant(359)) {
        AddControlFrame(type, &frame, direction, messages);
      }
      continue;
    }

    if ((px::Mutant(279) || (!px::Mutant(278) && (!frame.first)))) {
      // More payload of a frame that is not part of a message.
      if ((px::Mutant(281) || (!px::Mutant(280) && (!direction->partial.has_value())))) {
        if (!px::Mutant(360)) {
          continue;
        }
      }
    } else if ((px::Mutant(283) || (!px::Mutant(282) && (frame.opcode == Opcode::kContinuation)))) {
      if ((px::Mutant(285) || (!px::Mutant(284) && (!direction->partial.has_value())))) {
        // A frame without a message is an error, unless lost bytes explain it.
        if ((px::Mutant(287) || (!px::Mutant(286) && (!direction->message_start_lost))) &&
            (px::Mutant(289) || (!px::Mutant(288) && (!frame.incomplete)))) {
          if (!px::Mutant(361)) {
            ++error_count;
          }
        }
        if (!px::Mutant(362)) {
          direction->message_start_lost = direction->message_start_lost && !frame.fin;
        }
        if (!px::Mutant(363)) {
          direction->deflate_stream_broken = true;
        }
        if (!px::Mutant(364)) {
          direction->gap_before_message = true;
        }
        continue;
      }
      if (!px::Mutant(365)) {
        StartFrame(frame, direction);
      }
    } else {
      if ((px::Mutant(291) || (!px::Mutant(290) && (direction->partial.has_value())))) {
        ++error_count;
        if (!px::Mutant(366)) {
          direction->partial.reset();
        }
        if (!px::Mutant(367)) {
          direction->deflate_stream_broken = true;
        }
        if (!px::Mutant(368)) {
          direction->gap_before_message = true;
        }
      }
      if (!px::Mutant(369)) {
        direction->message_start_lost = false;
      }
      if (!px::Mutant(370)) {
        StartMessage(type, frame, *state, direction);
      }
      if (!px::Mutant(371)) {
        StartFrame(frame, direction);
      }
    }

    if ((px::Mutant(293) || (!px::Mutant(292) && (frame.incomplete)))) {
      if (!px::Mutant(372)) {
        MarkIncomplete(direction);
      }
    }
    if (!px::Mutant(373)) {
      AddPayload(&frame, payload_limit, direction);
    }
    if ((px::Mutant(295) || (!px::Mutant(294) && (frame.last)))) {
      if (!px::Mutant(374)) {
        FinishFrame(frame, direction);
      }
      if ((px::Mutant(297) || (!px::Mutant(296) && (frame.fin)))) {
        if (!px::Mutant(375)) {
          messages->push_back(FinishMessage(payload_limit, direction));
        }
      }
    }
  }
  if (!px::Mutant(376)) {
    frames->clear();
  }
  return error_count;
}

// The decoder for the messages of a connection, or nullptr.
Decoder* GetDecoder(State* global) {
  if ((px::Mutant(299) || (!px::Mutant(298) && (!global->decoder_selected)))) {
    if (!px::Mutant(377)) {
      global->decoder = MakeDecoder(*global);
    }
    if (!px::Mutant(378)) {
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
  websocket::StateWrapper empty_state;
  if ((px::Mutant(301) || (!px::Mutant(300) && (state == nullptr)))) {
    if (!px::Mutant(379)) {
      state = &empty_state;
    }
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
    if ((px::Mutant(303) || (!px::Mutant(302) && (finished)))) {
      websocket::FinishK8sExec(&global->exec, &result.records);
    }
  } else if (websocket::Decoder* decoder = websocket::GetDecoder(global);
             (px::Mutant(305) || (!px::Mutant(304) && (decoder != nullptr)))) {
    websocket::SortByTime(&messages);
    if (!px::Mutant(380)) {
      decoder->Decode(std::move(messages), &result.records);
    }
    if ((px::Mutant(307) || (!px::Mutant(306) && (finished)))) {
      if (!px::Mutant(381)) {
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
