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

#include <string>
#include <vector>

#include <absl/strings/str_cat.h>

#include "src/common/testing/testing.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::SizeIs;

constexpr uint8_t kUnmaskedText[] = {0x81, 0x05, 0x48, 0x65, 0x6c, 0x6c, 0x6f};
constexpr uint8_t kMaskedText[] = {0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d,
                                   0x7f, 0x9f, 0x4d, 0x51, 0x58};
constexpr uint8_t kFragmentedText[] = {0x01, 0x03, 0x48, 0x65, 0x6c, 0x80, 0x02, 0x6c, 0x6f};
constexpr uint8_t kUnmaskedPing[] = {0x89, 0x05, 0x48, 0x65, 0x6c, 0x6c, 0x6f};
constexpr uint8_t kMaskedPong[] = {0x8a, 0x85, 0x37, 0xfa, 0x21, 0x3d,
                                   0x7f, 0x9f, 0x4d, 0x51, 0x58};
constexpr uint8_t kCompressedText[] = {0xc1, 0x07, 0xf2, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00};
constexpr uint8_t kReservedOpcode[] = {0x83, 0x00};
constexpr uint8_t kFragmentedPing[] = {0x09, 0x00};
constexpr uint8_t kOversizedClose[] = {0x88, 0x7e, 0x00, 0x7e};

template <size_t N>
std::string Bytes(const uint8_t (&arr)[N]) {
  return std::string(CreateCharArrayView<char>(arr));
}

// What a stream says of lost bytes of which it does not know how many they are.
constexpr size_t kUnknownSize = 0;

std::string Frame16(uint16_t len) {
  std::string frame = {'\x82', '\x7e', static_cast<char>(len >> 8), static_cast<char>(len & 0xff)};
  return frame + std::string(len, 'x');
}

// A masked frame with a payload in which no two neighbouring bytes are the same.
std::string MaskedFrame64(uint64_t len, std::string* payload) {
  constexpr std::string_view kKey("\x37\xfa\x21\x3d", 4);
  std::string frame = {'\x82', '\xff'};
  for (int shift = 56; shift >= 0; shift -= 8) {
    frame.push_back(static_cast<char>((len >> shift) & 0xff));
  }
  frame.append(kKey);
  payload->clear();
  for (uint64_t i = 0; i < len; ++i) {
    payload->push_back(static_cast<char>(i % 251));
    frame.push_back(static_cast<char>(payload->back() ^ kKey[i % kKey.size()]));
  }
  return frame;
}

std::string Frame64(uint64_t len) {
  std::string frame = {'\x82', '\x7f'};
  for (int shift = 56; shift >= 0; shift -= 8) {
    frame.push_back(static_cast<char>((len >> shift) & 0xff));
  }
  return frame + std::string(len, 'x');
}

// A frame of a client whose payload is masked with a key of the frame's own.
std::string MaskedFrame(uint8_t first_byte, uint8_t key, std::string_view payload) {
  const std::string masking_key = {static_cast<char>(key), static_cast<char>(key + 1),
                                   static_cast<char>(key + 2), static_cast<char>(key + 3)};
  std::string frame = {static_cast<char>(first_byte), static_cast<char>(0x80 | payload.size())};
  frame.append(masking_key);
  for (size_t i = 0; i < payload.size(); ++i) {
    frame.push_back(static_cast<char>(payload[i] ^ masking_key[i % masking_key.size()]));
  }
  return frame;
}

// Text frames of a client that follow one another.
std::string MaskedFrames(int count) {
  std::string frames;
  for (int i = 0; i < count; ++i) {
    frames += MaskedFrame(0x81, 0x10 + 4 * i, absl::StrCat("message ", i));
  }
  return frames;
}

class WebSocketParseTest : public ::testing::Test {
 protected:
  ParseState Parse(std::string_view* buf) {
    return ParseFrame(message_type_t::kRequest, buf, &frame_, &state_);
  }

  // Tells the parser of lost bytes after which it does not know where a frame starts.
  void LosePlace(message_type_t type) { HandleStreamGap(type, &state_, kUnknownSize); }

  // Parses what there is, and returns the payloads of the frames. Leaves what the parser waits
  // with.
  std::vector<std::string> ParseAll(message_type_t type, std::string_view* buf) {
    std::vector<std::string> payloads;
    while (!buf->empty()) {
      const ParseState s = ParseFrame(type, buf, &frame_, &state_);
      if (s == ParseState::kSuccess) {
        payloads.push_back(frame_.payload);
      } else if (s != ParseState::kIgnored) {
        break;
      }
    }
    return payloads;
  }

  Frame frame_;
  StateWrapper state_;
};

TEST_F(WebSocketParseTest, UnmaskedTextFrame) {
  std::string_view buf = CreateCharArrayView<char>(kUnmaskedText);

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_TRUE(frame_.fin);
  EXPECT_EQ(frame_.opcode, Opcode::kText);
  EXPECT_FALSE(frame_.masked);
  EXPECT_EQ(frame_.payload_length, 5U);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, MaskedTextFrameIsUnmasked) {
  std::string_view buf = CreateCharArrayView<char>(kMaskedText);

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_TRUE(frame_.masked);
  EXPECT_EQ(frame_.opcode, Opcode::kText);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, FragmentedTextFrames) {
  std::string_view buf = CreateCharArrayView<char>(kFragmentedText);

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_FALSE(frame_.fin);
  EXPECT_EQ(frame_.opcode, Opcode::kText);
  EXPECT_EQ(frame_.payload, "Hel");

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_TRUE(frame_.fin);
  EXPECT_EQ(frame_.opcode, Opcode::kContinuation);
  EXPECT_EQ(frame_.payload, "lo");
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, ControlFrames) {
  std::string_view ping = CreateCharArrayView<char>(kUnmaskedPing);
  ASSERT_EQ(Parse(&ping), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPing);
  EXPECT_EQ(frame_.payload, "Hello");

  std::string_view pong = CreateCharArrayView<char>(kMaskedPong);
  ASSERT_EQ(Parse(&pong), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
  EXPECT_EQ(frame_.payload, "Hello");
}

TEST_F(WebSocketParseTest, CompressedFrameKeepsRsvBits) {
  state_.global.extensions = "permessage-deflate";
  std::string_view buf = CreateCharArrayView<char>(kCompressedText);

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.rsv, 0x4);
  EXPECT_EQ(frame_.opcode, Opcode::kText);
  EXPECT_EQ(frame_.payload, Bytes(kCompressedText).substr(2));
}

TEST_F(WebSocketParseTest, ExtendedPayloadLengths) {
  std::string frame16 = Frame16(256);
  std::string_view buf16 = frame16;
  ASSERT_EQ(Parse(&buf16), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kBinary);
  EXPECT_EQ(frame_.payload_length, 256U);
  EXPECT_EQ(frame_.payload.size(), 256U);
  EXPECT_TRUE(buf16.empty());

  std::string frame64 = Frame64(65536);
  std::string_view buf64 = frame64;
  ASSERT_EQ(Parse(&buf64), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload_length, 65536U);
  EXPECT_EQ(frame_.payload.size(), FLAGS_websocket_payload_limit_bytes);
  EXPECT_TRUE(buf64.empty());
}

