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

#include <algorithm>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/strings/escaping.h>
#include <absl/strings/str_cat.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// After bytes were lost, the parser searches for the next frame, and remembers from one time to
// the next which places it is done with. These tests hold it against a parser that remembers
// nothing, and that searches all the bytes that it has each time.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

// What parsing the bytes at hand came to.
struct Outcome {
  std::vector<std::string> frames;
  size_t left = 0;
  ParseState state = ParseState::kSuccess;
};

bool operator==(const Outcome& a, const Outcome& b) {
  return a.frames == b.frames && a.left == b.left && a.state == b.state;
}

std::string Describe(const Outcome& outcome) {
  return absl::StrCat(outcome.frames.size(), " frames, ", outcome.left, " bytes left, state ",
                      magic_enum::enum_name(outcome.state));
}

// Where the bytes at hand have zeros in the place of bytes that were not captured.
using Ranges = std::vector<std::pair<size_t, size_t>>;

// Parses as many frames as there are, as a stream does it.
Outcome Parse(message_type_t type, std::string_view buf, const Ranges& uncaptured,
              StateWrapper* state) {
  HandleUncapturedRanges(type, state, buf.size(), uncaptured);
  Outcome outcome;
  while (!buf.empty()) {
    Frame frame;
    outcome.state = ParseFrame(type, &buf, &frame, state);
    if (outcome.state == ParseState::kSuccess) {
      outcome.frames.push_back(absl::StrCat(frame.ToString(), " first ", frame.first, " last ",
                                            frame.last, " gap ", frame.after_gap, " payload ",
                                            absl::BytesToHexString(frame.payload)));
    } else if (outcome.state != ParseState::kIgnored) {
      break;
    }
  }
  outcome.left = buf.size();
  return outcome;
}

// Bytes that a side can have sent, and that read as frames in many places where none starts: whole
// frames, parts of frames, bytes at random, and bytes that repeat themselves.
std::string RandomBytes(message_type_t type, size_t size, Rng* rng) {
  const bool masked = type == message_type_t::kRequest;
  std::string bytes;
  while (bytes.size() < size) {
    const uint64_t kind = rng->Below(8);
    if (kind < 4) {
      WireFrame frame;
      frame.opcode = rng->Pick(std::vector<uint8_t>{kOpContinuation, kOpText, kOpBinary, kOpPing});
      frame.fin = frame.opcode == kOpPing || rng->OneIn(2);
      frame.payload = rng->Bytes(rng->OneIn(4) ? rng->Below(200) : rng->Below(5));
      if (frame.opcode == kOpPing) {
        frame.payload.resize(std::min<size_t>(frame.payload.size(), 125));
      }
      if (masked) {
        frame.masking_key = rng->Bytes(4);
      }
      const std::string wire = Encode(frame);
      // The end of the frame, now and then.
      bytes += rng->OneIn(6) ? wire.substr(rng->Below(wire.size())) : wire;
    } else if (kind == 4) {
      bytes += rng->Bytes(rng->Below(60));
    } else if (kind == 5) {
      bytes += std::string(rng->Below(100), '\0');
    } else {
      const std::string unit = rng->Bytes(rng->Between(1, 8));
      for (uint64_t i = rng->Below(20); i > 0; --i) {
        bytes += unit;
      }
    }
  }
  bytes.resize(size);
  return bytes;
}

class SearchOracleTest : public ::testing::TestWithParam<std::tuple<int, message_type_t, bool>> {};

