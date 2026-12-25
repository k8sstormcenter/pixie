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
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/strings/str_cat.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/scenarios.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Takes bytes away from the tracer, the two ways in which it loses them: bytes of a write that
// were not captured, in whose place there are zeros, and events that never arrive. Where the
// tracer can tell what it lost, the records are compared with the ones that follow from what was
// sent and what was lost. Everywhere, no record may show what was not sent.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr message_type_t kSides[] = {message_type_t::kRequest, message_type_t::kResponse};
constexpr Pipeline::Processing kProcessings[] = {Pipeline::Processing::kAtTheEnd,
                                                 Pipeline::Processing::kAfterEachEvent};
constexpr size_t kScenarios = 17;

// How many pairs of a first and a last lost frame are tried for a side, and how many places of
// a loss that begins and ends anywhere.
constexpr size_t kMaxFramePairs = 400;
constexpr size_t kMaxPlaces = 600;
// A stream up to this size is also given to the tracer in events of a few bytes, and a loss is
// tried at more of its places.
constexpr size_t kMaxSizeForSmallEvents = 20000;

enum class Loss { kNotCaptured, kMissing };

std::vector<Chunk> Lose(const std::vector<Chunk>& chunks, Loss loss, message_type_t type,
                        size_t begin, size_t end) {
  return loss == Loss::kNotCaptured ? Blank(chunks, type, begin, end)
                                    : Drop(chunks, type, begin, end);
}

// A frame of a message, and where it is in the stream of its side.
struct PlacedFrame {
  // Which of the messages of the scenario the frame belongs to, and which of its frames it is.
  size_t message = 0;
  size_t index = 0;
  size_t begin = 0;
  size_t payload = 0;
  size_t end = 0;
};

std::vector<PlacedFrame> FramesOf(const Scenario& scenario, message_type_t type) {
  std::vector<PlacedFrame> frames;
  size_t offset = 0;
  for (size_t i = 0; i < scenario.messages.size(); ++i) {
    const Sent& sent = scenario.messages[i];
    if (sent.type != type) {
      continue;
    }
    for (size_t f = 0; f < sent.frame_spans.size(); ++f) {
      const FrameSpan& span = sent.frame_spans[f];
      PlacedFrame frame;
      frame.message = i;
      frame.index = f;
      frame.begin = offset + span.begin;
      frame.payload = offset + span.payload;
      frame.end = offset + span.end;
      frames.push_back(frame);
    }
    offset += sent.wire.size();
  }
  return frames;
}

bool IsControlOpcode(uint8_t opcode) { return opcode & 0x8; }

// Whether the tracer inflates a message.
bool IsInflated(const Sent& sent, const Connection& conn, const Limits& limits) {
  return sent.compressed && limits.reconstruct && DeflateNegotiated(conn);
}

// The record of a data message of which the tracer saw the given number of frames, and then
// learned that bytes were lost.
Record IncompleteRecord(const Sent& sent, const Connection& conn, const Limits& limits,
                        size_t frames_seen) {
  Record record = FrameRecord(sent, conn, limits);
  record.msg.payload = std::string(kRemovedIncomplete);
  record.msg.removed = true;
  record.msg.fragments = frames_seen;
  record.msg.payload_size = 0;
  for (size_t f = 0; f < frames_seen; ++f) {
    record.msg.payload_size += sent.frame_spans[f].end - sent.frame_spans[f].payload;
  }
  return record;
}

// What the loss of compressed bytes of a side does to the compressed messages that the side
// sends later: if each is deflated with the window that the ones before it left, none of them
// can be inflated any more.
void BreakDeflateStream(const Scenario& scenario, const Limits& limits, message_type_t type,
                        size_t first_message, std::vector<std::optional<Record>>* expected) {
  if (!DeflateOptions(scenario.conn, type).context_takeover) {
    return;
  }
  for (size_t i = first_message; i < scenario.messages.size(); ++i) {
    const Sent& sent = scenario.messages[i];
    if (sent.type != type || !IsInflated(sent, scenario.conn, limits) ||
        !(*expected)[i].has_value()) {
      continue;
    }
    Message& msg = (*expected)[i]->msg;
    msg.payload = std::string(kRemovedCompressed);
    msg.payload_size = sent.wire_payload_size;
    msg.removed = true;
  }
}