TEST_F(WebSocketParseTest, BackToBackFrames) {
  std::string data = Bytes(kMaskedText) + Bytes(kUnmaskedPing);
  std::string_view buf = data;

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kText);
  EXPECT_EQ(buf.size(), sizeof(kUnmaskedPing));

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPing);
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, IncompleteHeadersNeedMoreData) {
  std::string full = Bytes(kMaskedText);
  for (size_t len : {1UL, 2UL, 5UL}) {
    std::string_view buf(full.data(), len);
    EXPECT_EQ(Parse(&buf), ParseState::kNeedsMoreData) << len;
    EXPECT_EQ(buf.size(), len) << len;
  }

  std::string frame64 = Frame64(65536);
  std::string_view header_only(frame64.data(), 6);
  EXPECT_EQ(Parse(&header_only), ParseState::kNeedsMoreData);
}

TEST_F(WebSocketParseTest, PayloadIsParsedAsItArrives) {
  const std::string data = Bytes(kMaskedText) + Bytes(kMaskedPong);
  constexpr size_t kHeaderSize = 6;

  // The header alone is a frame that has no payload yet.
  std::string_view header(data.data(), kHeaderSize);
  ASSERT_EQ(Parse(&header), ParseState::kSuccess);
  EXPECT_TRUE(header.empty());
  EXPECT_TRUE(frame_.first);
  EXPECT_FALSE(frame_.last);
  EXPECT_TRUE(frame_.fin);
  EXPECT_EQ(frame_.opcode, Opcode::kText);
  EXPECT_EQ(frame_.payload_length, 5U);
  EXPECT_EQ(frame_.header_size, kHeaderSize);
  EXPECT_TRUE(frame_.payload.empty());

  std::string parsed;
  for (size_t pos = kHeaderSize; pos < kHeaderSize + 5; ++pos) {
    std::string_view byte(data.data() + pos, 1);
    ASSERT_EQ(Parse(&byte), ParseState::kSuccess);
    EXPECT_TRUE(byte.empty());
    EXPECT_FALSE(frame_.first);
    EXPECT_EQ(frame_.last, pos == kHeaderSize + 4);
    EXPECT_EQ(frame_.opcode, Opcode::kText);
    EXPECT_FALSE(frame_.incomplete);
    parsed += frame_.payload;
  }
  EXPECT_EQ(parsed, "Hello");

  std::string_view next = std::string_view(data).substr(kHeaderSize + 5);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
  EXPECT_TRUE(frame_.first);
  EXPECT_TRUE(frame_.last);
}

TEST_F(WebSocketParseTest, PayloadThatIsNotKeptIsPassedAsItArrives) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 3);
  const std::string data = Bytes(kMaskedText) + Bytes(kMaskedPong);
  constexpr size_t kHeaderSize = 6;

  std::string_view head(data.data(), kHeaderSize + 2);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "He");
  EXPECT_FALSE(frame_.last);

  // The object that what is kept ends with is the last one of the frame.
  std::string_view kept(data.data() + kHeaderSize + 2, 1);
  ASSERT_EQ(Parse(&kept), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "l");
  EXPECT_TRUE(frame_.last);
  EXPECT_EQ(frame_.payload_length, 5U);

  std::string_view passed(data.data() + kHeaderSize + 3, 1);
  EXPECT_EQ(Parse(&passed), ParseState::kIgnored);
  EXPECT_TRUE(passed.empty());

  std::string_view rest = std::string_view(data).substr(kHeaderSize + 4);
  EXPECT_EQ(Parse(&rest), ParseState::kIgnored);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
}

TEST_F(WebSocketParseTest, WithoutAStateAFrameWaitsForItsPayload) {
  const std::string data = Bytes(kMaskedText);
  Frame frame;

  std::string_view head(data.data(), data.size() - 1);
  EXPECT_EQ((ParseFrame<Frame, StateWrapper>(message_type_t::kRequest, &head, &frame, nullptr)),
            ParseState::kNeedsMoreData);
  EXPECT_EQ(head.size(), data.size() - 1);

  std::string_view whole = data;
  ASSERT_EQ((ParseFrame<Frame, StateWrapper>(message_type_t::kRequest, &whole, &frame, nullptr)),
            ParseState::kSuccess);
  EXPECT_EQ(frame.payload, "Hello");
  EXPECT_TRUE(frame.last);
}

TEST_F(WebSocketParseTest, InvalidFrames) {
  std::string_view reserved = CreateCharArrayView<char>(kReservedOpcode);
  EXPECT_EQ(Parse(&reserved), ParseState::kInvalid);

  state_ = {};
  std::string_view fragmented_ping = CreateCharArrayView<char>(kFragmentedPing);
  EXPECT_EQ(Parse(&fragmented_ping), ParseState::kInvalid);

  state_ = {};
  std::string_view oversized_close = CreateCharArrayView<char>(kOversizedClose);
  EXPECT_EQ(Parse(&oversized_close), ParseState::kInvalid);

  state_ = {};
  std::string msb_set = {'\x82', '\x7f', '\x80', 0, 0, 0, 0, 0, 0, 0};
  std::string_view msb_view = msb_set;
  EXPECT_EQ(Parse(&msb_view), ParseState::kInvalid);
}

TEST_F(WebSocketParseTest, ReservedRsvBitsAreInvalid) {
  std::string rsv2 = {'\xa1', '\x00'};
  std::string_view rsv2_view = rsv2;
  EXPECT_EQ(Parse(&rsv2_view), ParseState::kInvalid);

  state_ = {};
  std::string rsv3 = {'\x91', '\x00'};
  std::string_view rsv3_view = rsv3;
  EXPECT_EQ(Parse(&rsv3_view), ParseState::kInvalid);
}

TEST_F(WebSocketParseTest, CompressedFrameWithoutAnExtensionIsInvalid) {
  std::string_view buf = CreateCharArrayView<char>(kCompressedText);
  EXPECT_EQ(Parse(&buf), ParseState::kInvalid);
}

TEST_F(WebSocketParseTest, CompressedControlAndContinuationFramesAreInvalid) {
  state_.global.extensions = "permessage-deflate";

  std::string ping = {'\xc9', '\x00'};
  std::string_view ping_view = ping;
  EXPECT_EQ(Parse(&ping_view), ParseState::kInvalid);

  state_.send = {};
  std::string continuation = {'\xc0', '\x00'};
  std::string_view continuation_view = continuation;
  EXPECT_EQ(Parse(&continuation_view), ParseState::kInvalid);
}

