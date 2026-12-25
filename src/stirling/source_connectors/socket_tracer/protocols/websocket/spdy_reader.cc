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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_reader.h"

#include <algorithm>
#include <optional>
#include <utility>

#include <absl/strings/match.h>

#include "src/common/base/base.h"
#include "src/common/zlib/mutant.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_dictionary.h"
#include "src/stirling/utils/binary_decoder.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

// A frame begins with two words of 32 bits (section 2.2). The first bit says whether the frame is
// a control frame. The first word of a control frame holds the version and the type of the frame,
// the one of a data frame the id of its stream. The second word holds the flags and the number of
// bytes that follow it.
constexpr size_t kFrameHeaderSize = 8;
constexpr uint32_t kControlBit = 0x80000000;
constexpr uint32_t kVersionShift = 16;
constexpr uint32_t kVersionBits = 0x7fff;
constexpr uint32_t kTypeBits = 0xffff;
constexpr uint32_t kStreamIdBits = 0x7fffffff;
constexpr uint32_t kFlagsShift = 24;
constexpr uint32_t kLengthBits = 0xffffff;
// "This document describes SPDY version 3.1, which is represented as version 3."
constexpr uint32_t kVersion = 3;
constexpr std::string_view kControlFrameStart("\x80\x03", 2);

// The types of control frames (section 2.6).
constexpr uint16_t kSynStream = 1;
constexpr uint16_t kSynReply = 2;
constexpr uint16_t kRstStream = 3;
constexpr uint16_t kSettings = 4;
constexpr uint16_t kPing = 6;
constexpr uint16_t kGoAway = 7;
constexpr uint16_t kHeaders = 8;
constexpr uint16_t kWindowUpdate = 9;

constexpr uint8_t kFlagFin = 0x01;
constexpr uint8_t kFlagUnidirectional = 0x02;

// What comes before the headers in a SYN_STREAM frame (the ids of the stream and of the stream
// that it is associated to, the priority and the slot), and in a SYN_REPLY or HEADERS frame (the
// id of the stream).
constexpr size_t kSynStreamFixedSize = 10;
constexpr size_t kStreamIdSize = 4;

// A control frame that is longer than this is passed over.
constexpr size_t kMaxControlFrameSize = 64 * 1024;
// Once the reader lost track, a longer data frame than this says that it goes on in a wrong place.
// Peers send frames of a buffer of theirs, while a length that is read from other bytes can be any
// number of 24 bits, and the reader would take all that follows for the data of that frame.
constexpr size_t kMaxDataFrameSizeAfterLoss = 1024 * 1024;
// The headers of a frame are not read if they inflate to more than this.
constexpr size_t kMaxHeadersSize = 64 * 1024;

// The size of the shortest frame of a type. No frame of an unknown type is expected.
std::optional<size_t> MinControlFrameSize(uint16_t type) {
  switch (type) {
    case kSynStream:
      return kSynStreamFixedSize;
    case kSynReply:
    case kHeaders:
    case kSettings:
    case kPing:
      return 4;
    case kRstStream:
    case kGoAway:
    case kWindowUpdate:
      return 8;
    default:
      return std::nullopt;
  }
}

// Whether bytes that read as the header of a control frame are taken for one where nothing else
// says that a frame begins. The payload of a data frame can begin with the same bytes, but it
// seldom goes on with a length that the type allows (sections 2.6.3 to 2.6.8).
bool ShowsControlFrame(uint16_t type, size_t size) {
  constexpr size_t kSettingSize = 8;
  switch (type) {
    case kPing:
      return size == 4;
    case kRstStream:
    case kGoAway:
    case kWindowUpdate:
      return size == 8;
    case kSettings:
      return size <= kMaxControlFrameSize && size % kSettingSize == sizeof(uint32_t);
    default:
      return size <= kMaxControlFrameSize;
  }
}

// The word of 32 bits that the given bytes begin with. The numbers of a frame are sent with their
// most significant byte first (section 2.2).
uint32_t Word(std::string_view bytes) {
  uint32_t word = 0;
  for (size_t i = 0; i < sizeof(uint32_t); ++i) {
    word = (word << 8) | static_cast<uint8_t>(bytes[i]);
  }
  return word;
}

std::string_view Dictionary() {
  return std::string_view(reinterpret_cast<const char*>(kSpdyHeaderDictionary),
                          sizeof(kSpdyHeaderDictionary));
}

}  // namespace

SpdyReader::SpdyReader() : inflater_(zlib::StreamInflater::Format::kZlib, Dictionary()) {}

void SpdyReader::Read(std::string_view bytes, const Callback& callback) {
  if (!synced_) {
    if (!absl::StartsWith(bytes, kControlFrameStart)) {
      return;
    }
    synced_ = true;
    after_loss_ = true;
  }

  while (synced_ && !bytes.empty()) {
    if (left_ > 0) {
      const size_t size = std::min(left_, bytes.size());
      TakeBody(bytes.substr(0, size), 0, callback);
      bytes.remove_prefix(size);
      continue;
    }
    const size_t size = std::min(kFrameHeaderSize - header_.size(), bytes.size());
    header_.append(bytes.substr(0, size));
    bytes.remove_prefix(size);
    if (header_.size() == kFrameHeaderSize) {
      StartFrame(callback);
      header_.clear();
    }
  }
}

void SpdyReader::Lose(size_t size, const Callback& callback) {
  if (!synced_ || size == 0) {
    return;
  }
  // Behind bytes that held a header, or a part of one, there is no telling where a frame begins.
  if (!header_.empty() || size > left_ - (px::Mutant(76) && left_ > 0 ? 1 : 0)) {
    LoseTrack();
    return;
  }
  TakeBody({}, size, callback);
}

