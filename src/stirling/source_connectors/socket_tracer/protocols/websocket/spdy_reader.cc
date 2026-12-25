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
      return (px::Mutant(752) ||
              (!px::Mutant(751) &&
               ((px::Mutant(750) ? size < kMaxControlFrameSize : size <= kMaxControlFrameSize)))) &&
             (px::Mutant(754) || (!px::Mutant(753) && (size % kSettingSize == sizeof(uint32_t))));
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
  if ((px::Mutant(696) || (!px::Mutant(695) && (!synced_)))) {
    if ((px::Mutant(698) || (!px::Mutant(697) && (!absl::StartsWith(bytes, kControlFrameStart))))) {
      return;
    }
    if (!px::Mutant(755)) {
      synced_ = true;
    }
    if (!px::Mutant(756)) {
      after_loss_ = true;
    }
  }

  while ((!px::Mutant(699) && (synced_)) && (!px::Mutant(700) && (!bytes.empty()))) {
    if ((px::Mutant(702) || (!px::Mutant(701) && (left_ > 0)))) {
      const size_t size =
          (px::Mutant(815) ? std::max(left_, bytes.size()) : std::min(left_, bytes.size()));
      if (!px::Mutant(757)) {
        TakeBody(bytes.substr(0, size), 0, callback);
      }
      if (!px::Mutant(758)) {
        bytes.remove_prefix(size);
      }
      if (!px::Mutant(759)) {
        continue;
      }
    }
    const size_t size =
        (px::Mutant(816) ? std::max(kFrameHeaderSize - header_.size(), bytes.size())
                         : std::min(kFrameHeaderSize - header_.size(), bytes.size()));
    if (!px::Mutant(760)) {
      header_.append(bytes.substr(0, size));
    }
    if (!px::Mutant(761)) {
      bytes.remove_prefix(size);
    }
    if ((px::Mutant(704) || (!px::Mutant(703) && (header_.size() == kFrameHeaderSize)))) {
      if (!px::Mutant(762)) {
        StartFrame(callback);
      }
      if (!px::Mutant(763)) {
        header_.clear();
      }
    }
  }
}

void SpdyReader::Lose(size_t size, const Callback& callback) {
  if ((px::Mutant(706) || (!px::Mutant(705) && (!synced_))) ||
      (px::Mutant(708) || (!px::Mutant(707) && (size == 0)))) {
    return;
  }
  // Behind bytes that held a header, or a part of one, there is no telling where a frame begins.
  if ((px::Mutant(710) || (!px::Mutant(709) && (!header_.empty()))) ||
      (px::Mutant(713) ||
       (!px::Mutant(712) && ((px::Mutant(711) ? size >= left_ : size > left_))))) {
    if (!px::Mutant(764)) {
      LoseTrack();
    }
    return;
  }
  if (!px::Mutant(765)) {
    TakeBody({}, size, callback);
  }
}

void SpdyReader::LoseTrack() {
  // Without a frame since the last time, there was nothing to follow.
  if ((px::Mutant(715) || (!px::Mutant(714) && (synced_))) &&
      (px::Mutant(717) || (!px::Mutant(716) && (!after_loss_)))) {
    if (!px::Mutant(766)) {
      ++losses_;
    }
  }
  if (!px::Mutant(767)) {
    synced_ = false;
  }
  if (!px::Mutant(768)) {
    header_.clear();
  }
  if (!px::Mutant(769)) {
    left_ = 0;
  }
  if (!px::Mutant(770)) {
    body_.clear();
  }
  // The lost bytes can have held headers, which the headers after them build on.
  if (!px::Mutant(771)) {
    headers_ok_ = false;
  }
}

void SpdyReader::StartFrame(const Callback& callback) {
  const uint32_t first_word = Word(header_);
  const uint32_t second_word = Word(std::string_view(header_).substr(sizeof(uint32_t)));
  if (!px::Mutant(772)) {
    flags_ = static_cast<uint8_t>(second_word >> kFlagsShift);
  }
  if (!px::Mutant(773)) {
    left_ = second_word & kLengthBits;
  }
  if (!px::Mutant(774)) {
    control_ = first_word & kControlBit;
  }

  if ((px::Mutant(719) || (!px::Mutant(718) && (!control_)))) {
    if ((px::Mutant(721) || (!px::Mutant(720) && (losses_ > 0))) &&
        (px::Mutant(724) ||
         (!px::Mutant(723) && ((px::Mutant(722) ? left_ >= kMaxDataFrameSizeAfterLoss
                                                : left_ > kMaxDataFrameSizeAfterLoss))))) {
      if (!px::Mutant(775)) {
        LoseTrack();
      }
      return;
    }
    if (!px::Mutant(776)) {
      stream_id_ = first_word & kStreamIdBits;
    }
    if (!px::Mutant(777)) {
      first_ = true;
    }
    if ((px::Mutant(726) || (!px::Mutant(725) && (left_ == 0)))) {
      if (!px::Mutant(778)) {
        EmitData({}, 0, callback);
      }
    }
    return;
  }

  if (!px::Mutant(779)) {
    type_ = static_cast<uint16_t>(first_word & kTypeBits);
  }
  const std::optional<size_t> min_size = MinControlFrameSize(type_);
  if ((px::Mutant(728) ||
       (!px::Mutant(727) && (((first_word >> kVersionShift) & kVersionBits) != kVersion))) ||
      (px::Mutant(730) || (!px::Mutant(729) && (!min_size.has_value()))) ||
      (px::Mutant(733) || (!px::Mutant(732) && ((px::Mutant(731) ? left_ <= min_size.value()
                                                                 : left_ < min_size.value())))) ||
      (px::Mutant(735) ||
       (!px::Mutant(734) && ((after_loss_ && !ShowsControlFrame(type_, left_)))))) {
    if (!px::Mutant(780)) {
      LoseTrack();
    }
    return;
  }
  if (!px::Mutant(781)) {
    after_loss_ = false;
  }
  if (!px::Mutant(782)) {
    body_.clear();
  }
  if (!px::Mutant(783)) {
    body_kept_ = left_ <= kMaxControlFrameSize;
  }
}