TEST_F(WebSocketParseTest, PayloadIsCappedAtLimit) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  std::string frame = Frame16(300);
  frame[4] = 'a';
  std::string_view buf = frame;

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload_length, 300U);
  EXPECT_EQ(frame_.payload, "a" + std::string(15, 'x'));
  EXPECT_LT(frame_.ByteSize(), sizeof(Frame) + 300);
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, KeyOfAnEarlierFrameDoesNotUnmaskAnotherOne) {
  const std::string masked = Bytes(kMaskedText);
  std::string_view head = std::string_view(masked).substr(0, 8);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "He");
  std::string_view rest = std::string_view(masked).substr(8);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "llo");

  const std::string unmasked = Bytes(kUnmaskedText);
  head = std::string_view(unmasked).substr(0, 4);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "He");
  rest = std::string_view(unmasked).substr(4);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "llo");
}

TEST_F(WebSocketParseTest, MaskedPayloadPrefixIsUnmasked) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 3);
  std::string_view buf = CreateCharArrayView<char>(kMaskedText);

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload_length, 5U);
  EXPECT_EQ(frame_.payload, "Hel");
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, LargeFrameIsEmittedBeforeItIsFullyBuffered) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  std::string data = Frame64(65536) + Bytes(kUnmaskedPing);
  constexpr size_t kHeaderSize = 10;
  constexpr size_t kFirstChunk = 1000;
  std::string_view first(data.data(), kFirstChunk);

  ASSERT_EQ(Parse(&first), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload_length, 65536U);
  EXPECT_EQ(frame_.payload, std::string(16, 'x'));
  EXPECT_TRUE(first.empty());

  std::string_view middle(data.data() + kFirstChunk, 30000);
  EXPECT_EQ(Parse(&middle), ParseState::kIgnored);
  EXPECT_TRUE(middle.empty());

  std::string_view rest(data.data() + kFirstChunk + 30000, data.size() - kFirstChunk - 30000);
  EXPECT_EQ(Parse(&rest), ParseState::kIgnored);
  EXPECT_EQ(rest.size(), sizeof(kUnmaskedPing));
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPing);
  EXPECT_TRUE(rest.empty());
  EXPECT_EQ(data.size(), kHeaderSize + 65536 + sizeof(kUnmaskedPing));
}

TEST_F(WebSocketParseTest, DirectionsSkipIndependently) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  std::string big = Frame16(300);
  std::string_view req(big.data(), 100);
  ASSERT_EQ(ParseFrame(message_type_t::kRequest, &req, &frame_, &state_), ParseState::kSuccess);

  std::string_view resp = CreateCharArrayView<char>(kUnmaskedText);
  ASSERT_EQ(ParseFrame(message_type_t::kResponse, &resp, &frame_, &state_), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
}

TEST_F(WebSocketParseTest, FindFrameBoundarySkipsGarbage) {
  LosePlace(message_type_t::kRequest);
  // The first of the frames is not sure to be one: its header could be a part of what is before.
  const std::string first = MaskedFrame(0x81, 0x70, "first");
  const std::string data = "xxxx" + first + MaskedFrames(4);
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kRequest, data, 1, &state_), 4 + first.size());
}

TEST_F(WebSocketParseTest, FindFrameBoundaryTakesALongFirstFrame) {
  LosePlace(message_type_t::kResponse);
  // A length in two bytes that is right where the next frame starts is not a coincidence.
  std::string data = "xxxx" + Frame16(126);
  for (int i = 0; i < 3; ++i) {
    data += Bytes(kUnmaskedText);
  }
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kResponse, data, 1, &state_), 4U);
}

TEST_F(WebSocketParseTest, FindFrameBoundaryRequiresEnoughFrames) {
  LosePlace(message_type_t::kRequest);
  // The end of the last frame counts like a frame if it is where the bytes end.
  EXPECT_EQ(
      FindFrameBoundary<Frame>(message_type_t::kRequest, "xxxx" + MaskedFrames(3), 1, &state_),
      std::string_view::npos);
  EXPECT_NE(
      FindFrameBoundary<Frame>(message_type_t::kRequest, "xxxx" + MaskedFrames(4), 1, &state_),
      std::string_view::npos);
}

TEST_F(WebSocketParseTest, FindFrameBoundaryRequiresNothingBehindEnoughFrames) {
  // The first frame is short and does not start with an event: the boundary is the second one.
  constexpr size_t kFrameSize = 15;
  ASSERT_EQ(MaskedFrames(1).size(), kFrameSize);
  const std::string no_frame = "\xff\xff";
  LosePlace(message_type_t::kRequest);
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kRequest, "xxxx" + MaskedFrames(4) + no_frame,
                                     1, &state_),
            std::string_view::npos);
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kRequest, "xxxx" + MaskedFrames(5) + no_frame,
                                     1, &state_),
            4 + kFrameSize);
}

TEST_F(WebSocketParseTest, FindFrameBoundaryRequiresDirectionalMasking) {
  LosePlace(message_type_t::kRequest);
  LosePlace(message_type_t::kResponse);
  std::string data = Bytes(kMaskedText);
  for (int i = 0; i < 5; ++i) {
    data += Bytes(kUnmaskedText);
  }
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kRequest, data, 1, &state_),
            std::string_view::npos);
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kResponse, data, 1, &state_),
            sizeof(kMaskedText) + sizeof(kUnmaskedText));
}

TEST_F(WebSocketParseTest, FindFrameBoundaryWithoutFrameIsNpos) {
  LosePlace(message_type_t::kRequest);
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kRequest, "xxxx", 0, &state_),
            std::string_view::npos);
}

TEST_F(WebSocketParseTest, NoBoundaryIsLookedForIfItIsKnownWhereAFrameStarts) {
  // A stream asks for a boundary if nothing had its parser parse for some time.
  const std::string data = MaskedFrames(8);
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kRequest, data, 1, &state_),
            std::string_view::npos);

  std::string_view buf = data;
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &buf), SizeIs(8));
}

TEST_F(WebSocketParseTest, NoBoundaryIsLookedForInTheMiddleOfAFrame) {
  std::string payload;
  const std::string data = MaskedFrame64(300, &payload) + MaskedFrames(8);
  std::string_view head(data.data(), 100);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);

  std::string_view rest = std::string_view(data).substr(100);
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kRequest, rest, 1, &state_),
            std::string_view::npos);
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &rest), SizeIs(1 + 8));
}

TEST_F(WebSocketParseTest, BoundaryIsLookedForAfterBytesThatAreNotAHeader) {
  const std::string data = "xxxx" + MaskedFrames(5);
  std::string_view buf = data;
  ASSERT_EQ(Parse(&buf), ParseState::kInvalid);
  ASSERT_EQ(buf.size(), data.size());

  const size_t pos = FindFrameBoundary<Frame>(message_type_t::kRequest, buf, 1, &state_);
  ASSERT_NE(pos, std::string_view::npos);
  buf.remove_prefix(pos);
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &buf),
              ElementsAre("message 1", "message 2", "message 3", "message 4"));
}

