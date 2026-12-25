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
#include <tuple>
#include <utility>
#include <vector>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/scenarios.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Gives the tracer the bytes of a connection in every way in which they can be cut into events,
// and expects the records each time that follow from what was sent. No bytes are lost here.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr message_type_t kSides[] = {message_type_t::kRequest, message_type_t::kResponse};
constexpr Pipeline::Processing kProcessings[] = {Pipeline::Processing::kAtTheEnd,
                                                 Pipeline::Processing::kAfterEachEvent};

// How many scenarios there are. A test is made for each of them when the tests are listed, which
// is before the scenarios are.
constexpr size_t kScenarios = 17;

// A stream up to this size is cut at every position, and a longer one at some.
constexpr size_t kMaxSizeForEveryCut = 3000;
// A stream up to this size is cut at every pair of positions.
constexpr size_t kMaxSizeForEveryPair = 150;

// The positions at which the stream of a side is cut: all of them if the stream is short, and
// else the ones up to a few bytes behind the beginning of each write, and some in between.
std::vector<size_t> CutPositions(const std::vector<Chunk>& chunks, message_type_t type) {
  const size_t size = StreamSize(chunks, type);
  std::vector<size_t> positions;
  if (size <= kMaxSizeForEveryCut) {
    for (size_t pos = 1; pos < size; ++pos) {
      positions.push_back(pos);
    }
    return positions;
  }
  constexpr size_t kAroundAWrite = 16;
  constexpr size_t kStep = 997;
  for (const Chunk& chunk : chunks) {
    if (chunk.type != type) {
      continue;
    }
    for (size_t pos = chunk.pos; pos < chunk.pos + kAroundAWrite && pos < size; ++pos) {
      if (pos > 0) {
        positions.push_back(pos);
      }
    }
    const size_t end = chunk.pos + chunk.bytes.size();
    for (size_t pos = end - std::min(end, kAroundAWrite); pos < end; ++pos) {
      if (pos > 0) {
        positions.push_back(pos);
      }
    }
  }
  for (size_t pos = kStep; pos < size; pos += kStep) {
    positions.push_back(pos);
  }
  return positions;
}

void Shuffle(std::vector<Chunk>* chunks, Rng* rng) {
  for (size_t i = chunks->size(); i > 1; --i) {
    std::swap((*chunks)[i - 1], (*chunks)[rng->Below(i)]);
  }
}

class DeliveryOracleTest : public ::testing::TestWithParam<std::tuple<size_t, bool>> {
 protected:
  DeliveryOracleTest()
      : scenario_(Scenarios()[std::get<0>(GetParam())]), reconstruct_(std::get<1>(GetParam())) {}

  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = reconstruct_;
    whole_ = WholeWrites(scenario_.writes);
    expected_ = FrameRecords(scenario_.messages, scenario_.conn, CurrentLimits());
  }

  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }

  std::vector<Record> Run(const std::vector<Chunk>& chunks, Pipeline::Processing processing) {
    Pipeline pipeline(scenario_.conn);
    std::vector<Record> records = pipeline.Run(chunks, processing);
    EXPECT_EQ(pipeline.error_count(), 0);
    EXPECT_EQ(pipeline.invalid_frames(), 0);
    return records;
  }

  const Scenario& scenario_;
  const bool reconstruct_;
  std::vector<Chunk> whole_;
  std::vector<Record> expected_;
};

TEST_P(DeliveryOracleTest, WholeWrites) {
  for (const Pipeline::Processing processing : kProcessings) {
    ASSERT_TRUE(SameRecords(Run(whole_, processing), expected_));
  }
}

TEST_P(DeliveryOracleTest, EveryCut) {
  for (const message_type_t type : kSides) {
    for (const size_t pos : CutPositions(whole_, type)) {
      const std::vector<Chunk> chunks = CutAt(whole_, type, {pos});
      for (const Pipeline::Processing processing : kProcessings) {
        ASSERT_TRUE(SameRecords(Run(chunks, processing), expected_))
            << magic_enum::enum_name(type) << " side cut at " << pos;
      }
    }
  }
}