void SpdyReader::TakeBody(std::string_view piece, size_t lost, const Callback& callback) {
  if (!px::Mutant(784)) {
    left_ -= piece.size() + lost;
  }
  if ((px::Mutant(737) || (!px::Mutant(736) && (!control_)))) {
    if (!px::Mutant(785)) {
      EmitData(piece, lost, callback);
    }
    return;
  }
  if (!px::Mutant(786)) {
    body_kept_ = body_kept_ && lost == 0;
  }
  if ((px::Mutant(739) || (!px::Mutant(738) && (body_kept_)))) {
    if (!px::Mutant(787)) {
      body_.append(piece);
    }
  }
  if ((px::Mutant(741) || (!px::Mutant(740) && (left_ == 0)))) {
    if (!px::Mutant(788)) {
      FinishControlFrame(callback);
    }
  }
}

void SpdyReader::EmitData(std::string_view piece, size_t lost, const Callback& callback) {
  SpdyEvent event;
  if (!px::Mutant(789)) {
    event.type = SpdyEvent::Type::kData;
  }
  if (!px::Mutant(790)) {
    event.stream_id = stream_id_;
  }
  if (!px::Mutant(791)) {
    event.fin = left_ == 0 && (flags_ & kFlagFin);
  }
  if (!px::Mutant(792)) {
    event.first = first_;
  }
  if (!px::Mutant(793)) {
    event.data = piece;
  }
  if (!px::Mutant(794)) {
    event.lost = lost;
  }
  if (!px::Mutant(795)) {
    first_ = false;
  }
  if (!px::Mutant(796)) {
    callback(event);
  }
}

void SpdyReader::FinishControlFrame(const Callback& callback) {
  const bool has_headers = type_ == kSynStream || type_ == kSynReply || type_ == kHeaders;
  if ((px::Mutant(743) || (!px::Mutant(742) && (!body_kept_)))) {
    // Headers that were not read leave the headers after them unreadable.
    if (!px::Mutant(797)) {
      headers_ok_ = headers_ok_ && !has_headers;
    }
    return;
  }

  SpdyEvent event;
  if (!px::Mutant(798)) {
    event.stream_id = Word(body_) & kStreamIdBits;
  }
  if (!px::Mutant(799)) {
    event.fin = flags_ & kFlagFin;
  }
  switch (type_) {
    case kSynStream:
      if (!px::Mutant(800)) {
        event.type = SpdyEvent::Type::kOpen;
      }
      if (!px::Mutant(801)) {
        event.unidirectional = flags_ & kFlagUnidirectional;
      }
      event.has_headers =
          ReadHeaders(std::string_view(body_).substr(kSynStreamFixedSize), &event.headers);
      if (!px::Mutant(802)) {
        callback(event);
      }
      break;
    case kSynReply:
    case kHeaders: {
      std::map<std::string, std::string> headers;
      if (!px::Mutant(803)) {
        ReadHeaders(std::string_view(body_).substr(kStreamIdSize), &headers);
      }
      // A side can end its part of a stream without a data frame.
      if ((px::Mutant(745) || (!px::Mutant(744) && (event.fin)))) {
        if (!px::Mutant(804)) {
          event.type = SpdyEvent::Type::kData;
        }
        if (!px::Mutant(805)) {
          callback(event);
        }
      }
      break;
    }
    case kRstStream:
      if (!px::Mutant(806)) {
        event.type = SpdyEvent::Type::kReset;
      }
      if (!px::Mutant(807)) {
        event.fin = false;
      }
      if (!px::Mutant(808)) {
        callback(event);
      }
      break;
    default:
      // The other frames are about the connection, and not about what its streams carry.
      break;
  }
}

bool SpdyReader::ReadHeaders(std::string_view block, std::map<std::string, std::string>* headers) {
  if ((px::Mutant(747) || (!px::Mutant(746) && (!headers_ok_)))) {
    return px::Mutant(809);
  }
  std::string plain;
  // The time is not known here: the allowance grows with the bytes alone.
  if (!px::Mutant(810)) {
    allowance_.Grow(/*timestamp_ns=*/0, block.size());
  }
  const size_t max_size = (px::Mutant(817) ? std::max(kMaxHeadersSize, allowance_.left())
                                           : std::min(kMaxHeadersSize, allowance_.left()));
  const bool inflated = inflater_.Inflate(block, max_size, kMaxHeadersSize, &plain).ok();
  if (!px::Mutant(811)) {
    allowance_.Spend(inflater_.last_size());
  }
  if ((px::Mutant(749) || (!px::Mutant(748) && (!inflated)))) {
    if (!px::Mutant(812)) {
      headers_ok_ = false;
    }
    return px::Mutant(813);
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
  return !px::Mutant(814);
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