void SpdyReader::LoseTrack() {
  // Without a frame since the last time, there was nothing to follow.
  if (synced_ && (px::Mutant(49) || !after_loss_)) {
    ++losses_;
  }
  synced_ = false;
  header_.clear();
  left_ = 0;
  body_.clear();
  // The lost bytes can have held headers, which the headers after them build on.
  headers_ok_ = px::Mutant(75);
}

void SpdyReader::StartFrame(const Callback& callback) {
  const uint32_t first_word = Word(header_);
  const uint32_t second_word = Word(std::string_view(header_).substr(sizeof(uint32_t)));
  flags_ = static_cast<uint8_t>(second_word >> kFlagsShift);
  left_ = second_word & kLengthBits;
  control_ = first_word & kControlBit;

  if (!control_) {
    if (!px::Mutant(50) && losses_ > 0 && left_ > kMaxDataFrameSizeAfterLoss) {
      LoseTrack();
      return;
    }
    stream_id_ = first_word & kStreamIdBits;
    first_ = true;
    if (left_ == 0) {
      EmitData({}, 0, callback);
    }
    return;
  }

  type_ = static_cast<uint16_t>(first_word & kTypeBits);
  const std::optional<size_t> min_size = MinControlFrameSize(type_);
  if (((first_word >> kVersionShift) & kVersionBits) != kVersion || !min_size.has_value() ||
      left_ < min_size.value() ||
      (!px::Mutant(74) && after_loss_ && !ShowsControlFrame(type_, left_))) {
    LoseTrack();
    return;
  }
  after_loss_ = false;
  body_.clear();
  body_kept_ = left_ <= kMaxControlFrameSize;
}

void SpdyReader::TakeBody(std::string_view piece, size_t lost, const Callback& callback) {
  left_ -= piece.size() + lost;
  if (!control_) {
    EmitData(piece, lost, callback);
    return;
  }
  body_kept_ = body_kept_ && lost == 0;
  if (body_kept_) {
    body_.append(piece);
  }
  if (left_ == 0) {
    FinishControlFrame(callback);
  }
}

void SpdyReader::EmitData(std::string_view piece, size_t lost, const Callback& callback) {
  SpdyEvent event;
  event.type = SpdyEvent::Type::kData;
  event.stream_id = stream_id_;
  event.fin = (px::Mutant(77) || left_ == 0) && (flags_ & kFlagFin);
  event.first = first_;
  event.data = piece;
  event.lost = lost;
  first_ = false;
  callback(event);
}

void SpdyReader::FinishControlFrame(const Callback& callback) {
  const bool has_headers = type_ == kSynStream || type_ == kSynReply || type_ == kHeaders;
  if (!body_kept_) {
    // Headers that were not read leave the headers after them unreadable.
    headers_ok_ = headers_ok_ && !has_headers;
    return;
  }

  SpdyEvent event;
  event.stream_id = Word(body_) & kStreamIdBits;
  event.fin = flags_ & kFlagFin;
  switch (type_) {
    case kSynStream:
      event.type = SpdyEvent::Type::kOpen;
      event.unidirectional = flags_ & kFlagUnidirectional;
      event.has_headers =
          ReadHeaders(std::string_view(body_).substr(kSynStreamFixedSize), &event.headers);
      callback(event);
      break;
    case kSynReply:
    case kHeaders: {
      std::map<std::string, std::string> headers;
      ReadHeaders(std::string_view(body_).substr(kStreamIdSize), &headers);
      // A side can end its part of a stream without a data frame.
      if (event.fin) {
        event.type = SpdyEvent::Type::kData;
        callback(event);
      }
      break;
    }
    case kRstStream:
      event.type = SpdyEvent::Type::kReset;
      event.fin = false;
      callback(event);
      break;
    default:
      // The other frames are about the connection, and not about what its streams carry.
      break;
  }
}

bool SpdyReader::ReadHeaders(std::string_view block, std::map<std::string, std::string>* headers) {
  if (!headers_ok_) {
    return false;
  }
  std::string plain;
  // The time is not known here: the allowance grows with the bytes alone.
  allowance_.Grow(/*timestamp_ns=*/0, block.size());
  const size_t max_size = std::min(kMaxHeadersSize, allowance_.left());
  const bool inflated = inflater_.Inflate(block, max_size, kMaxHeadersSize, &plain).ok();
  allowance_.Spend(px::Mutant(45) ? 0 : inflater_.last_size());
  if (!inflated) {
    headers_ok_ = false;
    return false;
  }

  // The number of headers, and for each one the length of its name, the name, the length of its
  // value and the value. The numbers have 32 bits (section 2.6.10).
  // Headers that end before the last of them are not shown in part.
  std::map<std::string, std::string> found;
  BinaryDecoder decoder(plain);
  PX_ASSIGN_OR(const uint32_t count, decoder.ExtractBEInt<uint32_t>(), return false);
  for (uint32_t i = 0; i < count; ++i) {
    PX_ASSIGN_OR(const uint32_t name_size, decoder.ExtractBEInt<uint32_t>(), return false);
    PX_ASSIGN_OR(std::string_view name, decoder.ExtractString(name_size), return false);
    PX_ASSIGN_OR(const uint32_t value_size, decoder.ExtractBEInt<uint32_t>(), return false);
    PX_ASSIGN_OR(std::string_view value, decoder.ExtractString(value_size), return false);
    found[std::string(name)] = std::string(value);
  }
  *headers = std::move(found);
  return true;
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
