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

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Compares what the parser makes of the header of a frame with what RFC 6455 and RFC 7692 say
// about the header, for every value that the first two bytes of a frame can have.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr std::string_view kDeflate = "permessage-deflate";
constexpr std::string_view kMaskingKey("\x9a\x01\xf3\x47", 4);

// What the two RFCs say about a header.
struct HeaderFacts {
  bool fin = false;
  bool rsv1 = false;
  bool rsv2 = false;
  bool rsv3 = false;
  uint8_t opcode = 0;
  bool masked = false;
  // The seven bits that give the length of the payload, or that say where the length is.
  uint8_t length7 = 0;

  bool control() const { return opcode & 0x8; }

  // RFC 6455, section 5.2: "%x3-7 are reserved for further non-control frames" and "%xB-F are
  // reserved for further control frames".
  bool reserved_opcode() const { return (opcode >= 0x3 && opcode <= 0x7) || opcode >= 0xb; }
};

HeaderFacts FactsOf(int b0, int b1) {
  HeaderFacts facts;
  facts.fin = b0 & 0x80;
  facts.rsv1 = b0 & 0x40;
  facts.rsv2 = b0 & 0x20;
  facts.rsv3 = b0 & 0x10;
  facts.opcode = b0 & 0x0f;
  facts.masked = b1 & 0x80;
  facts.length7 = b1 & 0x7f;
  return facts;
}

// Whether a frame with the given header and the given length of payload is one that a peer may
// send on a connection with the given extensions.
bool IsValid(const HeaderFacts& facts, uint64_t payload_length, bool deflate_negotiated) {
  // RFC 6455, section 5.2: RSV1, RSV2 and RSV3 "MUST be 0 unless an extension is negotiated that
  // defines meanings for non-zero values". No extension that the tracer knows defines RSV2 or
  // RSV3.
  if (facts.rsv2 || facts.rsv3) {
    return false;
  }
  if (facts.reserved_opcode()) {
    return false;
  }
  // RFC 7692, section 6: "An endpoint MUST NOT set the "Per-Message Compressed" bit of control
  // frames and non-first fragments of a data message."
  if (facts.rsv1 && (!deflate_negotiated || facts.control() || facts.opcode == kOpContinuation)) {
    return false;
  }
  // RFC 6455, section 5.5: "All control frames MUST have a payload length of 125 bytes or less
  // and MUST NOT be fragmented."
  if (facts.control() && (!facts.fin || payload_length > 125)) {
    return false;
  }
  // RFC 6455, section 5.2: "the most significant bit MUST be 0".
  if (payload_length >> 63) {
    return false;
  }
  return true;
}

// The bytes of a frame with the given first two bytes: the length of the payload if the two bytes
// do not hold it, the masking key if the frame is masked, and the payload.
std::string FrameBytes(int b0, int b1, uint64_t payload_length, std::string_view payload) {
  std::string bytes;
  bytes.push_back(static_cast<char>(b0));
  bytes.push_back(static_cast<char>(b1));
  const int length7 = b1 & 0x7f;
  if (length7 == 126) {
    bytes.push_back(static_cast<char>((payload_length >> 8) & 0xff));
    bytes.push_back(static_cast<char>(payload_length & 0xff));
  } else if (length7 == 127) {
    for (int shift = 56; shift >= 0; shift -= 8) {
      bytes.push_back(static_cast<char>((payload_length >> shift) & 0xff));
    }
  }
  if (b1 & 0x80) {
    bytes.append(kMaskingKey);
    bytes.append(Mask(payload, kMaskingKey));
  } else {
    bytes.append(payload);
  }
  return bytes;
}

std::string PayloadOf(size_t size) {
  std::string payload(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    payload[i] = static_cast<char>('a' + i % 26);
  }
  return payload;
}