TEST_P(DeliveryOracleTest, EveryPairOfCuts) {
  for (const message_type_t type : kSides) {
    const size_t size = StreamSize(whole_, type);
    if (size > kMaxSizeForEveryPair) {
      continue;
    }
    for (size_t first = 1; first < size; ++first) {
      for (size_t second = first + 1; second < size; ++second) {
        const std::vector<Chunk> chunks = CutAt(whole_, type, {first, second});
        ASSERT_TRUE(SameRecords(Run(chunks, Pipeline::Processing::kAfterEachEvent), expected_))
            << magic_enum::enum_name(type) << " side cut at " << first << " and " << second;
      }
    }
  }
}

TEST_P(DeliveryOracleTest, EventsOfEverySize) {
  const size_t longest = std::max(StreamSize(whole_, message_type_t::kRequest),
                                  StreamSize(whole_, message_type_t::kResponse));
  // One byte in an event is tried for the streams that do not take too long that way.
  const size_t smallest = longest <= 20000 ? 1 : 250;
  for (size_t size = smallest; size <= smallest + 40; ++size) {
    const std::vector<Chunk> chunks = CutEvery(whole_, size);
    for (const Pipeline::Processing processing : kProcessings) {
      ASSERT_TRUE(SameRecords(Run(chunks, processing), expected_)) << "events of " << size;
    }
  }
  for (const size_t size : {1000, 4096, 16384, 30720, 65536}) {
    const std::vector<Chunk> chunks = CutEvery(whole_, size);
    for (const Pipeline::Processing processing : kProcessings) {
      ASSERT_TRUE(SameRecords(Run(chunks, processing), expected_)) << "events of " << size;
    }
  }
}

TEST_P(DeliveryOracleTest, EventsOfRandomSizes) {
  constexpr uint64_t kSeeds = 60;
  const size_t longest = std::max(StreamSize(whole_, message_type_t::kRequest),
                                  StreamSize(whole_, message_type_t::kResponse));
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    const size_t max_size = longest <= 20000 ? rng.Between(1, 64) : rng.Between(200, 40000);
    const std::vector<Chunk> chunks = CutAtRandom(whole_, max_size, &rng);
    Pipeline pipeline(scenario_.conn);
    const std::vector<Record> records = pipeline.RunAtRandom(chunks, rng.Between(1, 8), &rng);
    ASSERT_EQ(pipeline.error_count(), 0) << "seed " << seed;
    ASSERT_TRUE(SameRecords(records, expected_)) << "seed " << seed;
  }
}

TEST_P(DeliveryOracleTest, EventsThatArriveOutOfOrder) {
  constexpr uint64_t kSeeds = 40;
  const size_t longest = std::max(StreamSize(whole_, message_type_t::kRequest),
                                  StreamSize(whole_, message_type_t::kResponse));
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    const size_t max_size = longest <= 20000 ? rng.Between(1, 64) : rng.Between(200, 40000);
    std::vector<Chunk> chunks = CutAtRandom(whole_, max_size, &rng);
    Shuffle(&chunks, &rng);
    ASSERT_TRUE(SameRecords(Run(chunks, Pipeline::Processing::kAtTheEnd), expected_))
        << "seed " << seed;
  }
}

TEST_P(DeliveryOracleTest, WritesThatAreJoinedIntoOneEvent) {
  // The time of a message is the time of the event that holds it, so that the times do not
  // follow from the writes here.
  const std::vector<Record> expected = WithoutTimestamps(expected_);
  for (const size_t max_size : {64, 1000, 30720, 1000000}) {
    const std::vector<Chunk> chunks = Join(whole_, max_size);
    for (const Pipeline::Processing processing : kProcessings) {
      ASSERT_TRUE(SameRecords(WithoutTimestamps(Run(chunks, processing)), expected))
          << "events of up to " << max_size;
    }
  }
}

std::string CaseName(const ::testing::TestParamInfo<std::tuple<size_t, bool>>& info) {
  return TestName(Scenarios()[std::get<0>(info.param)]) +
         (std::get<1>(info.param) ? "_reconstructed" : "_as_frames");
}

INSTANTIATE_TEST_SUITE_P(Scenarios, DeliveryOracleTest,
                         ::testing::Combine(::testing::Range<size_t>(0, kScenarios),
                                            ::testing::Bool()),
                         CaseName);

TEST(DeliveryOracleScenariosTest, AllScenariosAreRun) { EXPECT_EQ(Scenarios().size(), kScenarios); }

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
