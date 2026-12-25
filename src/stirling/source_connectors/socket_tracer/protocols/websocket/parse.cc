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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/extensions.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/k8s_exec.h"
#include "src/stirling/utils/binary_decoder.h"

DEFINE_uint32(websocket_payload_limit_bytes,
              gflags::Uint32FromEnv("PX_STIRLING_WEBSOCKET_PAYLOAD_LIMIT_BYTES", 1024),
              "The amount of a WebSocket frame payload that will be returned on a parse");
DEFINE_bool(stirling_websocket_reconstruct_messages,
            gflags::BoolFromEnv("PX_STIRLING_WEBSOCKET_RECONSTRUCT_MESSAGES", false),
            "If true, stirling keeps WebSocket messages whole, up to "
            "websocket_reconstruction_limit_bytes, and inflates the messages that are compressed "
            "with permessage-deflate. This costs CPU, memory and table space, and is meant for "
            "forensics.");
DEFINE_uint32(websocket_reconstruction_limit_bytes,
              gflags::Uint32FromEnv("PX_STIRLING_WEBSOCKET_RECONSTRUCTION_LIMIT_BYTES", 256 * 1024),
              "The amount of a WebSocket message that is kept when messages are reconstructed. "
              "A message is one row of the table, and a row cannot be split when a query result "
              "is sent in batches of about 1 MiB.");

