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

#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "src/common/base/base.h"

struct z_stream_s;

// Writes the frames of a SPDY/3.1 connection from "SPDY Protocol - Draft 3.1"
// (https://www.chromium.org/spdy/spdy-protocol/spdy-protocol-draft3-1/), with nothing of the code
// that reads them. What the tracer makes of the frames is compared to what was written.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {
namespace spdy {

// The types of the control frames (section 2.6).
constexpr uint16_t kSynStream = 1;
constexpr uint16_t kSynReply = 2;
constexpr uint16_t kRstStream = 3;
constexpr uint16_t kSettings = 4;
constexpr uint16_t kPing = 6;
constexpr uint16_t kGoAway = 7;
constexpr uint16_t kHeaders = 8;
constexpr uint16_t kWindowUpdate = 9;

// FLAG_FIN of the frames that carry headers and of data frames, and FLAG_UNIDIRECTIONAL of
// SYN_STREAM.
constexpr uint8_t kFlagFin = 0x01;
constexpr uint8_t kFlagUnidirectional = 0x02;

// The version that the control frames of SPDY/3.1 give.
constexpr uint16_t kVersion = 3;
// A frame begins with two words of 32 bits (section 2.2).
constexpr size_t kFrameHeaderSize = 8;
// The longest frame that the 24 bits of its length can give.
constexpr uint32_t kMaxFrameLength = 0xffffff;

// The names and the values of the headers of a frame, in the order in which they are written. A
// name can be there more than once.
using HeaderList = std::vector<std::pair<std::string, std::string>>;

// A number of 32 bits, most significant byte first, as all the numbers of a frame are written.
std::string Word(uint32_t value);

// The two words that a control frame begins with. The length need not be the length of what
// follows them, and the version need not be the one of SPDY/3.1.
std::string ControlHeader(uint16_t type, uint8_t flags, uint32_t length,
                          uint16_t version = kVersion);

// A control frame with the given bytes after its first two words.
std::string ControlFrame(uint16_t type, uint8_t flags, std::string_view body,
                         uint16_t version = kVersion);

// The two words that a data frame begins with.
std::string DataHeader(uint32_t stream_id, uint8_t flags, uint32_t length);

std::string DataFrame(uint32_t stream_id, std::string_view data, uint8_t flags = 0);

// The headers as they are before they are deflated (section 2.6.10): how many they are, and for
// each one the length of its name, the name, the length of its value and the value.
std::string HeaderBlock(const HeaderList& headers);

// The control frames that carry headers, with the bytes that stand where the deflated headers
// belong.
std::string SynStreamFrame(uint32_t stream_id, std::string_view block, uint8_t flags = 0,
                           uint32_t associated_stream_id = 0, uint8_t priority = 0);
std::string SynReplyFrame(uint32_t stream_id, std::string_view block, uint8_t flags = 0);
std::string HeadersFrame(uint32_t stream_id, std::string_view block, uint8_t flags = 0);

// The control frames without headers.
std::string RstStreamFrame(uint32_t stream_id, uint32_t status);
std::string SettingsFrame(const std::vector<std::pair<uint32_t, uint32_t>>& ids_and_values,
                          uint8_t flags = 0);
std::string PingFrame(uint32_t id);
std::string GoAwayFrame(uint32_t last_good_stream_id, uint32_t status);
std::string WindowUpdateFrame(uint32_t stream_id, uint32_t delta);

// The dictionary that the zlib stream of the headers begins with (section 2.6.10.1).
std::string_view Dictionary();

// Deflates the headers of the frames of one side of a connection. They are one zlib stream, which
// is flushed after the headers of each frame (section 2.6.10.1).
class HeaderDeflater : public NotCopyMoveable {
 public:
  // With the dictionary of the draft.
  HeaderDeflater();
  // With the given dictionary, or with none if it is empty, and with the given level of zlib.
  HeaderDeflater(std::string_view dictionary, int level);
  ~HeaderDeflater();

  // The bytes that the given block of headers adds to the stream.
  std::string Deflate(std::string_view block);

 private:
  std::unique_ptr<z_stream_s> stream_;
};

// Writes the frames of one side of a connection.
class Writer {
 public:
  Writer() = default;
  Writer(std::string_view dictionary, int level) : deflater_(dictionary, level) {}

  std::string SynStream(uint32_t stream_id, const HeaderList& headers, uint8_t flags = 0) {
    return SynStreamFrame(stream_id, Deflate(HeaderBlock(headers)), flags);
  }
  std::string SynReply(uint32_t stream_id, const HeaderList& headers, uint8_t flags = 0) {
    return SynReplyFrame(stream_id, Deflate(HeaderBlock(headers)), flags);
  }
  std::string Headers(uint32_t stream_id, const HeaderList& headers, uint8_t flags = 0) {
    return HeadersFrame(stream_id, Deflate(HeaderBlock(headers)), flags);
  }

  // The bytes that a block of headers adds to the zlib stream of the side, for a frame that is
  // put together elsewhere.
  std::string Deflate(std::string_view block) { return deflater_.Deflate(block); }

 private:
  HeaderDeflater deflater_;
};

}  // namespace spdy
}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
