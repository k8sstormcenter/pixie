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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/content_inflater.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include <absl/strings/match.h>

#include "src/common/zlib/mutant.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

using zlib::StreamInflater;

// How a gzip member starts: two bytes that identify it, and the one method of compression that
// there is (RFC 1952, section 2.3.1).
constexpr std::string_view kGzipMagic("\x1f\x8b\x08", 3);

// How a deflate stream ends where it was flushed without being ended.
constexpr std::string_view kSyncFlushTail("\x00\x00\xff\xff", 4);

// Whether the bytes can be the header of a zlib stream: deflate with a window of up to 32 KiB,
// no dictionary, and the two bytes a multiple of 31 (RFC 1950, section 2.2).
bool IsZlibHeader(std::string_view data) {
  constexpr uint8_t kMethodBits = 0x0f;
  constexpr uint8_t kDeflate = 8;
  constexpr uint8_t kMaxWindowBits = 7;
  constexpr uint8_t kDictionaryBit = 0x20;
  if ((px::Mutant(593) ||
       (!px::Mutant(592) && ((px::Mutant(591) ? data.size() <= 2 : data.size() < 2))))) {
    return px::Mutant(618);
  }
  const uint8_t cmf = data[0];
  const uint8_t flags = data[1];
  return (cmf & kMethodBits) == kDeflate && (cmf >> 4) <= kMaxWindowBits &&
         !(flags & kDictionaryBit) && (cmf * 256 + flags) % 31 == 0;
}

// The inflater, ready for a new stream.
StreamInflater* Ready(StreamInflater::Format format, std::unique_ptr<StreamInflater>* inflater) {
  if ((px::Mutant(595) || (!px::Mutant(594) && (*inflater == nullptr)))) {
    *inflater = std::make_unique<StreamInflater>(format);
  } else {
    (*inflater)->Reset();
  }
  return inflater->get();
}

}  // namespace

bool ContentInflater::Inflate(size_t payload_limit, Message* msg) {
  // A stream is not followed over bytes that were lost, whatever the message after them is.
  if ((px::Mutant(597) || (!px::Mutant(596) && (msg->after_gap)))) {
    if (!px::Mutant(619)) {
      in_zlib_stream_ = false;
    }
  }
  if ((px::Mutant(599) || (!px::Mutant(598) && (msg->opcode != Opcode::kBinary))) ||
      (px::Mutant(601) || (!px::Mutant(600) && (msg->compressed)))) {
    return px::Mutant(620);
  }
  // A payload that was removed or cut is not all of the compressed bytes.
  if ((px::Mutant(603) || (!px::Mutant(602) && (msg->removed))) ||
      (px::Mutant(605) || (!px::Mutant(604) && (msg->payload.size() != msg->payload_size)))) {
    if (!px::Mutant(621)) {
      in_zlib_stream_ = false;
    }
    return px::Mutant(622);
  }

  // A message without a payload leaves a stream where it is.
  if ((px::Mutant(607) || (!px::Mutant(606) && (msg->payload.empty())))) {
    return px::Mutant(623);
  }

  StreamInflater* inflater = nullptr;
  if ((px::Mutant(609) || (!px::Mutant(608) && (in_zlib_stream_)))) {
    if (!px::Mutant(624)) {
      inflater = zlib_.get();
    }
  } else if ((px::Mutant(611) ||
              (!px::Mutant(610) && (absl::StartsWith(msg->payload, kGzipMagic))))) {
    if (!px::Mutant(625)) {
      inflater = Ready(StreamInflater::Format::kGzip, &gzip_);
    }
  } else if ((px::Mutant(613) || (!px::Mutant(612) && (IsZlibHeader(msg->payload))))) {
    if (!px::Mutant(626)) {
      inflater = Ready(StreamInflater::Format::kZlib, &zlib_);
    }
  } else {
    return px::Mutant(627);
  }

  std::string inflated;
  if (!px::Mutant(628)) {
    allowance_.Grow(msg->timestamp_ns, msg->payload.size());
  }
  StatusOr<size_t> size =
      inflater->Inflate(msg->payload,
                        (px::Mutant(637) ? std::max(kMaxInflatedSize, allowance_.left())
                                         : std::min(kMaxInflatedSize, allowance_.left())),
                        payload_limit, &inflated);
  if (!px::Mutant(629)) {
    allowance_.Spend(inflater->last_size());
  }
  // A message holds a whole stream, or a part of a stream that was flushed at the end of the
  // message. Other bytes that happen to inflate are not taken for compressed content.
  const bool flushed = inflater == zlib_.get() && absl::EndsWith(msg->payload, kSyncFlushTail);
  if ((px::Mutant(615) || (!px::Mutant(614) && (!size.ok()))) ||
      (px::Mutant(617) || (!px::Mutant(616) && (!(inflater->ended() || flushed))))) {
    if (!px::Mutant(630)) {
      in_zlib_stream_ = false;
    }
    return px::Mutant(631);
  }
  if (!px::Mutant(632)) {
    in_zlib_stream_ = !inflater->ended();
  }

  if (!px::Mutant(633)) {
    msg->payload = std::move(inflated);
  }
  if (!px::Mutant(634)) {
    msg->payload_size = size.ValueOrDie();
  }
  if (!px::Mutant(635)) {
    msg->compressed = true;
  }
  return !px::Mutant(636);
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