namespace px {
namespace stirling {
namespace protocols {

namespace websocket {
namespace {

constexpr uint8_t kFinBit = 0x80;
constexpr uint8_t kRsvBits = 0x70;
constexpr uint8_t kRsv1Bit = 0x40;
constexpr uint8_t kUnsupportedRsvBits = 0x30;
constexpr uint8_t kRsvShift = 4;
constexpr uint8_t kOpcodeBits = 0x0f;
constexpr uint8_t kMaskBit = 0x80;
constexpr uint8_t kPayloadLengthBits = 0x7f;
constexpr uint8_t kPayloadLength16 = 126;
constexpr uint8_t kPayloadLength64 = 127;
constexpr uint64_t kPayloadLength64MSB = 1ULL << 63;
constexpr uint64_t kMaxControlPayloadLength = 125;
constexpr size_t kMaskingKeySize = 4;
// A frame of which at most this much payload is kept is parsed when all of that payload arrived.
// The payload of a frame of which more is kept is parsed as it arrives, so that the parser waits
// neither for more bytes than a stream buffer holds, nor for longer than a stream may make no
// progress.
constexpr uint64_t kMaxWholeFramePayloadBytes = 64 * 1024;

struct Header {
  bool fin = false;
  uint8_t rsv = 0;
  Opcode opcode = Opcode::kContinuation;
  bool masked = false;
  uint64_t payload_length = 0;
  std::string_view masking_key;
};

// Whether a frame of the connection may set RSV1: the bit has no meaning unless an extension
// gives it one (RFC 6455, section 5.2).
bool MaySetRsv1(const StateWrapper* state) {
  return state == nullptr || !state->global.extensions.empty();
}

ParseState ParseHeader(BinaryDecoder* decoder, bool may_set_rsv1, Header* header) {
  PX_ASSIGN_OR(uint8_t b0, decoder->ExtractBEInt<uint8_t>(), return ParseState::kNeedsMoreData);
  PX_ASSIGN_OR(uint8_t b1, decoder->ExtractBEInt<uint8_t>(), return ParseState::kNeedsMoreData);

  std::optional<Opcode> opcode = magic_enum::enum_cast<Opcode>(b0 & kOpcodeBits);
  if (!opcode.has_value() || (b0 & kUnsupportedRsvBits)) {
    return ParseState::kInvalid;
  }
  header->fin = b0 & kFinBit;
  const bool control = IsControl(opcode.value());
  if (control && !header->fin) {
    return ParseState::kInvalid;
  }
  // RSV1 marks a compressed message, on the first frame of a data message only (RFC 7692,
  // section 6.1).
  if ((b0 & kRsv1Bit) && (!may_set_rsv1 || control || opcode.value() == Opcode::kContinuation)) {
    return ParseState::kInvalid;
  }

  uint64_t payload_length = b1 & kPayloadLengthBits;
  if (payload_length == kPayloadLength16) {
    PX_ASSIGN_OR(payload_length, decoder->ExtractBEInt<uint16_t>(),
                 return ParseState::kNeedsMoreData);
  } else if (payload_length == kPayloadLength64) {
    PX_ASSIGN_OR(payload_length, decoder->ExtractBEInt<uint64_t>(),
                 return ParseState::kNeedsMoreData);
    if (payload_length & kPayloadLength64MSB) {
      return ParseState::kInvalid;
    }
  }
  if (control && payload_length > kMaxControlPayloadLength) {
    return ParseState::kInvalid;
  }

  header->masked = b1 & kMaskBit;
  if (header->masked) {
    PX_ASSIGN_OR(header->masking_key, decoder->ExtractString(kMaskingKeySize),
                 return ParseState::kNeedsMoreData);
  }
  header->rsv = (b0 & kRsvBits) >> kRsvShift;
  header->opcode = opcode.value();
  header->payload_length = payload_length;
  return ParseState::kSuccess;
}

DirectionState* Direction(message_type_t type, StateWrapper* state) {
  if (state == nullptr) {
    return nullptr;
  }
  return type == message_type_t::kRequest ? &state->send : &state->recv;
}

ParseState CheckHeaderAt(message_type_t type, std::string_view buf, bool may_set_rsv1,
                         uint64_t* frame_size) {
  BinaryDecoder decoder(buf);
  Header header;
  ParseState s = ParseHeader(&decoder, may_set_rsv1, &header);
  if (s != ParseState::kSuccess) {
    return s;
  }
  if (header.masked != (type == message_type_t::kRequest)) {
    return ParseState::kInvalid;
  }
  *frame_size = buf.size() - decoder.BufSize() + header.payload_length;
  return ParseState::kSuccess;
}

// Removes the masking from a part of a payload that starts at the given position of the payload.
void Unmask(std::string_view masking_key, uint64_t payload_pos, std::string* payload) {
  for (size_t i = 0; i < payload->size(); ++i) {
    (*payload)[i] ^= masking_key[(payload_pos + i) % kMaskingKeySize];
  }
}

// Bytes that were not captured are zeros in the stream (see
// SocketDataEvent::ExtractFillerEvent()), and a direction is told where they are among the bytes
// that it parses. This is how many bytes there are from the first of the given bytes to the end
// of the first such zeros that begin among the first `size` of them, or zero if there are none.
size_t ThroughUncaptured(const DirectionState& direction, std::string_view buf, size_t size) {
  if (direction.parse_size < buf.size()) {
    return 0;
  }
  const size_t offset = direction.parse_size - buf.size();
  for (const auto& [begin, end] : direction.uncaptured) {
    if (begin < offset + size && offset < end) {
      return std::min(end - offset, buf.size());
    }
  }
  return 0;
}

// Drops what a direction knows about the frame that it is in the middle of.
void LoseFrame(DirectionState* direction) {
  direction->keep = 0;
  direction->skip = 0;
  direction->lost = false;
  direction->gap = true;
}

// Parses what is there of the rest of the frame that a direction is in the middle of.
ParseState ParseFrameRest(std::string_view* buf, Frame* frame, DirectionState* direction) {
  if (direction->keep == 0) {
    const size_t skipped = std::min<uint64_t>(direction->skip, buf->size());
    buf->remove_prefix(skipped);
    direction->skip -= skipped;
    return ParseState::kIgnored;
  }

  const size_t size = std::min<uint64_t>(direction->keep, buf->size());
  *frame = direction->frame;
  frame->payload.assign(buf->substr(0, size));
  if (frame->masked) {
    Unmask(direction->masking_key, direction->payload_pos, &frame->payload);
  }
  direction->payload_pos += size;
  direction->keep -= size;
  frame->first = false;
  frame->last = direction->keep == 0;
  frame->incomplete = direction->lost;
  direction->lost = false;
  buf->remove_prefix(size);
  return ParseState::kSuccess;
}

bool IsFrameBoundary(message_type_t type, std::string_view buf, size_t pos, bool may_set_rsv1) {
  uint64_t frame_size = 0;
  if (CheckHeaderAt(type, buf.substr(pos), may_set_rsv1, &frame_size) != ParseState::kSuccess) {
    return false;
  }
  const size_t remaining = buf.size() - pos;
  if (frame_size >= remaining) {
    return frame_size == remaining;
  }
  uint64_t next_frame_size = 0;
  return CheckHeaderAt(type, buf.substr(pos + frame_size), may_set_rsv1, &next_frame_size) !=
         ParseState::kInvalid;
}

}  // namespace

size_t PayloadLimitBytes(const StateWrapper* state) {
  size_t limit = FLAGS_websocket_payload_limit_bytes;
  if (state != nullptr && IsK8sChannelProtocol(state->global.subprotocol)) {
    limit = kK8sChannelPayloadLimitBytes;
  }
  if (FLAGS_stirling_websocket_reconstruct_messages) {
    limit = std::max<size_t>(limit, FLAGS_websocket_reconstruction_limit_bytes);
  }
  return limit;
}

Inflation InflationOf(message_type_t type, const StateWrapper& state) {
  if (!FLAGS_stirling_websocket_reconstruct_messages) {
    return Inflation::kNone;
  }
  const DeflateParams params = ParseDeflateParams(state.global.extensions);
  if (!params.negotiated) {
    return Inflation::kNone;
  }
  const bool request = type == message_type_t::kRequest;
  if (request ? params.client_no_context_takeover : params.server_no_context_takeover) {
    return Inflation::kPerMessage;
  }
  // With context takeover, a message is deflated with the window that the messages before it
  // left behind, so that none can be inflated once compressed bytes were lost.
  const DirectionState& direction = request ? state.send : state.recv;
  return direction.deflate_stream_broken ? Inflation::kNone : Inflation::kStream;
}

void HandleUncapturedBytes(Frame* frame, size_t offset) {
  // The object holds the header of its frame, if the frame starts with it, and a part of the
  // payload. What the parser passed over after that does not count.
  const size_t held = (frame->first ? frame->header_size : 0) + frame->payload.size();
  frame->incomplete = frame->incomplete || offset < held;
}

void HandleStreamGap(message_type_t type, StateWrapper* state, size_t size) {
  DirectionState* direction = Direction(type, state);
  if (direction == nullptr) {
    return;
  }
  direction->before_gap = false;
  // Where a frame ends is known once its header was parsed. Lost bytes that are all its own
  // leave the parser where it is in the frame; other lost bytes held headers.
  if (size == 0 || size > direction->keep + direction->skip) {
    LoseFrame(direction);
    return;
  }
  const uint64_t kept = std::min<uint64_t>(size, direction->keep);
  direction->keep -= kept;
  direction->skip -= size - kept;
  direction->payload_pos += kept;
  if (kept == 0) {
    return;
  }
  if (direction->keep > 0) {
    direction->lost = true;
  } else if (!IsControl(direction->frame.opcode)) {
    // No part of the frame is left to tell that the frame is not whole: the next frame does.
    direction->gap = true;
  }
}

void HandleBytesBeforeGap(message_type_t type, StateWrapper* state) {
  DirectionState* direction = Direction(type, state);
  if (direction != nullptr) {
    direction->before_gap = true;
  }
}

void HandleUncapturedRanges(message_type_t type, StateWrapper* state, size_t size,
                            const std::vector<std::pair<size_t, size_t>>& ranges) {
  DirectionState* direction = Direction(type, state);
  if (direction != nullptr) {
    direction->parse_size = size;
    direction->uncaptured = ranges;
  }
}

}  // namespace websocket

template <>
ParseState ParseFrame(message_type_t type, std::string_view* buf, websocket::Frame* frame,
                      websocket::StateWrapper* state) {
  websocket::DirectionState* direction = websocket::Direction(type, state);
  if (direction != nullptr && (direction->keep > 0 || direction->skip > 0)) {
    return websocket::ParseFrameRest(buf, frame, direction);
  }

  // No frame is found among bytes that were not captured: they are passed over, and the frames
  // that were among them are lost.
  constexpr size_t kFirstByte = 1;
  if (direction != nullptr) {
    const size_t lost = websocket::ThroughUncaptured(*direction, *buf, kFirstByte);
    if (lost > 0) {
      buf->remove_prefix(lost);
      websocket::LoseFrame(direction);
      return ParseState::kIgnored;
    }
  }

  BinaryDecoder decoder(*buf);
  websocket::Header header;
  ParseState s = websocket::ParseHeader(&decoder, websocket::MaySetRsv1(state), &header);
  if (s != ParseState::kSuccess) {
    return s;
  }
  // Neither does a header say anything about its frame if not all of it was captured.
  if (direction != nullptr) {
    const size_t header_size = buf->size() - decoder.BufSize();
    const size_t lost = websocket::ThroughUncaptured(*direction, *buf, header_size);
    if (lost > 0) {
      buf->remove_prefix(lost);
      websocket::LoseFrame(direction);
      return ParseState::kIgnored;
    }
  }
  // After a gap, bytes are only taken for a frame if they are masked the way the frames of their
  // direction are (RFC 6455, section 5.1).
  const bool after_gap = direction != nullptr && direction->gap;
  if (after_gap && header.masked != (type == message_type_t::kRequest)) {
    return ParseState::kInvalid;
  }

  uint64_t kept = header.payload_length;
  if (direction != nullptr) {
    const bool control = websocket::IsControl(header.opcode);
    if (!control && header.opcode != websocket::Opcode::kContinuation) {
      direction->compressed = header.rsv & (websocket::kRsv1Bit >> websocket::kRsvShift);
    }
    // A compressed message is inflated in full, or else the messages after it cannot be inflated.
    const bool inflated = !control && direction->compressed &&
                          websocket::InflationOf(type, *state) != websocket::Inflation::kNone;
    if (!inflated) {
      kept = std::min<uint64_t>(kept, websocket::PayloadLimitBytes(state));
    }
  }
  // Before lost bytes, what is there of a frame is all that comes of it in one piece.
  const bool whole = direction == nullptr ||
                     (kept <= websocket::kMaxWholeFramePayloadBytes && !direction->before_gap);
  if (whole && decoder.BufSize() < kept) {
    return ParseState::kNeedsMoreData;
  }
  const size_t size = std::min<uint64_t>(kept, decoder.BufSize());
  PX_ASSIGN_OR(std::string_view payload, decoder.ExtractString(size),
               return ParseState::kNeedsMoreData);

  frame->fin = header.fin;
  frame->rsv = header.rsv;
  frame->opcode = header.opcode;
  frame->masked = header.masked;
  frame->payload_length = header.payload_length;
  frame->header_size = buf->size() - decoder.BufSize() - size;
  frame->payload.assign(payload);
  frame->first = true;
  frame->last = size == kept;
  frame->after_gap = after_gap;
  frame->incomplete = false;
  if (header.masked) {
    websocket::Unmask(header.masking_key, 0, &frame->payload);
  }

  // What follows the kept part of the payload is not kept.
  const uint64_t not_kept = header.payload_length - kept;
  const size_t skipped = frame->last ? std::min<uint64_t>(not_kept, decoder.BufSize()) : 0;
  buf->remove_prefix(buf->size() - decoder.BufSize() + skipped);
  if (direction != nullptr) {
    direction->keep = kept - size;
    direction->skip = not_kept - skipped;
    direction->gap = false;
    if (direction->keep > 0) {
      direction->frame = *frame;
      direction->frame.payload.clear();
      direction->frame.after_gap = false;
      direction->masking_key.assign(header.masking_key);
      direction->payload_pos = size;
    }
  }
  return ParseState::kSuccess;
}

template <>
size_t FindFrameBoundary<websocket::Frame>(message_type_t type, std::string_view buf,
                                           size_t start_pos, websocket::StateWrapper* state) {
  websocket::DirectionState* direction = websocket::Direction(type, state);
  if (direction != nullptr) {
    websocket::LoseFrame(direction);
  }
  const bool may_set_rsv1 = websocket::MaySetRsv1(state);
  for (size_t pos = start_pos; pos < buf.size(); ++pos) {
    if (websocket::IsFrameBoundary(type, buf, pos, may_set_rsv1)) {
      return pos;
    }
  }
  return std::string_view::npos;
}

}  // namespace protocols
}  // namespace stirling
}  // namespace px