// The lengths of payload that a header with the given seven bits is tried with.
std::vector<uint64_t> LengthsFor(uint8_t length7) {
  if (length7 < 126) {
    return {length7};
  }
  if (length7 == 126) {
    // The RFC asks for the fewest bytes that hold the length, and a parser still has to read a
    // length that was written in more.
    return {0, 1, 125, 126, 127, 1000};
  }
  return {0, 125, 126, 1000};
}

struct Side {
  message_type_t type;
  bool deflate_negotiated;
};

class HeaderOracleTest : public ::testing::TestWithParam<Side> {
 protected:
  void SetUp() override {
    if (GetParam().deflate_negotiated) {
      state_.global.extensions = std::string(kDeflate);
    }
  }

  ParseState Parse(std::string_view* buf, Frame* frame) {
    return ParseFrame(GetParam().type, buf, frame, &state_);
  }

  StateWrapper state_;
};

TEST_P(HeaderOracleTest, EveryHeaderIsJudgedAsTheRfcsJudgeIt) {
  size_t valid = 0;
  size_t invalid = 0;
  for (int b0 = 0; b0 < 256; ++b0) {
    for (int b1 = 0; b1 < 256; ++b1) {
      const HeaderFacts facts = FactsOf(b0, b1);
      for (const uint64_t length : LengthsFor(facts.length7)) {
        const std::string payload = PayloadOf(length);
        const std::string bytes = FrameBytes(b0, b1, length, payload);
        const std::string what = absl::Substitute("b0=$0 b1=$1 length=$2", b0, b1, length);

        state_.send = DirectionState();
        state_.recv = DirectionState();
        std::string_view buf = bytes;
        Frame frame;
        const ParseState parsed = Parse(&buf, &frame);
        if (!IsValid(facts, length, GetParam().deflate_negotiated)) {
          ++invalid;
          ASSERT_EQ(parsed, ParseState::kInvalid) << what;
          ASSERT_EQ(buf.size(), bytes.size()) << what;
          continue;
        }
        ++valid;
        ASSERT_EQ(parsed, ParseState::kSuccess) << what;
        ASSERT_TRUE(buf.empty()) << what;
        ASSERT_EQ(frame.fin, facts.fin) << what;
        ASSERT_EQ(frame.rsv, facts.rsv1 ? 0x4 : 0) << what;
        ASSERT_EQ(static_cast<uint8_t>(frame.opcode), facts.opcode) << what;
        ASSERT_EQ(frame.masked, facts.masked) << what;
        ASSERT_EQ(frame.payload_length, length) << what;
        ASSERT_EQ(frame.payload, payload) << what;
        ASSERT_TRUE(frame.first) << what;
        ASSERT_TRUE(frame.last) << what;
        ASSERT_FALSE(frame.after_gap) << what;
        ASSERT_FALSE(frame.incomplete) << what;
      }
    }
  }
  // Both kinds of header were seen, so that the comparison did not pass for want of cases.
  EXPECT_GT(valid, 1000U);
  EXPECT_GT(invalid, 1000U);
}

