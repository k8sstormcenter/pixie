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
#include <iterator>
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
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/loss_model.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/scenarios.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Takes bytes away from the tracer, the two ways in which it loses them: bytes of a write that
// were not captured, in whose place there are zeros, and events that never arrive. Where the
// tracer can tell what it lost, the records are compared with the ones that follow from what was
// sent and what was lost. Where a header was lost, the messages before the loss and the ones after
// it have to be there, and no record may show what was not sent.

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

  std::vector<Record> Run(const std::vector<Chunk>& chunks, Pipeline::Processing processing) {
    Pipeline pipeline(scenario_.conn);
    return pipeline.Run(chunks, processing);
  }

  Scenario scenario_;
  const bool reconstruct_;
  const Loss loss_;
  Limits limits_;
  std::vector<Chunk> whole_;
  std::vector<Record> expected_;
};

TEST_P(LossOracleTest, BytesOfOnePayload) {
  if (!HasPlacedFrames(scenario_)) {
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
  if (!HasPlacedFrames(scenario_)) {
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

message_type_t OtherSide(message_type_t type) {
  return type == message_type_t::kRequest ? message_type_t::kResponse : message_type_t::kRequest;
}

// How many losses there were, and how many of them the bytes left a doubt after.
struct Tally {
  int losses = 0;
  int missed = 0;
  int made_up = 0;

  void Add(Doubt doubt) {
    ++losses;
    missed += doubt == Doubt::kFramesAreMissed ? 1 : 0;
    made_up += doubt == Doubt::kFramesAreMadeUp ? 1 : 0;
  }
};

// Losses that begin and end anywhere, in the headers of frames too.
class LossAnywhereTest : public LossOracleTest {
 protected:
  void SetUp() override {
    size_before_[0] = StreamSize(WholeWrites(scenario_.writes), kSides[0]);
    size_before_[1] = StreamSize(WholeWrites(scenario_.writes), kSides[1]);
    scenario_ = WithMessagesAfter(scenario_);
    LossOracleTest::SetUp();
  }

  // The size of what a side sent before the messages that were added to the scenario.
  size_t SizeBefore(message_type_t type) const { return size_before_[type == kSides[0] ? 0 : 1]; }

  // If it is not known where the frames of the scenario are, Check() asks for no more than that
  // nothing is made up, and nothing is known of a doubt.
  Doubt DoubtOf(message_type_t type, const std::vector<Chunk>& chunks, size_t end) const {
    return HasPlacedFrames(scenario_) ? DoubtAfterLoss(scenario_, type, chunks, end) : Doubt::kNone;
  }

  // Whether the records are what is expected after a loss of the given bytes of a side.
  ::testing::AssertionResult Check(const std::vector<Record>& records, message_type_t type,
                                   size_t begin, size_t end, Doubt doubt) const {
    // The other side lost nothing.
    const message_type_t other = OtherSide(type);
    if (DescribeSide(records, other) != DescribeSide(expected_, other)) {
      return SameRecords(records, expected_);
    }
    if (!HasPlacedFrames(scenario_)) {
      return SoundRecords(records, expected_);
    }
    return RecordsAfterLoss(records, scenario_, limits_, loss_, type, begin, end, doubt);
  }

 private:
  size_t size_before_[2] = {};
};

TEST_P(LossAnywhereTest, InWholeWrites) {
  Tally tally;
  for (const message_type_t type : kSides) {
    const size_t size = SizeBefore(type);
    if (size == 0) {
      continue;
    }
    const size_t step = size / (size <= kMaxSizeForSmallEvents ? kMaxPlaces : kMaxPlaces / 10) + 1;
    for (size_t begin = 0; begin < size; begin += step) {
      for (const size_t lost : {size_t{1}, size_t{3}, size_t{20}, size_t{150}, size - begin}) {
        const size_t end = std::min(begin + lost, size);
        const std::vector<Chunk> chunks = Lose(whole_, loss_, type, begin, end);
        const Doubt doubt = DoubtOf(type, chunks, end);
        tally.Add(doubt);
        for (const Pipeline::Processing processing : kProcessings) {
          ASSERT_TRUE(Check(Run(chunks, processing), type, begin, end, doubt))
              << magic_enum::enum_name(type) << " side, bytes " << begin << " to " << end;
        }
      }
    }
  }
  // Most of the losses were compared in full.
  EXPECT_LE((tally.missed + tally.made_up) * 2, tally.losses);
  RecordProperty("losses", tally.losses);
  RecordProperty("missed", tally.missed);
  RecordProperty("made_up", tally.made_up);
}

TEST_P(LossAnywhereTest, InEventsOfRandomSizes) {
  constexpr uint64_t kSeeds = 150;
  Tally tally;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    const message_type_t type =
        rng.Pick(std::vector<message_type_t>(std::begin(kSides), std::end(kSides)));
    const size_t size = SizeBefore(type);
    if (size == 0) {
      continue;
    }
    const size_t begin = rng.Below(size);
    const size_t end = std::min(size, begin + rng.Between(1, 300));
    std::vector<Chunk> chunks = Lose(whole_, loss_, type, begin, end);
    chunks =
        CutAtRandom(chunks, size <= 20000 ? rng.Between(1, 64) : rng.Between(500, 40000), &rng);
    const Doubt doubt = DoubtOf(type, chunks, end);
    tally.Add(doubt);
    Pipeline pipeline(scenario_.conn);
    const std::vector<Record> records = pipeline.RunAtRandom(chunks, rng.Between(1, 6), &rng);
    ASSERT_TRUE(Check(records, type, begin, end, doubt))
        << "seed " << seed << ": " << magic_enum::enum_name(type) << " side, bytes " << begin
        << " to " << end;
  }
  EXPECT_LE((tally.missed + tally.made_up) * 2, tally.losses);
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

INSTANTIATE_TEST_SUITE_P(Scenarios, LossAnywhereTest,
                         ::testing::Combine(::testing::Range<size_t>(0, kScenarios),
                                            ::testing::Bool(),
                                            ::testing::Values(Loss::kNotCaptured, Loss::kMissing)),
                         CaseName);

// A data message in several frames, with control frames between them (RFC 6455, section 5.5).
class InterleavedLossTest
    : public ::testing::TestWithParam<std::tuple<message_type_t, bool, bool, Loss>> {
 protected:
  // A frame of the one write that holds the data message and the control frames.
  struct Place {
    // Which of the control frames it is, or nothing for a frame of the data message.
    std::optional<size_t> control;
    size_t begin = 0;
    size_t payload = 0;
    size_t end = 0;
  };

  InterleavedLossTest()
      : type_(std::get<0>(GetParam())),
        reconstruct_(std::get<1>(GetParam())),
        compressed_(std::get<2>(GetParam())),
        loss_(std::get<3>(GetParam())) {}

  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = reconstruct_;
    limits_ = CurrentLimits();
  }
  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }

  // Sends the message in the given number of frames. Each two bits of `controls` say how many
  // control frames there are after one of them.
  void Send(size_t frames, uint32_t controls) {
    Connection conn;
    if (compressed_) {
      conn.extensions = "permessage-deflate";
    }
    Session session(conn, /*seed=*/100 * frames + controls);
    Rng rng(controls);

    Shape shape;
    shape.compressed = compressed_;
    for (size_t i = 0; i + 1 < frames; ++i) {
      // One of the frames has no payload.
      shape.frame_sizes.push_back(i == 1 ? 0 : 5 + 7 * i);
    }
    session.Send(type_, kOpBinary, rng.Bytes(100), shape);
    data_ = session.sent().back();

    places_.clear();
    controls_.clear();
    Sent write = data_;
    write.wire.clear();
    for (size_t i = 0; i < frames; ++i) {
      const FrameSpan& span = data_.frame_spans[i];
      Add(data_.wire, span, std::nullopt, &write);
      const uint32_t count = i + 1 < frames ? (controls >> (2 * i)) & 3 : 0;
      for (uint32_t j = 0; j < count; ++j) {
        const std::string payload = j == 1 ? "" : absl::StrCat("control ", i, j);
        session.Send(type_, j == 0 ? kOpPing : kOpPong, payload);
        controls_.push_back(session.sent().back());
        controls_.back().timestamp_ns = data_.timestamp_ns;
        Add(controls_.back().wire, controls_.back().frame_spans[0], controls_.size() - 1, &write);
      }
    }

    Scenario scenario;
    scenario.conn = conn;
    scenario.writes = {write};
    after_ = WithMessagesAfter(scenario);
    chunks_ = WholeWrites(after_.writes);
  }

  // The records if the frames from the given one to another given one did not arrive, or if bytes
  // of the payload of a frame did not.
  std::vector<Record> WithoutFrames(size_t first, size_t last) const {
    std::vector<Record> records;
    size_t seen = 0;
    bool over = false;
    for (size_t i = 0; i < places_.size(); ++i) {
      const bool lost = first <= i && i <= last;
      if (!lost) {
        AddRecord(places_[i], &seen, &over, &records);
      }
      if (i == last) {
        // The next frame tells that bytes were lost, but not which ones.
        EndMessage(seen, &over, &records);
      }
    }
    return WithRecordsAfter(std::move(records));
  }

  std::vector<Record> WithoutPayloadBytes(size_t index, bool to_the_end) const {
    std::vector<Record> records;
    size_t seen = 0;
    bool over = false;
    const bool control_lost = places_[index].control.has_value();
    for (size_t i = 0; i < places_.size(); ++i) {
      if (i != index) {
        AddRecord(places_[i], &seen, &over, &records);
      } else if (!control_lost && to_the_end) {
        ++seen;
        EndMessage(seen, &over, &records);
      } else if (!control_lost) {
        AddRecord(places_[i], &seen, &over, &records);
      }
    }
    if (!control_lost && !to_the_end) {
      for (Record& record : records) {
        if (record.msg.opcode == Opcode::kBinary) {
          record = IncompleteRecord(data_, after_.conn, limits_, data_.frames);
        }
      }
    }
    return WithRecordsAfter(std::move(records));
  }

  ::testing::AssertionResult Check(size_t begin, size_t end,
                                   const std::vector<Record>& expected) const {
    const std::vector<Chunk> chunks = Lose(chunks_, loss_, type_, begin, end);
    for (const Pipeline::Processing processing : kProcessings) {
      Pipeline pipeline(after_.conn);
      const ::testing::AssertionResult same =
          SameRecords(pipeline.Run(chunks, processing), expected);
      if (!same) {
        return ::testing::AssertionFailure()
               << magic_enum::enum_name(processing) << ", without bytes " << begin << " to " << end
               << ": " << same.message();
      }
    }
    return ::testing::AssertionSuccess();
  }

  const message_type_t type_;
  const bool reconstruct_;
  const bool compressed_;
  const Loss loss_;
  Limits limits_;
  Sent data_;
  std::vector<Sent> controls_;
  std::vector<Place> places_;
  // The write, and messages that follow it.
  Scenario after_;
  std::vector<Chunk> chunks_;

 private:
  void Add(const std::string& wire, const FrameSpan& span, std::optional<size_t> control,
           Sent* write) {
    Place place;
    place.control = control;
    place.begin = write->wire.size();
    place.payload = place.begin + span.payload - span.begin;
    place.end = place.begin + span.end - span.begin;
    places_.push_back(place);
    write->wire.append(wire, span.begin, span.end - span.begin);
  }

  void AddRecord(const Place& place, size_t* seen, bool* over, std::vector<Record>* records) const {
    if (place.control.has_value()) {
      records->push_back(FrameRecord(controls_[place.control.value()], after_.conn, limits_));
    } else if (!*over && ++*seen == data_.frames) {
      records->push_back(FrameRecord(data_, after_.conn, limits_));
      *over = true;
    }
  }

  void EndMessage(size_t seen, bool* over, std::vector<Record>* records) const {
    if (!*over && seen > 0) {
      records->push_back(IncompleteRecord(data_, after_.conn, limits_, seen));
    }
    *over = true;
  }

  std::vector<Record> WithRecordsAfter(std::vector<Record> records) const {
    for (const Record& record : FrameRecords(after_.messages, after_.conn, limits_)) {
      records.push_back(record);
    }
    return records;
  }
};

// The numbers of control frames after each of up to four frames.
constexpr uint32_t kMaxFrames = 4;
constexpr uint32_t kControls[] = {0,      0b01,     0b10,     0b0100,   0b0101,
                                  0b1001, 0b010000, 0b010101, 0b100110, 0b111111};

TEST_P(InterleavedLossTest, WholeFrames) {
  for (size_t frames = 2; frames <= kMaxFrames; ++frames) {
    for (const uint32_t controls : kControls) {
      Send(frames, controls);
      for (size_t first = 0; first < places_.size(); ++first) {
        for (size_t last = first; last < places_.size(); ++last) {
          ASSERT_TRUE(Check(places_[first].begin, places_[last].end, WithoutFrames(first, last)))
              << frames << " frames, controls " << controls << ", without frames " << first
              << " to " << last;
        }
      }
    }
  }
}

TEST_P(InterleavedLossTest, BytesOfOnePayload) {
  for (size_t frames = 2; frames <= kMaxFrames; ++frames) {
    for (const uint32_t controls : kControls) {
      Send(frames, controls);
      for (size_t index = 0; index < places_.size(); ++index) {
        const Place& place = places_[index];
        for (size_t begin = place.payload; begin < place.end; ++begin) {
          for (const size_t end : {begin + 1, (begin + place.end + 1) / 2, place.end}) {
            const bool to_the_end = loss_ == Loss::kMissing && end == place.end;
            ASSERT_TRUE(Check(begin, end, WithoutPayloadBytes(index, to_the_end)))
                << frames << " frames, controls " << controls << ", frame " << index;
          }
        }
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Sides, InterleavedLossTest,
                         ::testing::Combine(::testing::ValuesIn(kSides), ::testing::Bool(),
                                            ::testing::Bool(),
                                            ::testing::Values(Loss::kNotCaptured, Loss::kMissing)));

class RandomLossTest : public ::testing::TestWithParam<std::tuple<int, bool>> {
 protected:
  void SetUp() override { FLAGS_stirling_websocket_reconstruct_messages = std::get<1>(GetParam()); }
  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }
};

TEST_P(RandomLossTest, RecordsAreTheOnesThatWereNotLost) {
  constexpr uint64_t kSessions = 250;
  constexpr int kLosses = 12;
  const Limits limits = CurrentLimits();
  Tally tally;
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = std::get<0>(GetParam()) * kSessions + i + 1;
    const Scenario before = RandomScenario(seed);
    const Scenario scenario = WithMessagesAfter(before);
    ASSERT_TRUE(HasPlacedFrames(scenario)) << "seed " << seed;
    const std::vector<Chunk> whole = WholeWrites(scenario.writes);
    const std::vector<Record> all = FrameRecords(scenario.messages, scenario.conn, limits);

    Rng rng(seed);
    for (int j = 0; j < kLosses; ++j) {
      const message_type_t type =
          rng.OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
      const size_t size = StreamSize(WholeWrites(before.writes), type);
      if (size == 0) {
        continue;
      }
      const Loss loss = rng.OneIn(2) ? Loss::kNotCaptured : Loss::kMissing;
      const size_t begin = rng.Below(size);
      const size_t end = std::min(size, begin + rng.Between(1, rng.OneIn(2) ? 8 : 800));
      std::vector<Chunk> chunks = Lose(whole, loss, type, begin, end);
      if (rng.OneIn(2)) {
        chunks = CutAtRandom(chunks, rng.OneIn(2) ? 64 : 1500, &rng);
      }
      const Doubt doubt = DoubtAfterLoss(scenario, type, chunks, end);
      tally.Add(doubt);

      Pipeline pipeline(scenario.conn);
      const std::vector<Record> records = pipeline.RunAtRandom(chunks, rng.Between(1, 6), &rng);
      const std::string what =
          absl::StrCat("seed ", seed, ", loss ", j, ": ", magic_enum::enum_name(type),
                       " side, bytes ", begin, " to ", end);
      const message_type_t other = OtherSide(type);
      ASSERT_EQ(DescribeSide(records, other), DescribeSide(all, other)) << what;
      ASSERT_TRUE(RecordsAfterLoss(records, scenario, limits, loss, type, begin, end, doubt))
          << what;
    }
  }
  // How often the bytes after a loss read as something else than what they are. About one place
  // in 50 reads as a header, and one in 128 of these ends where a given frame starts.
  EXPECT_GT(tally.losses, 1000);
  EXPECT_LE(tally.missed, tally.losses / 20);
  EXPECT_LE(tally.made_up, tally.losses / 50);
  RecordProperty("losses", tally.losses);
  RecordProperty("missed", tally.missed);
  RecordProperty("made_up", tally.made_up);
}

INSTANTIATE_TEST_SUITE_P(Seeds, RandomLossTest,
                         ::testing::Combine(::testing::Range(0, 8), ::testing::Bool()));

TEST(LossOracleScenariosTest, AllScenariosAreRun) { EXPECT_EQ(Scenarios().size(), kScenarios); }

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