std::vector<std::optional<Record>> AllRecords(const Scenario& scenario, const Limits& limits) {
  std::vector<std::optional<Record>> expected;
  for (const Sent& sent : scenario.messages) {
    expected.push_back(FrameRecord(sent, scenario.conn, limits));
  }
  return expected;
}

std::vector<Record> Shown(const std::vector<std::optional<Record>>& expected) {
  std::vector<Record> records;
  for (const std::optional<Record>& record : expected) {
    if (record.has_value()) {
      records.push_back(record.value());
    }
  }
  return records;
}

// The records that are expected if bytes of the payload of one frame were lost, from one
// position of the stream up to another one. The header of the frame says where the frame ends,
// so that the tracer finds the frames that follow, whichever way the bytes were lost.
std::vector<Record> ExpectedWithoutPayloadBytes(const Scenario& scenario, const Limits& limits,
                                                Loss loss, const std::vector<PlacedFrame>& frames,
                                                size_t index, size_t begin, size_t end) {
  const PlacedFrame& frame = frames[index];
  const Sent& sent = scenario.messages[frame.message];
  std::vector<std::optional<Record>> expected = AllRecords(scenario, limits);

  // The tracer keeps the beginning of the payload of a frame, and all of it if it inflates the
  // message. Bytes that it does not keep are not missed.
  const size_t size = frame.end - frame.payload;
  const bool inflated = IsInflated(sent, scenario.conn, limits);
  const bool whole = IsControlOpcode(sent.opcode) || inflated;
  const size_t kept = whole ? size : std::min(size, limits.kept());
  if (begin - frame.payload >= kept) {
    return Shown(expected);
  }

  if (IsControlOpcode(sent.opcode)) {
    // A control frame says nothing without its payload.
    expected[frame.message].reset();
    return Shown(expected);
  }

  // Zeros stand in the place of bytes that were not captured, and bytes that are kept follow
  // missing ones: either way the tracer has the frame to its end, and knows that it is not
  // whole.
  const bool kept_to_the_end = loss == Loss::kNotCaptured || end - frame.payload < kept;
  if (kept_to_the_end) {
    expected[frame.message] = IncompleteRecord(sent, scenario.conn, limits, sent.frames);
    if (inflated) {
      BreakDeflateStream(scenario, limits, sent.type, frame.message + 1, &expected);
    }
    return Shown(expected);
  }

  // Nothing that the tracer keeps of the frame follows the missing bytes. The tracer learns
  // from the next frame that the message is over, and takes the bytes for lost between frames.
  if (index + 1 == frames.size()) {
    expected[frame.message].reset();
    return Shown(expected);
  }
  expected[frame.message] = IncompleteRecord(sent, scenario.conn, limits, frame.index + 1);
  BreakDeflateStream(scenario, limits, sent.type, frame.message + 1, &expected);
  return Shown(expected);
}

// The records that are expected if the frames of a side from the given one to another given
// one were lost.
std::vector<Record> ExpectedWithoutFrames(const Scenario& scenario, const Limits& limits,
                                          message_type_t type,
                                          const std::vector<PlacedFrame>& frames, size_t first,
                                          size_t last) {
  std::vector<std::optional<Record>> expected = AllRecords(scenario, limits);
  // The tracer learns of the loss from the first frame that arrives after it.
  const bool frame_after = last + 1 < frames.size();

  for (size_t i = first; i <= last; ++i) {
    const PlacedFrame& frame = frames[i];
    const Sent& sent = scenario.messages[frame.message];
    // What the frames before the first lost one of its message are shown as.
    const bool first_of_message = i == first || frames[i - 1].message != frame.message;
    if (!first_of_message) {
      continue;
    }
    if (frame.index == 0 || IsControlOpcode(sent.opcode) || !frame_after) {
      expected[frame.message].reset();
    } else {
      expected[frame.message] = IncompleteRecord(sent, scenario.conn, limits, frame.index);
    }
  }
  if (frame_after) {
    BreakDeflateStream(scenario, limits, type, frames[last].message + 1, &expected);
  }
  return Shown(expected);
}