TEST_F(WebSocketParseTest, FindFrameBoundaryTakesCompressedFramesOnlyWithAnExtension) {
  LosePlace(message_type_t::kResponse);
  std::string data = "x" + Bytes(kCompressedText) + Bytes(kCompressedText);
  const size_t second = 1 + sizeof(kCompressedText);
  const size_t plain = second + sizeof(kCompressedText);
  for (int i = 0; i < 5; ++i) {
    data += Bytes(kUnmaskedText);
  }

  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kResponse, data, 0, &state_),
            plain + sizeof(kUnmaskedText));

  state_ = {};
  LosePlace(message_type_t::kResponse);
  state_.global.extensions = "permessage-deflate";
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kResponse, data, 0, &state_), second);
}

TEST_F(WebSocketParseTest, LoneFrameThatIsAnEventIsFound) {
  LosePlace(message_type_t::kRequest);
  std::string_view buf = CreateCharArrayView<char>(kMaskedText);
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &buf), ElementsAre("Hello"));
  EXPECT_TRUE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, FrameBehindOtherBytesIsFoundOnceEnoughFollow) {
  LosePlace(message_type_t::kRequest);
  // "xxxx" cannot be a header, and is passed. The frames after it wait for more.
  const std::string data = "xxxx" + MaskedFrames(5);
  std::string_view buf = std::string_view(data).substr(0, 4 + MaskedFrames(3).size());
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &buf), IsEmpty());
  ASSERT_EQ(buf.size(), MaskedFrames(3).size());

  buf = std::string_view(data).substr(4);
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &buf),
              ElementsAre("message 1", "message 2", "message 3", "message 4"));
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, BytesThatHoldNoFrameArePassedAndTheNextEventIsLookedAt) {
  LosePlace(message_type_t::kRequest);
  std::string_view other = "bytes without a header";
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &other), IsEmpty());
  EXPECT_TRUE(other.empty());

  std::string_view buf = CreateCharArrayView<char>(kMaskedText);
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &buf), ElementsAre("Hello"));
  EXPECT_TRUE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, EventThatStartsWithAFrameWaitsForItsEnd) {
  LosePlace(message_type_t::kRequest);
  const std::string data = MaskedFrames(2);
  // The second frame is not whole, and could turn out not to be one.
  std::string_view buf(data.data(), data.size() - 1);
  ASSERT_EQ(Parse(&buf), ParseState::kNeedsMoreData);
  EXPECT_EQ(buf.size(), data.size() - 1);

  buf = data;
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &buf), ElementsAre("message 0", "message 1"));
}

TEST_F(WebSocketParseTest, FramesAreNotFoundInZeros) {
  LosePlace(message_type_t::kResponse);
  // Read as frames, these neither start nor end a message, and none has a payload.
  const std::string zeros(1000, '\0');
  std::string_view buf = zeros;
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), IsEmpty());
  EXPECT_TRUE(buf.empty());

  buf = CreateCharArrayView<char>(kUnmaskedText);
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), ElementsAre("Hello"));
  EXPECT_TRUE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, FramesAreNotFoundInSmallNumbers) {
  LosePlace(message_type_t::kResponse);
  // 32-bit integers, the least significant byte first: many places read as the header of a
  // frame that continues a message.
  std::string numbers = "\x7f";
  for (int i = 0; i < 500; ++i) {
    numbers += std::string({static_cast<char>(i % 100), '\0', '\0', '\0'});
  }
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kResponse, numbers, 1, &state_),
            std::string_view::npos);
}

TEST_F(WebSocketParseTest, FramesAreNotFoundInAMaskedPayloadThatRepeatsItself) {
  LosePlace(message_type_t::kRequest);
  // Zeros that are masked with a key that reads as the header of a frame with two bytes of
  // payload. That frame ends where the key does, again and again.
  std::string masked = "\x7f";
  for (int i = 0; i < 100; ++i) {
    masked += "\x82\x82\x37\xfa";
  }
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kRequest, masked, 1, &state_),
            std::string_view::npos);
}

TEST_F(WebSocketParseTest, FramesThatNoMessageIsMadeOfAreNotFound) {
  LosePlace(message_type_t::kResponse);
  // Each of these starts a message before the one before it ended.
  std::string starts;
  // Each of these continues a message after the one before it ended it.
  std::string ends;
  for (int i = 0; i < 20; ++i) {
    starts += std::string("\x01\x01x", 3);
    ends += std::string("\x80\x01x", 3);
  }
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kResponse, starts, 0, &state_),
            std::string_view::npos);
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kResponse, ends, 0, &state_),
            std::string_view::npos);
}

TEST_F(WebSocketParseTest, FramesOfAMessageAreFound) {
  LosePlace(message_type_t::kResponse);
  // Three messages of four frames each, with a ping between the frames. The frames in the middle
  // of a message do not count.
  std::string data = "x";
  for (int i = 0; i < 3; ++i) {
    data += std::string("\x01\x01h", 3) + std::string("\x00\x01o", 3) + Bytes(kUnmaskedPing) +
            std::string("\x00\x01y", 3) + std::string("\x80\x00", 2);
  }
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kResponse, data, 0, &state_), 1U + 3U);
}

TEST_F(WebSocketParseTest, NoFrameLongerThanAStreamHoldsIsWaitedFor) {
  LosePlace(message_type_t::kResponse);
  // What reads as a frame of 2 MiB, and the frames that really follow.
  std::string data("\x82\x7f\x00\x00\x00\x00\x00\x20\x00\x00", 10);
  std::string_view buf = data;
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), IsEmpty());
  EXPECT_TRUE(buf.empty());

  buf = CreateCharArrayView<char>(kUnmaskedText);
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), ElementsAre("Hello"));
}

TEST_F(WebSocketParseTest, FrameAsLongAsWhatAStreamHoldsIsWaitedFor) {
  // The headers of a frame of 1 MiB, and of one that is a byte longer.
  const std::string longest("\x82\x7f\x00\x00\x00\x00\x00\x10\x00\x00", 10);
  const std::string too_long("\x82\x7f\x00\x00\x00\x00\x00\x10\x00\x01", 10);

  LosePlace(message_type_t::kResponse);
  std::string_view buf = longest;
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), IsEmpty());
  EXPECT_EQ(buf.size(), longest.size());

  LosePlace(message_type_t::kResponse);
  buf = too_long;
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), IsEmpty());
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, SearchComesBackToSoManyPlacesOnly) {
  constexpr size_t kMaxUndecided = 4096;
  // Every other byte reads as the start of a frame that is longer than what is there.
  std::string data;
  for (size_t i = 0; i < kMaxUndecided + 1000; ++i) {
    data += "\x82\x7e";
  }
  LosePlace(message_type_t::kResponse);
  std::string_view buf = data;
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), IsEmpty());
  EXPECT_EQ(buf.size(), data.size());
  EXPECT_THAT(state_.recv.undecided, SizeIs(kMaxUndecided));
  // None of the bytes is searched again.
  EXPECT_EQ(state_.recv.searched, data.size());
}

