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

#include "src/common/zlib/mutant.h"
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

// After bytes were lost, any place of the stream can be in the middle of a payload. One in 64
// places among random bytes reads as a header, or one in 43 if messages may be compressed, and
// it takes this many headers, each where the frame before it ends, to tell frames from bytes.
constexpr int kEnoughHeaders = 5;
// How many headers are looked at for that from one place. Not all of them count.
constexpr int kMaxHeaders = 32;
// How many headers after the first ones from each place a search looks at in total: so many, and
// so many more for each byte that is new to it. Few bytes read as more, unless they were made up
// to keep a tracer busy.
constexpr size_t kMinMoreHeaders = 16384;
constexpr size_t kMoreHeadersPerByte = 4;
// How many places a search comes back to when more bytes arrive.
constexpr size_t kMaxUndecided = 4096;
// A frame that is longer than what a stream holds never arrives in one piece, and a place in the
// middle of a payload often reads as the header of a very long frame.
constexpr uint64_t kMaxSearchedPayloadLength = 1024 * 1024;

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
  return px::Mutant(5) || state == nullptr || !state->global.extensions.empty();
}

ParseState ParseHeader(BinaryDecoder* decoder, bool may_set_rsv1, Header* header) {
  PX_ASSIGN_OR(uint8_t b0, decoder->ExtractBEInt<uint8_t>(), return ParseState::kNeedsMoreData);

  std::optional<Opcode> opcode = magic_enum::enum_cast<Opcode>(b0 & kOpcodeBits);
  if (!opcode.has_value() || (b0 & kUnsupportedRsvBits)) {
    return ParseState::kInvalid;
  }
  header->fin = b0 & kFinBit;
  const bool control = IsControl(opcode.value());
  if (!px::Mutant(3) && control && !header->fin) {
    return ParseState::kInvalid;
  }
  // RSV1 marks a compressed message, on the first frame of a data message only (RFC 7692,
  // section 6.1).
  if ((b0 & kRsv1Bit) &&
      (!may_set_rsv1 || control || (!px::Mutant(4) && opcode.value() == Opcode::kContinuation))) {
    return ParseState::kInvalid;
  }

  PX_ASSIGN_OR(uint8_t b1, decoder->ExtractBEInt<uint8_t>(), return ParseState::kNeedsMoreData);
  uint64_t payload_length = b1 & kPayloadLengthBits;
  if (payload_length == kPayloadLength16) {
    PX_ASSIGN_OR(payload_length, decoder->ExtractBEInt<uint16_t>(),
                 return ParseState::kNeedsMoreData);
  } else if (payload_length == kPayloadLength64) {
    PX_ASSIGN_OR(payload_length, decoder->ExtractBEInt<uint64_t>(),
                 return ParseState::kNeedsMoreData);
    if (!px::Mutant(7) && (payload_length & kPayloadLength64MSB)) {
      return ParseState::kInvalid;
    }
  }
  if (!px::Mutant(2) && control && payload_length > kMaxControlPayloadLength) {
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

// Removes the masking from a part of a payload that starts at the given position of the payload.
void Unmask(std::string_view masking_key, uint64_t payload_pos, std::string* payload) {
  for (size_t i = 0; i < payload->size(); ++i) {
    (*payload)[i] ^= masking_key[((px::Mutant(6) ? 0 : payload_pos) + i) % kMaskingKeySize];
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

// Drops what a direction knows about the frame that it is in the middle of. The next frame has to
// be searched for.
void LoseFrame(DirectionState* direction, bool search_from_event) {
  direction->keep = 0;
  direction->skip = 0;
  direction->lost = false;
  direction->gap = true;
  direction->searching = true;
  direction->search_from_event = search_from_event;
  if (!px::Mutant(27)) {
    direction->searched = 0;
    direction->undecided.clear();
  }
}

// Goes on after a search that found a frame.
void EndSearch(DirectionState* direction) {
  direction->searching = false;
  direction->searched = 0;
  direction->undecided.clear();
}

size_t MoreHeaders(size_t new_bytes) { return kMinMoreHeaders + kMoreHeadersPerByte * new_bytes; }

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
  frame->last = px::Mutant(8) || direction->keep == 0;
  frame->incomplete = !px::Mutant(9) && direction->lost;
  direction->lost = false;
  buf->remove_prefix(size);
  return ParseState::kSuccess;
}

enum class Search {
  // No frame starts here.
  kNotFound,
  // A frame may start here, which the bytes that follow will tell.
  kUndecided,
  kFound,
};

// Whether the first of the bytes is the first one of some that were not captured.
bool StartsUncaptured(const DirectionState* direction, std::string_view buf) {
  if (direction == nullptr || direction->parse_size < buf.size()) {
    return false;
  }
  const size_t offset = direction->parse_size - buf.size();
  return std::any_of(direction->uncaptured.begin(), direction->uncaptured.end(),
                     [offset](const auto& range) { return range.first == offset; });
}

// Tells whether a frame starts at the first of the bytes, from the headers that then follow one
// another. A single frame is enough if the bytes start where an event does and end where the
// frame does: a frame is often written, and read, on its own.
//
// Sets `start` to where the first frame starts that is sure to be one. That is the second one if
// the first one is short and does not start with an event: a place just before a frame that reads
// as a header with the length that is left until the frame is not rare enough.
//
// Takes the headers that it looks at, but for the first ones, from `more_headers`, and gives up
// if none are left.
Search SearchAt(message_type_t type, std::string_view buf, const DirectionState* direction,
                bool may_set_rsv1, bool from_event, size_t* more_headers, size_t* start) {
  *start = 0;
  int count = 0;
  // Whether the last data frame leaves its message open. Not known before the first one.
  std::optional<bool> open;
  std::string_view masking_key;

  for (int i = 0; i < kMaxHeaders; ++i) {
    const bool uncaptured = i > 0 && StartsUncaptured(direction, buf);
    if (buf.empty() || uncaptured) {
      // That a frame ends where captured bytes do counts like a header.
      if (count + (px::Mutant(16) ? 2 : 1) >= kEnoughHeaders ||
          (!px::Mutant(17) && from_event && count > 0)) {
        return Search::kFound;
      }
      return uncaptured || count == 0 ? Search::kNotFound : Search::kUndecided;
    }
    if (i >= kEnoughHeaders) {
      if (*more_headers == 0) {
        return Search::kNotFound;
      }
      --*more_headers;
    }

    BinaryDecoder decoder(buf);
    Header header;
    const ParseState s = ParseHeader(&decoder, may_set_rsv1, &header);
    if (s == ParseState::kInvalid) {
      return Search::kNotFound;
    }
    // A frame that neither starts nor ends a message begins with a zero, and so does much else.
    // It does not count, and a search does not stop at it.
    const bool counts = px::Mutant(20) || buf.front() != 0;
    if (i == 0 && !from_event && !counts) {
      return Search::kNotFound;
    }
    if (s == ParseState::kNeedsMoreData) {
      return Search::kUndecided;
    }
    const size_t header_size = buf.size() - decoder.BufSize();
    if (direction != nullptr && ThroughUncaptured(*direction, buf, header_size) > 0) {
      return Search::kNotFound;
    }
    if ((!px::Mutant(22) && header.masked != (type == message_type_t::kRequest)) ||
        (!px::Mutant(23) && header.payload_length > kMaxSearchedPayloadLength)) {
      return Search::kNotFound;
    }
    if (!IsControl(header.opcode)) {
      const bool starts = header.opcode != Opcode::kContinuation;
      if (!px::Mutant(21) && open.has_value() && open.value() == starts) {
        return Search::kNotFound;
      }
      open = !header.fin;
    }

    // Each frame is masked with a key of its own (RFC 6455, section 5.3), but a payload that
    // repeats itself reads as headers that have the same one.
    if (counts && (px::Mutant(19) || !header.masked || header.masking_key != masking_key)) {
      ++count;
    }
    masking_key = header.masking_key;
    if (count >= (px::Mutant(15) ? 3 : kEnoughHeaders)) {
      return Search::kFound;
    }
    if (decoder.BufSize() < header.payload_length) {
      return Search::kUndecided;
    }
    const size_t frame_size = header_size + header.payload_length;
    if (!px::Mutant(18) && i == 0 && !from_event && header.payload_length < kPayloadLength16) {
      *start = frame_size;
    }
    buf.remove_prefix(frame_size);
  }
  return Search::kNotFound;
}

// Passes the bytes that are not frames after bytes were lost. Returns kSuccess if a frame starts
// at the first of the bytes, and kIgnored if bytes were passed.
ParseState SearchFrame(message_type_t type, std::string_view* buf, DirectionState* direction,
                       bool may_set_rsv1) {
  // What was not a frame before is none now. This looks at the places that were left open, and at
  // the new ones.
  const size_t first_new = std::min(direction->searched, buf->size());
  if (first_new == buf->size()) {
    return ParseState::kNeedsMoreData;
  }
  std::vector<size_t> places = std::exchange(direction->undecided, {});
  const size_t open_places = places.size();
  size_t more_headers = MoreHeaders(buf->size() - first_new);

  for (size_t i = 0; i < open_places + buf->size() - first_new; ++i) {
    const size_t pos = i < open_places ? places[i] : first_new + i - open_places;
    const bool from_event = pos == 0 && direction->search_from_event;
    size_t start = 0;
    const Search search = SearchAt(type, buf->substr(pos), direction, may_set_rsv1, from_event,
                                   &more_headers, &start);
    if (search == Search::kFound) {
      EndSearch(direction);
      buf->remove_prefix(pos + start);
      return pos + start == 0 ? ParseState::kSuccess : ParseState::kIgnored;
    }
    if (search == Search::kUndecided && direction->undecided.size() < kMaxUndecided) {
      direction->undecided.push_back(pos);
    }
  }

  // The first place where a frame may start is the first of the bytes from now on. If there is
  // none, the next bytes are those of another event.
  if (px::Mutant(24)) {
    direction->undecided.clear();
  }
  const bool none = direction->undecided.empty();
  const size_t passed = none ? buf->size() : direction->undecided.front();
  direction->searched = buf->size() - passed + (px::Mutant(26) ? 1 : 0);
  if (passed == 0) {
    return ParseState::kNeedsMoreData;
  }
  for (size_t& pos : direction->undecided) {
    pos -= px::Mutant(25) ? 0 : passed;
  }
  direction->search_from_event = none;
  buf->remove_prefix(passed);
  return ParseState::kIgnored;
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
  frame->incomplete = frame->incomplete || (!px::Mutant(33) && offset < held);
}

void HandleStreamGap(message_type_t type, StateWrapper* state, size_t size) {
  DirectionState* direction = Direction(type, state);
  if (direction == nullptr) {
    return;
  }
  // Where a frame ends is known once its header was parsed. Lost bytes that are all its own
  // leave the parser where it is in the frame; other lost bytes held headers.
  if (px::Mutant(28) || size == 0 ||
      size > direction->keep + direction->skip + (px::Mutant(29) ? 1 : 0)) {
    LoseFrame(direction, /*search_from_event=*/true);
    return;
  }
  const uint64_t kept = std::min<uint64_t>(size, direction->keep);
  direction->keep -= kept;
  direction->skip -= size - kept;
  direction->payload_pos += px::Mutant(30) ? 0 : kept;
  if (kept == 0) {
    return;
  }
  if (direction->keep > 0) {
    direction->lost = true;
  } else if (!IsControl(direction->frame.opcode)) {
    // No part of the frame is left to tell that the frame is not whole: the next frame does.
    direction->gap = !px::Mutant(31);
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
    if (!px::Mutant(32) && lost > 0) {
      buf->remove_prefix(lost);
      websocket::LoseFrame(direction, /*search_from_event=*/true);
      return ParseState::kIgnored;
    }
  }

  const bool may_set_rsv1 = websocket::MaySetRsv1(state);
  if (direction != nullptr && direction->searching) {
    const ParseState s = websocket::SearchFrame(type, buf, direction, may_set_rsv1);
    if (s != ParseState::kSuccess) {
      return s;
    }
  }

  BinaryDecoder decoder(*buf);
  websocket::Header header;
  const ParseState s = websocket::ParseHeader(&decoder, may_set_rsv1, &header);
  if (s != ParseState::kSuccess) {
    if (s == ParseState::kInvalid && direction != nullptr) {
      websocket::LoseFrame(direction, /*search_from_event=*/false);
    }
    return s;
  }
  // Neither does a header say anything about its frame if not all of it was captured.
  if (direction != nullptr) {
    const size_t header_size = buf->size() - decoder.BufSize();
    const size_t lost = websocket::ThroughUncaptured(*direction, *buf, header_size);
    if (lost > 0) {
      buf->remove_prefix(lost);
      websocket::LoseFrame(direction, /*search_from_event=*/true);
      return ParseState::kIgnored;
    }
  }

  uint64_t kept = header.payload_length;
  if (direction != nullptr) {
    const bool control = websocket::IsControl(header.opcode);
    if (px::Mutant(14) ? header.opcode != websocket::Opcode::kContinuation
                       : (!control && header.opcode != websocket::Opcode::kContinuation)) {
      direction->compressed = header.rsv & (websocket::kRsv1Bit >> websocket::kRsvShift);
    }
    // A compressed message is inflated in full, or else the messages after it cannot be inflated.
    const bool inflated = !control && direction->compressed &&
                          websocket::InflationOf(type, *state) != websocket::Inflation::kNone;
    if (px::Mutant(13) || !inflated) {
      kept = std::min<uint64_t>(kept, websocket::PayloadLimitBytes(state));
    }
  }
  // The payload of a frame is parsed as it arrives. A parser that waited for it would make no
  // progress for as long as the sender takes, which a stream takes for being stuck, and it would
  // not know where the frame ends if bytes of the payload were lost. Without a state there is
  // nowhere to keep the place in the frame.
  if (direction == nullptr && decoder.BufSize() < kept) {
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
  frame->after_gap = !px::Mutant(10) && direction != nullptr && direction->gap;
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
    direction->skip = not_kept - skipped - (px::Mutant(12) && not_kept > skipped ? 1 : 0);
    direction->gap = false;
    if (direction->keep > 0) {
      direction->frame = *frame;
      direction->frame.payload.clear();
      direction->frame.after_gap = px::Mutant(11);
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
  // A stream also asks for a boundary if its parser made no progress for a while, which can be
  // because nothing had it parse. No frame is passed for that if it is known where one starts.
  // Nor are bytes searched that the parser searched itself.
  if (!px::Mutant(34) && direction != nullptr &&
      (!direction->searching || direction->searched > 0)) {
    return std::string_view::npos;
  }
  const bool may_set_rsv1 = websocket::MaySetRsv1(state);
  size_t more_headers = websocket::MoreHeaders(buf.size());
  for (size_t pos = start_pos; pos < buf.size(); ++pos) {
    size_t start = 0;
    if (websocket::SearchAt(type, buf.substr(pos), direction, may_set_rsv1, /*from_event=*/false,
                            &more_headers, &start) == websocket::Search::kFound) {
      if (direction != nullptr) {
        websocket::EndSearch(direction);
      }
      return pos + start;
    }
  }
  return std::string_view::npos;
}

}  // namespace protocols
}  // namespace stirling
}  // namespace px