TEST_P(HeaderOracleTest, EveryValidFrameCanBeCutAnywhere) {
  for (int b0 = 0; b0 < 256; ++b0) {
    for (int b1 = 0; b1 < 256; ++b1) {
      const HeaderFacts facts = FactsOf(b0, b1);
      for (const uint64_t length : LengthsFor(facts.length7)) {
        if (!IsValid(facts, length, GetParam().deflate_negotiated)) {
          continue;
        }
        const std::string payload = PayloadOf(length);
        const std::string bytes = FrameBytes(b0, b1, length, payload);
        const size_t header_size = bytes.size() - payload.size();
        for (size_t size = 0; size < bytes.size(); ++size) {
          const std::string what =
              absl::Substitute("b0=$0 b1=$1 length=$2 size=$3", b0, b1, length, size);
          state_.send = DirectionState();
          state_.recv = DirectionState();
          std::string_view buf(bytes.data(), size);
          Frame frame;
          if (size < header_size) {
            ASSERT_EQ(Parse(&buf, &frame), ParseState::kNeedsMoreData) << what;
            ASSERT_EQ(buf.size(), size) << what;
            continue;
          }

          // The parser takes what is there of the payload, and the rest when it is there.
          ASSERT_EQ(Parse(&buf, &frame), ParseState::kSuccess) << what;
          ASSERT_TRUE(buf.empty()) << what;
          ASSERT_TRUE(frame.first) << what;
          ASSERT_FALSE(frame.last) << what;
          ASSERT_EQ(frame.header_size, header_size) << what;
          ASSERT_EQ(frame.payload_length, length) << what;
          const std::string beginning = frame.payload;

          buf = std::string_view(bytes).substr(size);
          ASSERT_EQ(Parse(&buf, &frame), ParseState::kSuccess) << what;
          ASSERT_TRUE(buf.empty()) << what;
          ASSERT_FALSE(frame.first) << what;
          ASSERT_TRUE(frame.last) << what;
          ASSERT_FALSE(frame.incomplete) << what;
          ASSERT_EQ(frame.payload_length, length) << what;
          ASSERT_EQ(beginning + frame.payload, payload) << what;
        }
      }
    }
  }
}

TEST_P(HeaderOracleTest, WhatTheFirstByteRulesOutIsFoundWithoutMoreBytes) {
  for (int b0 = 0; b0 < 256; ++b0) {
    // Without a payload, whether a frame is valid depends on its first byte alone.
    const bool valid = IsValid(FactsOf(b0, 0), 0, GetParam().deflate_negotiated);
    const std::string bytes(1, static_cast<char>(b0));
    state_.send = DirectionState();
    state_.recv = DirectionState();
    std::string_view buf = bytes;
    Frame frame;
    ASSERT_EQ(Parse(&buf, &frame), valid ? ParseState::kNeedsMoreData : ParseState::kInvalid)
        << absl::Substitute("b0=$0", b0);
  }
}

TEST_P(HeaderOracleTest, WhatTheFirstTwoBytesRuleOutIsFoundWithoutMoreBytes) {
  for (int b0 = 0; b0 < 256; ++b0) {
    for (int b1 = 0; b1 < 256; ++b1) {
      const HeaderFacts facts = FactsOf(b0, b1);
      // A length that is not in the two bytes can still make the frame a valid one.
      if (IsValid(facts, facts.length7 < 126 ? facts.length7 : 0, GetParam().deflate_negotiated)) {
        continue;
      }
      const std::string bytes = {static_cast<char>(b0), static_cast<char>(b1)};
      state_.send = DirectionState();
      state_.recv = DirectionState();
      std::string_view buf = bytes;
      Frame frame;
      ASSERT_EQ(Parse(&buf, &frame), ParseState::kInvalid)
          << absl::Substitute("b0=$0 b1=$1", b0, b1);
    }
  }
}

TEST_P(HeaderOracleTest, ALengthWithItsFirstBitSetIsInvalid) {
  for (const int b0 : {0x81, 0x82, 0x01, 0x02, 0x00, 0x80}) {
    for (const uint64_t length :
         {0x8000000000000000ULL, 0x8000000000000001ULL, 0xffffffffffffffffULL}) {
      for (const int mask_bit : {0x00, 0x80}) {
        const std::string bytes = FrameBytes(b0, mask_bit | 127, length, "");
        state_.send = DirectionState();
        state_.recv = DirectionState();
        std::string_view buf = bytes;
        Frame frame;
        ASSERT_EQ(Parse(&buf, &frame), ParseState::kInvalid)
            << absl::Substitute("b0=$0 length=$1", b0, length);
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Sides, HeaderOracleTest,
                         ::testing::Values(Side{message_type_t::kRequest, false},
                                           Side{message_type_t::kRequest, true},
                                           Side{message_type_t::kResponse, false},
                                           Side{message_type_t::kResponse, true}));

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