TEST_F(WebSocketParseTest, SearchLooksAtSoManyHeadersOnly) {
  // Every fourth byte reads as the start of a frame of 8 bytes that another one follows. They all
  // have the same key, so that they do not count.
  constexpr size_t kHeadersFromOnePlace = 32;
  constexpr size_t kFirstHeaders = 5;
  constexpr size_t kFrameSize = 8;
  const auto left_after = [this](size_t size) {
    std::string data;
    while (data.size() < size) {
      data += "\x82\x82\x37\xfa";
    }
    LosePlace(message_type_t::kRequest);
    std::string_view buf = data;
    EXPECT_THAT(ParseAll(message_type_t::kRequest, &buf), IsEmpty());
    return buf.size();
  };
  // The search waits at the places from where the bytes end before enough headers were looked at.
  EXPECT_EQ(left_after(4000), kHeadersFromOnePlace * kFrameSize - 4);
  // It looks at no more than the first headers from a place once it looked at too many.
  EXPECT_EQ(left_after(64 * 1024), kFirstHeaders * kFrameSize);
}

TEST_F(WebSocketParseTest, PlacesFromBeforeAGapAreForgotten) {
  LosePlace(message_type_t::kResponse);
  // A frame of 4 KiB may start at the first byte, and another one at a later one.
  const std::string header("\x82\x7e\x10\x00", 4);
  const std::string data = header + std::string(296, 'x') + header;
  std::string_view buf = data;
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), IsEmpty());
  EXPECT_EQ(buf.size(), data.size());
  EXPECT_THAT(state_.recv.undecided, ElementsAre(0U, 300U));

  // Fewer bytes come after the gap than there were before it.
  LosePlace(message_type_t::kResponse);
  buf = "xxxx";
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), IsEmpty());
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, FrameThatEndsWhereBytesWereNotCapturedIsFound) {
  LosePlace(message_type_t::kRequest);
  const std::string frame = Bytes(kMaskedText);
  const std::string data = frame + std::string(20, '\0') + frame;
  HandleUncapturedRanges(message_type_t::kRequest, &state_, data.size(),
                         {{frame.size(), frame.size() + 20}});
  std::string_view buf = data;
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &buf), ElementsAre("Hello", "Hello"));
  EXPECT_TRUE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, HeaderWithBytesThatWereNotCapturedDoesNotCount) {
  LosePlace(message_type_t::kResponse);
  // The second byte of the second header was not captured, so that it is not known whether the
  // first frame ends where it seems to. A zero in its place reads as a frame without a payload.
  const std::string frame = Bytes(kUnmaskedText);
  const std::string data = frame + std::string("\x81\x00", 2);
  HandleUncapturedRanges(message_type_t::kResponse, &state_, data.size(),
                         {{frame.size() + 1, frame.size() + 2}});
  std::string_view buf = data;
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), IsEmpty());
  EXPECT_TRUE(buf.empty());

  // It is one if it was captured.
  LosePlace(message_type_t::kResponse);
  HandleUncapturedRanges(message_type_t::kResponse, &state_, data.size(), {});
  buf = data;
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), ElementsAre("Hello", ""));
}

TEST_F(WebSocketParseTest, FirstByteOfAHeaderIsEnoughToSeeThatItIsNone) {
  std::string_view reserved("\x83", 1);
  EXPECT_EQ(Parse(&reserved), ParseState::kInvalid);
  std::string_view text("\x81", 1);
  state_ = {};
  EXPECT_EQ(Parse(&text), ParseState::kNeedsMoreData);
}

TEST_F(WebSocketParseTest, FrameAfterAGapIsMarked) {
  std::string_view first = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&first), ParseState::kSuccess);
  EXPECT_FALSE(frame_.after_gap);

  HandleStreamGap(message_type_t::kRequest, &state_, kUnknownSize);
  std::string_view second = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&second), ParseState::kSuccess);
  EXPECT_TRUE(frame_.after_gap);

  std::string_view third = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&third), ParseState::kSuccess);
  EXPECT_FALSE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, FrameAfterAResyncIsMarked) {
  LosePlace(message_type_t::kRequest);
  const std::string data = "xxxx" + MaskedFrames(5);
  const size_t pos = FindFrameBoundary<Frame>(message_type_t::kRequest, data, 1, &state_);
  ASSERT_NE(pos, std::string_view::npos);

  std::string_view next = std::string_view(data).substr(pos);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "message 1");
  EXPECT_TRUE(frame_.after_gap);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_FALSE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, GapOfOneDirectionLeavesTheOtherAlone) {
  HandleStreamGap(message_type_t::kResponse, &state_, kUnknownSize);

  std::string_view req = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(ParseFrame(message_type_t::kRequest, &req, &frame_, &state_), ParseState::kSuccess);
  EXPECT_FALSE(frame_.after_gap);

  std::string_view resp = CreateCharArrayView<char>(kUnmaskedText);
  ASSERT_EQ(ParseFrame(message_type_t::kResponse, &resp, &frame_, &state_), ParseState::kSuccess);
  EXPECT_TRUE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, GapDropsPendingSkip) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  std::string big = Frame16(300);
  std::string_view head(big.data(), 100);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);

  HandleStreamGap(message_type_t::kRequest, &state_, kUnknownSize);
  std::string_view next = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
}

TEST_F(WebSocketParseTest, LostBytesThatAFrameDoesNotKeepArePassed) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  const std::string data = Frame16(300) + Bytes(kMaskedText);
  std::string_view head(data.data(), 100);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_TRUE(frame_.last);

  HandleStreamGap(message_type_t::kRequest, &state_, 50);
  std::string_view rest = std::string_view(data).substr(150);
  ASSERT_EQ(Parse(&rest), ParseState::kIgnored);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_FALSE(frame_.after_gap);
  EXPECT_FALSE(frame_.incomplete);
  EXPECT_TRUE(rest.empty());
}

TEST_F(WebSocketParseTest, LostBytesUpToTheEndOfAFrameLeaveTheNextFrameInItsPlace) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  const std::string big = Frame16(300);
  std::string_view head(big.data(), 100);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);

  HandleStreamGap(message_type_t::kRequest, &state_, big.size() - 100);
  std::string_view next = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_FALSE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, LostBytesBeyondTheEndOfAFrameAreAGap) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  const std::string big = Frame16(300);
  std::string_view head(big.data(), 100);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);

  HandleStreamGap(message_type_t::kRequest, &state_, big.size() - 100 + 1);
  std::string_view next = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_TRUE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, LostBytesBetweenFramesAreAGapWhateverTheirNumber) {
  std::string_view first = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&first), ParseState::kSuccess);

  HandleStreamGap(message_type_t::kRequest, &state_, 1);
  std::string_view second = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&second), ParseState::kSuccess);
  EXPECT_TRUE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, LostBytesThatALongFrameKeepsAreToldByItsNextPart) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 200000);
  constexpr size_t kHeaderSize = 14;
  std::string payload;
  const std::string data = MaskedFrame64(100000, &payload) + Bytes(kMaskedText);

  std::string_view head(data.data(), kHeaderSize + 1000);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_FALSE(frame_.incomplete);

  // The payload goes on where it is after the lost bytes, and so does its masking.
  HandleStreamGap(message_type_t::kRequest, &state_, 501);
  std::string_view rest = std::string_view(data).substr(kHeaderSize + 1501);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_FALSE(frame_.first);
  EXPECT_TRUE(frame_.last);
  EXPECT_TRUE(frame_.incomplete);
  EXPECT_FALSE(frame_.after_gap);
  EXPECT_EQ(frame_.payload, payload.substr(1501));

  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_FALSE(frame_.after_gap);
  EXPECT_FALSE(frame_.incomplete);
}

