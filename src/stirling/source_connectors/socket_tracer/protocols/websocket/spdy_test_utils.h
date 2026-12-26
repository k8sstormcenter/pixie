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

#include <string>
#include <string_view>

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// The headers of two streams that a client opens one after the other, as the client deflates
// them: "port: 80", "requestid: 0" and "streamtype: error" for the first stream, and the same
// with "streamtype: data" for the second one.
constexpr std::string_view kErrorStreamHeaders(
    "\x78\xf9\xe3\xc6\xa7\xc2\x02\x25\x3a\x48\xf9\x5b\x04\x4a\xab\x4c\x16\x06\x40\x92"
    "\xb3\x08\x12\x5b\x99\xa0\x54\xcc\x68\x00\x4e\x87\x25\x45\xa9\x89\xb9\xd0\xa2\x86"
    "\x35\x15\x14\x11\x00\x00\x00\x00\xff\xff",
    50);
constexpr std::string_view kDataStreamHeaders("\x22\x4b\x2b\xa8\x94\x4a\x04\x00\x00\x00\xff\xff",
                                              12);

// No headers, as a server deflates them in its first reply and in its second one.
constexpr std::string_view kReplyHeaders(
    "\x78\xf9\xe3\xc6\xa7\xc2\x02\xa6\x23\x06\x00\x00\x00\x00\xff\xff", 16);
constexpr std::string_view kSecondReplyHeaders("\x02\x01\x00\x00\x00\x00\xff\xff", 8);

// Headers that say that there are two of them, and that end after "port: 80".
constexpr std::string_view kHeadersThatEndEarly(
    "\x78\xf9\xe3\xc6\xa7\xc2\x02\xe5\x0e\x48\xf9\x5b\x04\x4a\xab\x4c\x16\x06\x00\x00"
    "\x00\x00\xff\xff",
    24);

constexpr uint8_t kSpdyFlagFin = 0x01;
constexpr uint8_t kSpdyFlagUnidirectional = 0x02;

inline std::string SpdyWord(uint32_t word) {
  std::string bytes;
  for (int shift = 24; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<char>((word >> shift) & 0xff));
  }
  return bytes;
}

inline std::string SpdyControlFrame(uint16_t type, uint8_t flags, std::string_view body) {
  const uint32_t version = 3;
  return SpdyWord(0x80000000 | version << 16 | type) +
         SpdyWord(static_cast<uint32_t>(flags) << 24 | static_cast<uint32_t>(body.size())) +
         std::string(body);
}

inline std::string SpdySynStream(uint32_t stream_id, std::string_view headers, uint8_t flags = 0) {
  // The stream is associated to none, and has the highest priority.
  return SpdyControlFrame(
      1, flags, SpdyWord(stream_id) + SpdyWord(0) + std::string(2, '\0') + std::string(headers));
}

inline std::string SpdySynReply(uint32_t stream_id, std::string_view headers, uint8_t flags = 0) {
  return SpdyControlFrame(2, flags, SpdyWord(stream_id) + std::string(headers));
}

inline std::string SpdyRstStream(uint32_t stream_id) {
  const uint32_t cancel = 5;
  return SpdyControlFrame(3, 0, SpdyWord(stream_id) + SpdyWord(cancel));
}

inline std::string SpdyPing(uint32_t id) { return SpdyControlFrame(6, 0, SpdyWord(id)); }

inline std::string SpdyDataFrame(uint32_t stream_id, std::string_view data, uint8_t flags = 0) {
  return SpdyWord(stream_id) +
         SpdyWord(static_cast<uint32_t>(flags) << 24 | static_cast<uint32_t>(data.size())) +
         std::string(data);
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