class LossOracleTest : public ::testing::TestWithParam<std::tuple<size_t, bool, Loss>> {
 protected:
  LossOracleTest()
      : scenario_(Scenarios()[std::get<0>(GetParam())]),
        reconstruct_(std::get<1>(GetParam())),
        loss_(std::get<2>(GetParam())) {}

  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = reconstruct_;
    limits_ = CurrentLimits();
    whole_ = WholeWrites(scenario_.writes);
    expected_ = FrameRecords(scenario_.messages, scenario_.conn, limits_);
  }

  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }

  // Whether the frames of the scenario are where its messages say.
  bool HasFrames() const {
    if (scenario_.writes.size() != scenario_.messages.size()) {
      return false;
    }
    for (const Sent& sent : scenario_.messages) {
      if (sent.frame_spans.size() != sent.frames) {
        return false;
      }
    }
    return true;
  }

  std::vector<Record> Run(const std::vector<Chunk>& chunks, Pipeline::Processing processing) {
    Pipeline pipeline(scenario_.conn);
    return pipeline.Run(chunks, processing);
  }

  const Scenario& scenario_;
  const bool reconstruct_;
  const Loss loss_;
  Limits limits_;
  std::vector<Chunk> whole_;
  std::vector<Record> expected_;
};

TEST_P(LossOracleTest, BytesOfOnePayload) {
  if (!HasFrames()) {
    return;
  }
  for (const message_type_t type : kSides) {
    const std::vector<PlacedFrame> frames = FramesOf(scenario_, type);
    for (size_t index = 0; index < frames.size(); ++index) {
      const PlacedFrame& frame = frames[index];
      const size_t size = frame.end - frame.payload;
      if (size == 0) {
        continue;
      }
      // Places at both ends of the payload, in its middle, and around the end of what is kept.
      std::vector<size_t> offsets = {0, 1, size / 2, size - 1};
      for (const size_t limit : {limits_.kept(), size_t{64 * 1024}}) {
        for (const size_t offset : {limit - 1, limit, limit + 1}) {
          offsets.push_back(offset);
        }
      }
      for (const size_t offset : offsets) {
        if (offset >= size) {
          continue;
        }
        for (const size_t lost : {size_t{1}, size_t{2}, size - offset}) {
          if (offset + lost > size) {
            continue;
          }
          const size_t begin = frame.payload + offset;
          const std::vector<Chunk> chunks = Lose(whole_, loss_, type, begin, begin + lost);
          const std::vector<Record> expected = ExpectedWithoutPayloadBytes(
              scenario_, limits_, loss_, frames, index, begin, begin + lost);
          for (const Pipeline::Processing processing : kProcessings) {
            ASSERT_TRUE(SameRecords(Run(chunks, processing), expected))
                << magic_enum::enum_name(type) << " side, message " << frame.message << ", frame "
                << frame.index << ", " << lost << " bytes from " << offset << " of the payload";
          }
          if (StreamSize(whole_, type) > kMaxSizeForSmallEvents) {
            continue;
          }
          ASSERT_TRUE(SameRecords(Run(CutEvery(chunks, 5), Pipeline::Processing::kAfterEachEvent),
                                  expected))
              << magic_enum::enum_name(type) << " side, message " << frame.message << ", frame "
              << frame.index << ", " << lost << " bytes from " << offset << ", in small events";
        }
      }
    }
  }
}