TEST_F(WebSocketParseTest, OnlyTheNextPartOfALongFrameTellsOfLostBytes) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 200000);
  constexpr size_t kHeaderSize = 14;
  std::string payload;
  const std::string data = MaskedFrame64(100000, &payload);

  std::string_view head(data.data(), kHeaderSize + 1000);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  HandleStreamGap(message_type_t::kRequest, &state_, 10);

  std::string_view second(data.data() + kHeaderSize + 1010, 1000);
  ASSERT_EQ(Parse(&second), ParseState::kSuccess);
  EXPECT_TRUE(frame_.incomplete);
  std::string_view third = std::string_view(data).substr(kHeaderSize + 2010);
  ASSERT_EQ(Parse(&third), ParseState::kSuccess);
  EXPECT_FALSE(frame_.incomplete);
  EXPECT_TRUE(frame_.last);
  EXPECT_EQ(frame_.payload, payload.substr(2010));
}

TEST_F(WebSocketParseTest, LostBytesOfAFrameThatWasLostAreNotToldByAnotherOne) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  std::string payload;
  const std::string data = MaskedFrame64(100000, &payload);
  std::string_view head = std::string_view(data).substr(0, 1000);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  HandleStreamGap(message_type_t::kRequest, &state_, 10);
  LosePlace(message_type_t::kRequest);

  const std::string frame = Bytes(kMaskedText);
  std::string_view whole = frame;
  EXPECT_THAT(ParseAll(message_type_t::kRequest, &whole), ElementsAre("Hello"));
  EXPECT_TRUE(frame_.after_gap);
  std::string_view first = std::string_view(frame).substr(0, 8);
  ASSERT_EQ(Parse(&first), ParseState::kSuccess);
  EXPECT_FALSE(frame_.after_gap);
  std::string_view second = std::string_view(frame).substr(8);
  ASSERT_EQ(Parse(&second), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "llo");
  EXPECT_FALSE(frame_.incomplete);
}

TEST_F(WebSocketParseTest, LostEndOfWhatALongFrameKeepsIsToldByTheNextFrame) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 200000);
  std::string payload;
  const std::string data = MaskedFrame64(100000, &payload);

  std::string_view head(data.data(), 1000);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_FALSE(frame_.last);

  HandleStreamGap(message_type_t::kRequest, &state_, data.size() - 1000);
  std::string_view next = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_TRUE(frame_.first);
  EXPECT_TRUE(frame_.after_gap);
  EXPECT_EQ(frame_.payload, "Hello");
}

TEST_F(WebSocketParseTest, LostEndOfWhatAFrameKeepsIsToldAfterWhatItDoesNotKeep) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 70000);
  std::string payload;
  const std::string data = MaskedFrame64(100000, &payload) + Bytes(kMaskedText);

  std::string_view head(data.data(), 1000);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);

  // The lost bytes end among the ones that are not kept.
  HandleStreamGap(message_type_t::kRequest, &state_, 80000);
  std::string_view rest = std::string_view(data).substr(81000);
  ASSERT_EQ(Parse(&rest), ParseState::kIgnored);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_TRUE(frame_.first);
  EXPECT_TRUE(frame_.after_gap);
  EXPECT_EQ(frame_.payload, "Hello");
}

TEST_F(WebSocketParseTest, LostBytesOfAShortFrameAreToldByItsNextPart) {
  const std::string data = Bytes(kMaskedText) + Bytes(kMaskedPong);
  constexpr size_t kHeaderSize = 6;

  std::string_view head(data.data(), kHeaderSize + 2);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_TRUE(head.empty());
  EXPECT_TRUE(frame_.first);
  EXPECT_FALSE(frame_.last);
  EXPECT_EQ(frame_.payload, "He");

  HandleStreamGap(message_type_t::kRequest, &state_, 1);
  std::string_view rest = std::string_view(data).substr(kHeaderSize + 3);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_FALSE(frame_.first);
  EXPECT_TRUE(frame_.last);
  EXPECT_TRUE(frame_.incomplete);
  EXPECT_EQ(frame_.payload, "lo");

  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
  EXPECT_FALSE(frame_.after_gap);
  EXPECT_FALSE(frame_.incomplete);
  EXPECT_TRUE(frame_.first);
  EXPECT_TRUE(frame_.last);
}

TEST_F(WebSocketParseTest, LostBytesOfAHeaderAreAGap) {
  const std::string data = Bytes(kMaskedText);

  std::string_view head(data.data(), 4);
  ASSERT_EQ(Parse(&head), ParseState::kNeedsMoreData);

  // The stream drops the beginning of the header with the bytes that were lost.
  HandleStreamGap(message_type_t::kRequest, &state_, 4 + 1);
  std::string_view next = CreateCharArrayView<char>(kMaskedPong);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
  EXPECT_TRUE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, ResyncThatFindsNoFrameLeavesTheParserWhereItIs) {
  const std::string data = Bytes(kMaskedText);

  // A header that is slow to arrive.
  std::string_view head(data.data(), 4);
  ASSERT_EQ(Parse(&head), ParseState::kNeedsMoreData);
  EXPECT_EQ(FindFrameBoundary<Frame>(message_type_t::kRequest, std::string_view(data.data(), 4), 1,
                                     &state_),
            std::string_view::npos);

  std::string_view whole = data;
  ASSERT_EQ(Parse(&whole), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_FALSE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, LostEndOfAControlFrameIsNotAGap) {
  const std::string data = Bytes(kMaskedPong) + Bytes(kMaskedText);
  const size_t pong_size = Bytes(kMaskedPong).size();
  ASSERT_GT(pong_size, 7U);

  std::string_view head(data.data(), 7);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
  EXPECT_FALSE(frame_.last);

  HandleStreamGap(message_type_t::kRequest, &state_, pong_size - 7);
  std::string_view next = std::string_view(data).substr(pong_size);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_FALSE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, BytesAfterAGapMustBeMaskedLikeTheirDirection) {
  HandleStreamGap(message_type_t::kRequest, &state_, kUnknownSize);

  std::string_view unmasked = CreateCharArrayView<char>(kUnmaskedText);
  EXPECT_EQ(Parse(&unmasked), ParseState::kIgnored);
  EXPECT_TRUE(unmasked.empty());

  std::string_view masked = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&masked), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
}