TEST_P(SearchOracleTest, FindsWhatASearchOfAllTheBytesFinds) {
  constexpr uint64_t kStreams = 4000;
  // A search of more bytes gives up on places that it finds too costly, and the more bytes are new
  // to it, the later it does so.
  constexpr size_t kMaxSize = 1000;
  const message_type_t type = std::get<1>(GetParam());
  const bool with_uncaptured = std::get<2>(GetParam());

  size_t kept_places = 0;
  for (uint64_t i = 0; i < kStreams; ++i) {
    const uint64_t seed = std::get<0>(GetParam()) * kStreams + i;
    Rng rng(seed);
    std::string stream = RandomBytes(type, rng.Between(1, kMaxSize), &rng);
    Ranges uncaptured;
    if (with_uncaptured) {
      const size_t begin = rng.Below(stream.size());
      const size_t end = std::min<size_t>(stream.size(), begin + rng.Between(1, 100));
      std::fill(stream.begin() + begin, stream.begin() + end, '\0');
      uncaptured.emplace_back(begin, end);
    }

    StateWrapper state;
    state.global.extensions = rng.OneIn(2) ? "permessage-deflate" : "";
    HandleStreamGap(type, &state, /*size=*/0);
    const DirectionState& direction = type == message_type_t::kRequest ? state.send : state.recv;

    const size_t max_event = rng.Between(1, 200);
    size_t begin = 0;
    for (size_t end = 0; end < stream.size();) {
      end = std::min<size_t>(stream.size(), end + rng.Between(1, max_event));
      const std::string_view buf = std::string_view(stream).substr(begin, end - begin);
      Ranges at_hand;
      for (const auto& [first, last] : uncaptured) {
        if (first < end && begin < last) {
          at_hand.emplace_back(std::max(first, begin) - begin, std::min(last, end) - begin);
        }
      }

      StateWrapper forgetful = state;
      DirectionState* other = type == message_type_t::kRequest ? &forgetful.send : &forgetful.recv;
      kept_places += other->undecided.size();
      other->searched = 0;
      other->undecided.clear();

      const Outcome outcome = Parse(type, buf, at_hand, &state);
      const Outcome expected = Parse(type, buf, at_hand, &forgetful);
      ASSERT_TRUE(outcome == expected)
          << "seed " << seed << ", bytes " << begin << " to " << end
          << "\n  actual:   " << Describe(outcome) << "\n  expected: " << Describe(expected);
      ASSERT_EQ(direction.searching, other->searching) << "seed " << seed;
      ASSERT_EQ(direction.search_from_event, other->search_from_event) << "seed " << seed;
      ASSERT_TRUE(!direction.searching || direction.searched <= outcome.left) << "seed " << seed;
      begin = end - outcome.left;

      // A stream drops the bytes that are not frames, and tells the parser.
      if (outcome.state == ParseState::kInvalid || rng.OneIn(20)) {
        begin = end;
        HandleStreamGap(type, &state, /*size=*/0);
      }
    }
  }
  // The searches had places to remember.
  EXPECT_GT(kept_places, kStreams);
}

INSTANTIATE_TEST_SUITE_P(Seeds, SearchOracleTest,
                         ::testing::Combine(::testing::Range(0, 4),
                                            ::testing::Values(message_type_t::kRequest,
                                                              message_type_t::kResponse),
                                            ::testing::Bool()));

// A search gives up on places if the bytes read as frames in too many of them. The frames that
// follow are found all the same.
TEST(SearchOracleHostileTest, FramesBehindBytesThatKeepASearchBusyAreFound) {
  constexpr size_t kSize = 200000;
  constexpr message_type_t kType = message_type_t::kResponse;
  // Every other place starts a message that frames without an end continue.
  const std::string unit("\x01\x02\x00\x00\x00\x02", 6);
  std::string stream;
  while (stream.size() < kSize) {
    stream += unit;
  }
  // What breaks the last of these messages: a byte that no frame begins with.
  stream += std::string(300, '\x7f');
  const size_t frames_begin = stream.size();
  constexpr int kFrames = 20;
  for (int i = 0; i < kFrames; ++i) {
    WireFrame frame;
    frame.payload = absl::StrCat("message ", i);
    stream += Encode(frame);
  }

  for (const size_t event_size : {size_t{1000}, size_t{30720}, stream.size()}) {
    StateWrapper state;
    HandleStreamGap(kType, &state, /*size=*/0);
    std::vector<std::string> payloads;
    size_t begin = 0;
    for (size_t end = 0; end < stream.size();) {
      end = std::min(stream.size(), end + event_size);
      std::string_view buf = std::string_view(stream).substr(begin, end - begin);
      while (!buf.empty()) {
        Frame frame;
        const ParseState s = ParseFrame(kType, &buf, &frame, &state);
        if (s == ParseState::kSuccess) {
          payloads.push_back(frame.payload);
        } else if (s != ParseState::kIgnored) {
          break;
        }
      }
      begin = end - buf.size();
      ASSERT_LE(state.recv.undecided.size(), 4096U);
    }
    ASSERT_FALSE(payloads.empty()) << "events of " << event_size << " bytes";
    EXPECT_EQ(payloads.back(), absl::StrCat("message ", kFrames - 1))
        << "events of " << event_size << " bytes, frames from " << frames_begin << " on";
  }
}

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