TEST_P(LossOracleTest, WholeFrames) {
  if (!HasFrames()) {
    return;
  }
  for (const message_type_t type : kSides) {
    const std::vector<PlacedFrame> frames = FramesOf(scenario_, type);
    const size_t pairs = frames.size() * (frames.size() + 1) / 2;
    const size_t step = pairs / kMaxFramePairs + 1;
    size_t pair = 0;
    for (size_t first = 0; first < frames.size(); ++first) {
      for (size_t last = first; last < frames.size(); ++last) {
        if (pair++ % step != 0) {
          continue;
        }
        const std::vector<Chunk> chunks =
            Lose(whole_, loss_, type, frames[first].begin, frames[last].end);
        const std::vector<Record> expected =
            ExpectedWithoutFrames(scenario_, limits_, type, frames, first, last);
        for (const Pipeline::Processing processing : kProcessings) {
          ASSERT_TRUE(SameRecords(Run(chunks, processing), expected))
              << magic_enum::enum_name(type) << " side, frames " << first << " to " << last;
        }
      }
    }
  }
}

TEST_P(LossOracleTest, BytesAnywhere) {
  for (const message_type_t type : kSides) {
    const message_type_t other =
        type == message_type_t::kRequest ? message_type_t::kResponse : message_type_t::kRequest;
    const size_t size = StreamSize(whole_, type);
    if (size == 0) {
      continue;
    }
    const size_t step = size / (size <= kMaxSizeForSmallEvents ? kMaxPlaces : kMaxPlaces / 10) + 1;
    for (size_t begin = 0; begin < size; begin += step) {
      for (const size_t lost : {size_t{1}, size_t{3}, size_t{20}, size_t{150}, size - begin}) {
        const size_t end = std::min(begin + lost, size);
        const std::vector<Chunk> chunks = Lose(whole_, loss_, type, begin, end);
        for (const Pipeline::Processing processing : kProcessings) {
          const std::vector<Record> records = Run(chunks, processing);
          const std::string what =
              absl::StrCat(magic_enum::enum_name(type), " side, bytes ", begin, " to ", end);
          // The other side lost nothing.
          ASSERT_EQ(DescribeSide(records, other), DescribeSide(expected_, other)) << what;
          ASSERT_TRUE(SoundRecords(records, expected_)) << what;
        }
      }
    }
  }
}

TEST_P(LossOracleTest, BytesAnywhereInEventsOfRandomSizes) {
  constexpr uint64_t kSeeds = 150;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    const message_type_t type = rng.OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
    const size_t size = StreamSize(whole_, type);
    if (size == 0) {
      continue;
    }
    const size_t begin = rng.Below(size);
    const size_t end = std::min(size, begin + rng.Between(1, 300));
    std::vector<Chunk> chunks = Lose(whole_, loss_, type, begin, end);
    chunks =
        CutAtRandom(chunks, size <= 20000 ? rng.Between(1, 64) : rng.Between(500, 40000), &rng);
    Pipeline pipeline(scenario_.conn);
    const std::vector<Record> records = pipeline.RunAtRandom(chunks, rng.Between(1, 6), &rng);
    ASSERT_TRUE(SoundRecords(records, expected_))
        << "seed " << seed << ": " << magic_enum::enum_name(type) << " side, bytes " << begin
        << " to " << end;
  }
}

std::string CaseName(const ::testing::TestParamInfo<std::tuple<size_t, bool, Loss>>& info) {
  return absl::StrCat(TestName(Scenarios()[std::get<0>(info.param)]),
                      std::get<1>(info.param) ? "_reconstructed" : "_as_frames",
                      std::get<2>(info.param) == Loss::kNotCaptured ? "_not_captured" : "_missing");
}

INSTANTIATE_TEST_SUITE_P(Scenarios, LossOracleTest,
                         ::testing::Combine(::testing::Range<size_t>(0, kScenarios),
                                            ::testing::Bool(),
                                            ::testing::Values(Loss::kNotCaptured, Loss::kMissing)),
                         CaseName);

TEST(LossOracleScenariosTest, AllScenariosAreRun) { EXPECT_EQ(Scenarios().size(), kScenarios); }

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