TEST_F(WebSocketParseTest, ReconstructionKeepsFramesWholeUpToItsLimit) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 1000);

  std::string whole = Frame16(300);
  std::string_view whole_view = whole;
  ASSERT_EQ(Parse(&whole_view), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload.size(), 300U);

  std::string cut = Frame16(4000);
  std::string_view cut_view = cut;
  ASSERT_EQ(Parse(&cut_view), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload_length, 4000U);
  EXPECT_EQ(frame_.payload.size(), 1000U);
  EXPECT_TRUE(cut_view.empty());
}

TEST_F(WebSocketParseTest, PayloadOfALongFrameIsParsedAsItArrives) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 200000);
  constexpr size_t kHeaderSize = 14;
  std::string payload;
  std::string data = MaskedFrame64(100000, &payload) + Bytes(kMaskedPong);

  // The header alone is a frame that has no payload yet.
  std::string_view header(data.data(), kHeaderSize);
  ASSERT_EQ(Parse(&header), ParseState::kSuccess);
  EXPECT_TRUE(header.empty());
  EXPECT_TRUE(frame_.first);
  EXPECT_FALSE(frame_.last);
  EXPECT_EQ(frame_.opcode, Opcode::kBinary);
  EXPECT_EQ(frame_.payload_length, 100000U);
  EXPECT_TRUE(frame_.payload.empty());

  // The pieces do not end where the masking key does.
  std::string parsed;
  size_t pos = kHeaderSize;
  for (size_t size : {1001UL, 50002UL}) {
    std::string_view piece(data.data() + pos, size);
    ASSERT_EQ(Parse(&piece), ParseState::kSuccess);
    EXPECT_TRUE(piece.empty());
    EXPECT_FALSE(frame_.first);
    EXPECT_FALSE(frame_.last);
    EXPECT_TRUE(frame_.fin);
    EXPECT_EQ(frame_.opcode, Opcode::kBinary);
    EXPECT_EQ(frame_.payload_length, 100000U);
    parsed += frame_.payload;
    pos += size;
  }

  std::string_view rest = std::string_view(data).substr(pos);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_FALSE(frame_.first);
  EXPECT_TRUE(frame_.last);
  parsed += frame_.payload;
  EXPECT_EQ(parsed, payload);

  EXPECT_EQ(rest.size(), sizeof(kMaskedPong));
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
  EXPECT_TRUE(frame_.first);
  EXPECT_TRUE(frame_.last);
  EXPECT_EQ(frame_.payload, "Hello");
}

TEST_F(WebSocketParseTest, PayloadOfALongFrameIsKeptUpToTheLimit) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 70000);
  constexpr size_t kHeaderSize = 14;
  std::string payload;
  std::string data = MaskedFrame64(100000, &payload) + Bytes(kMaskedPong);

  std::string_view head(data.data(), kHeaderSize + 60000);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_TRUE(frame_.first);
  EXPECT_FALSE(frame_.last);
  std::string parsed = frame_.payload;

  std::string_view rest = std::string_view(data).substr(kHeaderSize + 60000);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_TRUE(frame_.last);
  EXPECT_EQ(frame_.payload_length, 100000U);
  parsed += frame_.payload;
  EXPECT_EQ(parsed, payload.substr(0, 70000));

  // What is not kept is passed over.
  EXPECT_EQ(Parse(&rest), ParseState::kIgnored);
  EXPECT_EQ(rest.size(), sizeof(kMaskedPong));
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
}

TEST_F(WebSocketParseTest, GapDropsTheRestOfALongFrame) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 200000);
  std::string payload;
  std::string data = MaskedFrame64(100000, &payload);

  std::string_view head(data.data(), 1000);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_FALSE(frame_.last);

  HandleStreamGap(message_type_t::kRequest, &state_, kUnknownSize);
  std::string_view next = CreateCharArrayView<char>(kMaskedText);
  ASSERT_EQ(Parse(&next), ParseState::kSuccess);
  EXPECT_TRUE(frame_.first);
  EXPECT_TRUE(frame_.last);
  EXPECT_TRUE(frame_.after_gap);
  EXPECT_EQ(frame_.payload, "Hello");
}

TEST_F(WebSocketParseTest, CompressedMessageThatIsInflatedIsKeptWhole) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 16);
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  state_.global.extensions = "permessage-deflate";

  // The first frame of a compressed message, the frame that continues it, and a message that is
  // not compressed.
  std::string first = Frame16(300);
  first[0] = '\x42';
  std::string continuation = Frame16(300);
  continuation[0] = '\x80';
  std::string plain = Frame16(300);

  std::string_view first_view = first;
  ASSERT_EQ(ParseFrame(message_type_t::kResponse, &first_view, &frame_, &state_),
            ParseState::kSuccess);
  EXPECT_EQ(frame_.payload.size(), 300U);

  std::string_view continuation_view = continuation;
  ASSERT_EQ(ParseFrame(message_type_t::kResponse, &continuation_view, &frame_, &state_),
            ParseState::kSuccess);
  EXPECT_EQ(frame_.payload.size(), 300U);

  std::string_view plain_view = plain;
  ASSERT_EQ(ParseFrame(message_type_t::kResponse, &plain_view, &frame_, &state_),
            ParseState::kSuccess);
  EXPECT_EQ(frame_.payload.size(), 16U);
}

TEST_F(WebSocketParseTest, CompressedMessageIsKeptWholeBehindAControlFrameInsideIt) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 16);
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  state_.global.extensions = "permessage-deflate";

  std::string first = Frame16(300);
  first[0] = '\x42';
  std::string continuation = Frame16(300);
  continuation[0] = '\x80';
  const std::string stream = first + std::string("\x89\x00", 2) + continuation;

  std::string_view buf = stream;
  for (const size_t size : {300, 0, 300}) {
    ASSERT_EQ(ParseFrame(message_type_t::kResponse, &buf, &frame_, &state_), ParseState::kSuccess);
    EXPECT_EQ(frame_.payload.size(), size);
  }
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, CompressedMessageThatIsNotInflatedIsCappedAtLimit) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 16);
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  state_.global.extensions = "permessage-deflate";
  state_.recv.deflate_stream_broken = true;

  std::string first = Frame16(300);
  first[0] = '\x42';
  std::string_view first_view = first;
  ASSERT_EQ(ParseFrame(message_type_t::kResponse, &first_view, &frame_, &state_),
            ParseState::kSuccess);
  EXPECT_EQ(frame_.payload.size(), 16U);

  // A side that starts each message with an empty window loses nothing for good.
  state_.global.extensions = "permessage-deflate; server_no_context_takeover";
  first_view = first;
  ASSERT_EQ(ParseFrame(message_type_t::kResponse, &first_view, &frame_, &state_),
            ParseState::kSuccess);
  EXPECT_EQ(frame_.payload.size(), 300U);
}

TEST_F(WebSocketParseTest, ControlFrameIsParsedAsItArrives) {
  const std::string pong = Bytes(kMaskedPong);

  std::string_view head(pong.data(), pong.size() - 1);
  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
  EXPECT_TRUE(frame_.first);
  EXPECT_FALSE(frame_.last);
  EXPECT_EQ(frame_.payload, "Hell");

  std::string_view rest(pong.data() + pong.size() - 1, 1);
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPong);
  EXPECT_FALSE(frame_.first);
  EXPECT_TRUE(frame_.last);
  EXPECT_EQ(frame_.payload, "o");
}

TEST_F(WebSocketParseTest, BytesThatWereNotCapturedAreNotFrames) {
  std::string data = std::string(5, '\0') + Bytes(kMaskedText);
  std::string_view buf = data;
  HandleUncapturedRanges(message_type_t::kRequest, &state_, data.size(), {{0, 5}});

  ASSERT_EQ(Parse(&buf), ParseState::kIgnored);
  EXPECT_EQ(buf.size(), sizeof(kMaskedText));
  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  // The frames that were among the bytes are lost.
  EXPECT_TRUE(frame_.after_gap);
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, BytesAfterTheOnesThatWereNotCapturedMustBeMaskedLikeTheirDirection) {
  std::string data = std::string(4, '\0') + Bytes(kUnmaskedText);
  std::string_view buf = data;
  HandleUncapturedRanges(message_type_t::kRequest, &state_, data.size(), {{0, 4}});

  ASSERT_EQ(Parse(&buf), ParseState::kIgnored);
  EXPECT_EQ(buf.size(), sizeof(kUnmaskedText));
  EXPECT_EQ(Parse(&buf), ParseState::kIgnored);
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, BytesThatWereNotCapturedAreAllPassed) {
  std::string data(1000, '\0');
  std::string_view buf = data;
  HandleUncapturedRanges(message_type_t::kRequest, &state_, data.size(), {{0, 1000}});

  ASSERT_EQ(Parse(&buf), ParseState::kIgnored);
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, BytesThatWereNotCapturedArePassedUpToWhereTheyEnd) {
  // After the bytes that were not captured, a frame of a server that begins with a zero: it
  // continues a message with "Hello". The frame after it ends the message.
  std::string data =
      std::string(4, '\0') + std::string("\x00\x05Hello", 7) + std::string("\x80\x00", 2);
  std::string_view buf = data;
  HandleUncapturedRanges(message_type_t::kResponse, &state_, data.size(), {{0, 4}});

  ASSERT_EQ(ParseFrame(message_type_t::kResponse, &buf, &frame_, &state_), ParseState::kIgnored);
  EXPECT_EQ(buf.size(), 9U);
  ASSERT_EQ(ParseFrame(message_type_t::kResponse, &buf, &frame_, &state_), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kContinuation);
  EXPECT_FALSE(frame_.fin);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_EQ(buf.size(), 2U);
}

TEST_F(WebSocketParseTest, HeaderThatWasNotCapturedInFullIsNotAFrame) {
  // The first byte of a header, three bytes that were not captured, and a frame.
  std::string data = std::string("\x81", 1) + std::string(3, '\0') + Bytes(kMaskedText);
  std::string_view buf = data;
  HandleUncapturedRanges(message_type_t::kRequest, &state_, data.size(), {{1, 4}});

  ASSERT_EQ(Parse(&buf), ParseState::kIgnored);
  EXPECT_EQ(buf.size(), sizeof(kMaskedText));
  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_TRUE(frame_.after_gap);
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, HeaderBetweenBytesThatWereNotCapturedIsNotAFrame) {
  // The first byte of a header, with bytes on both sides of it that were not captured, and the
  // frame that ends the message.
  const std::string data =
      std::string(5, '\0') + "\x01" + std::string(1, '\0') + std::string("\x80\x05Hello", 7);
  HandleUncapturedRanges(message_type_t::kResponse, &state_, data.size(), {{0, 5}, {6, 7}});
  std::string_view buf = data;
  EXPECT_THAT(ParseAll(message_type_t::kResponse, &buf), IsEmpty());
  // More has to follow to tell that the last frame is one.
  EXPECT_EQ(buf.size(), 7U);
}

TEST_F(WebSocketParseTest, BytesThatWereNotCapturedInAnotherDirectionDoNotCount) {
  std::string data = Bytes(kMaskedText);
  std::string_view buf = data;
  HandleUncapturedRanges(message_type_t::kResponse, &state_, data.size(), {{0, 5}});

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_FALSE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, ZerosThatWereCapturedAreAFrame) {
  // A frame that continues a message without a byte of payload, and that does not end it
  // (RFC 6455, section 5.4).
  std::string data(2, '\0');
  std::string_view buf = data;

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kContinuation);
  EXPECT_FALSE(frame_.fin);
  EXPECT_TRUE(frame_.payload.empty());
  EXPECT_FALSE(frame_.after_gap);
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, ZerosThatWereCapturedDoNotHideTheFrameAfterThem) {
  std::string data = std::string(2, '\0') + std::string("\x00\x05Hello", 7);
  std::string_view buf = data;

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_TRUE(frame_.payload.empty());
  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, "Hello");
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, ZerosInAPayloadArePayload) {
  // A masked binary frame with four zeros for a payload, and with a key of zeros.
  std::string data("\x82\x84\0\0\0\0\0\0\0\0", 10);
  std::string_view buf = data;

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload, std::string(4, '\0'));
  EXPECT_FALSE(frame_.after_gap);
  EXPECT_TRUE(buf.empty());
}

TEST_F(WebSocketParseTest, ZerosInThePartOfAPayloadThatIsNotKeptArePassedWithIt) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  std::string data = Frame16(300);
  data.replace(data.size() - 200, 200, std::string(200, '\0'));
  data += Bytes(kUnmaskedPing);
  std::string_view head(data.data(), 150);

  ASSERT_EQ(Parse(&head), ParseState::kSuccess);
  EXPECT_TRUE(head.empty());

  std::string_view rest(data.data() + 150, data.size() - 150);
  ASSERT_EQ(Parse(&rest), ParseState::kIgnored);
  EXPECT_EQ(rest.size(), sizeof(kUnmaskedPing));
  ASSERT_EQ(Parse(&rest), ParseState::kSuccess);
  EXPECT_EQ(frame_.opcode, Opcode::kPing);
  EXPECT_FALSE(frame_.after_gap);
}

TEST_F(WebSocketParseTest, K8sChannelProtocolKeepsLargerPayloads) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 16);
  state_.global.subprotocol = "v5.channel.k8s.io";
  std::string frame = Frame16(4000);
  std::string_view buf = frame;

  ASSERT_EQ(Parse(&buf), ParseState::kSuccess);
  EXPECT_EQ(frame_.payload.size(), 4000U);
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
