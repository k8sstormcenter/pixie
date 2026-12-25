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
#include <chrono>
#include <iterator>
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
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/scenarios.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/tracked_connection.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Follows whole connections through the tracer, from the request that opens them until after they
// were closed: the traced process is the client or the server, the bytes arrive in events of any
// size and in any number of iterations, the connection is idle for any time, and bytes are lost.
// The records have to be the ones that follow from what was sent, and the tracer must not give up
// on a connection.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr message_type_t kSides[] = {message_type_t::kRequest, message_type_t::kResponse};
constexpr endpoint_role_t kRoles[] = {kRoleClient, kRoleServer};
constexpr size_t kScenarios = 17;

void Append(std::vector<Record> more, std::vector<Record>* records) {
  std::move(more.begin(), more.end(), std::back_inserter(*records));
}

class TrackerOracleTest
    : public ::testing::TestWithParam<std::tuple<size_t, bool, endpoint_role_t>> {
 protected:
  TrackerOracleTest()
      : scenario_(Scenarios()[std::get<0>(GetParam())]), role_(std::get<2>(GetParam())) {}

  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = std::get<1>(GetParam());
    chunks_ = WithHandshake(scenario_.conn, WholeWrites(scenario_.writes));
    expected_ = FrameRecords(scenario_.messages, scenario_.conn, CurrentLimits());
  }

  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }

  // Whether the connection was followed from its first byte to its last one. The times of messages
  // are not compared if several writes were joined to one event, which has one time.
  ::testing::AssertionResult Followed(const TrackedConnection& connection,
                                      const std::vector<Record>& records,
                                      bool joined = false) const {
    return Followed(connection, records, expected_, joined);
  }

  static ::testing::AssertionResult Followed(const TrackedConnection& connection,
                                             const std::vector<Record>& records,
                                             const std::vector<Record>& expected, bool joined) {
    if (connection.http_records() != 1) {
      return ::testing::AssertionFailure() << connection.http_records() << " HTTP records";
    }
    if (!connection.upgraded() || connection.disabled()) {
      return ::testing::AssertionFailure()
             << (connection.disabled() ? "the tracer gave up on the connection"
                                       : "the upgrade was not seen");
    }
    if (connection.invalid_frames() != 0) {
      return ::testing::AssertionFailure()
             << connection.invalid_frames() << " times, bytes were not taken for a frame";
    }
    return joined ? SameRecordsBesideControlFrames(WithoutTimestamps(records),
                                                   WithoutTimestamps(expected))
                  : SameRecords(records, expected);
  }

  const Scenario& scenario_;
  const endpoint_role_t role_;
  std::vector<Chunk> chunks_;
  std::vector<Record> expected_;
};

TEST_P(TrackerOracleTest, InAnyNumberOfIterations) {
  Rng rng(1);
  for (const uint64_t times : {1, 2, 3, 10, 1000000}) {
    TrackedConnection connection(role_);
    const std::vector<Record> records = connection.Run(chunks_, times, &rng);
    ASSERT_TRUE(Followed(connection, records)) << "an iteration after one event in " << times;
  }
}

// The connection is closed before the tracer looked at it for the first time, or after it looked at
// the first events: at the request, at the response, and at some of the messages.
TEST_P(TrackerOracleTest, ClosedAfterAnyNumberOfIterations) {
  for (size_t seen = 0; seen <= std::min<size_t>(chunks_.size(), 10); ++seen) {
    TrackedConnection connection(role_);
    std::vector<Record> records;
    for (size_t i = 0; i < chunks_.size(); ++i) {
      connection.Add(chunks_[i]);
      if (i < seen) {
        Append(connection.Iterate(), &records);
      }
    }
    Append(connection.Close(), &records);
    ASSERT_TRUE(Followed(connection, records)) << "closed after " << seen << " iterations";
  }
}

// The probes send the events of the bytes and the one of the close through different buffers: the
// close can arrive first, and the last events in the same iteration or in the one after it.
TEST_P(TrackerOracleTest, LastEventsArriveBehindTheClose) {
  const uint64_t closed_at = chunks_.back().timestamp_ns + 1;
  std::vector<size_t> counts = {chunks_.size()};
  for (size_t count = 1; count <= std::min<size_t>(chunks_.size(), 8); ++count) {
    counts.push_back(count);
  }
  for (const size_t count : counts) {
    const auto first_late = chunks_.end() - count;
    for (const bool seen : {false, true}) {
      for (const bool one_iteration_later : {false, true}) {
        TrackedConnection connection(role_);
        std::vector<Record> records;
        for (auto iter = chunks_.begin(); iter != first_late; ++iter) {
          connection.Add(*iter);
          if (seen) {
            Append(connection.Iterate(), &records);
          }
        }
        connection.AddClose(closed_at);
        int64_t iterations_left = ConnTracker::kDeathCountdownIters;
        if (one_iteration_later) {
          Append(connection.Iterate(), &records);
          --iterations_left;
        }
        for (auto iter = first_late; iter != chunks_.end(); ++iter) {
          connection.Add(*iter);
        }
        for (; iterations_left > 0; --iterations_left) {
          Append(connection.Iterate(), &records);
        }
        ASSERT_TRUE(Followed(connection, records))
            << count << " events behind the close, " << (one_iteration_later ? "one" : "no")
            << " iteration later, the others " << (seen ? "" : "not ") << "seen before";
      }
    }
  }
}

// What one side sent is recorded also if the other side never sent anything, or only accepted the
// connection.
TEST_P(TrackerOracleTest, OnlyOneSideSends) {
  for (const message_type_t type : kSides) {
    const auto of_side = [&](std::vector<Sent> sent) {
      sent.erase(std::remove_if(sent.begin(), sent.end(),
                                [&](const Sent& message) { return message.type != type; }),
                 sent.end());
      return sent;
    };
    const std::vector<Chunk> chunks =
        WithHandshake(scenario_.conn, WholeWrites(of_side(scenario_.writes)));
    const std::vector<Record> expected =
        FrameRecords(of_side(scenario_.messages), scenario_.conn, CurrentLimits());
    for (const size_t max_size : {1, 30720}) {
      const std::vector<Chunk> events = Join(chunks, max_size);
      for (size_t seen = 0; seen <= std::min<size_t>(events.size(), 5); ++seen) {
        TrackedConnection connection(role_);
        std::vector<Record> records;
        for (size_t i = 0; i < events.size(); ++i) {
          connection.Add(events[i]);
          if (i < seen) {
            Append(connection.Iterate(), &records);
          }
        }
        Append(connection.Close(), &records);
        ASSERT_TRUE(Followed(connection, records, expected, /*joined=*/true))
            << magic_enum::enum_name(type) << " side, events of up to " << max_size
            << " bytes, closed after " << seen << " iterations";
      }
    }
  }
}

TEST_P(TrackerOracleTest, InEventsOfAnySize) {
  constexpr uint64_t kSeeds = 60;
  const size_t size = std::max(StreamSize(chunks_, kSides[0]), StreamSize(chunks_, kSides[1]));
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    // The response that accepts the connection and the first messages of the server can arrive in
    // one event.
    std::vector<Chunk> chunks = Join(chunks_, rng.Pick(std::vector<size_t>{1, 500, 30720}));
    chunks =
        CutAtRandom(chunks, size <= 20000 ? rng.Between(1, 400) : rng.Between(3000, 40000), &rng);
    TrackedConnection connection(role_);
    const std::vector<Record> records = connection.Run(chunks, rng.Between(1, 20), &rng);
    ASSERT_TRUE(Followed(connection, records, /*joined=*/true)) << "seed " << seed;
  }
}

TEST_P(TrackerOracleTest, WithTheHandshakeCutAnywhere) {
  for (const message_type_t type : kSides) {
    // As far as the first bytes after the handshake.
    constexpr size_t kBytesAfter = 20;
    const size_t handshake = type == message_type_t::kRequest
                                 ? UpgradeRequest(scenario_.conn).size()
                                 : UpgradeResponse(scenario_.conn).size();
    const size_t end = std::min(StreamSize(chunks_, type), handshake + kBytesAfter);
    const std::vector<Chunk> joined = Join(chunks_, 30720);
    for (size_t pos = 1; pos < end; ++pos) {
      for (const uint64_t times : {1, 1000000}) {
        Rng rng(pos);
        TrackedConnection connection(role_);
        const std::vector<Record> records = connection.Run(CutAt(joined, type, {pos}), times, &rng);
        ASSERT_TRUE(Followed(connection, records, /*joined=*/true))
            << magic_enum::enum_name(type) << " side cut at " << pos << ", handshake of "
            << handshake << " bytes, an iteration after one event in " << times;
      }
    }
  }
}

TEST_P(TrackerOracleTest, WithPausesOfAnyLengthBetweenTheWrites) {
  constexpr uint64_t kSeeds = 25;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    TrackedConnection connection(role_);
    std::vector<Record> records;
    for (size_t i = 0; i < chunks_.size(); ++i) {
      connection.Add(chunks_[i]);
      Append(connection.Iterate(), &records);
      // A connection that was not upgraded yet is an HTTP connection to the tracer, which forgets
      // about it after some minutes.
      constexpr size_t kHandshakeEvents = 2;
      const uint64_t longest_ms = i + 1 < kHandshakeEvents ? 60 * 1000 : 1000 * 1000;
      uint64_t pause_ms = rng.OneIn(2) ? rng.Below(longest_ms) : rng.Below(12 * 1000);
      // The tracer iterates while nothing arrives, often or not.
      while (pause_ms > 0) {
        const uint64_t step_ms = std::min(pause_ms, rng.Between(100, 40 * 1000));
        ASSERT_THAT(connection.Iterate(std::chrono::milliseconds(step_ms)), ::testing::IsEmpty())
            << "seed " << seed << ", after event " << i;
        pause_ms -= step_ms;
      }
    }
    Append(connection.Close(), &records);
    ASSERT_TRUE(Followed(connection, records)) << "seed " << seed;
  }
}

// The positions of a side in the middle of a header are the ones where a pause can cost a frame:
// the tracer drops bytes that it cannot make anything of for some time.
TEST_P(TrackerOracleTest, WithPausesOfAnyLengthInTheMiddleOfPayloads) {
  if (!HasPlacedFrames(scenario_)) {
    return;
  }
  constexpr uint64_t kSeeds = 25;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    std::vector<Chunk> chunks = chunks_;
    for (const message_type_t type : kSides) {
      const size_t handshake = type == message_type_t::kRequest
                                   ? UpgradeRequest(scenario_.conn).size()
                                   : UpgradeResponse(scenario_.conn).size();
      std::vector<size_t> positions;
      for (const PlacedFrame& frame : FramesOf(scenario_, type)) {
        if (rng.OneIn(2)) {
          positions.push_back(handshake + rng.Between(frame.payload, frame.end));
        }
      }
      std::sort(positions.begin(), positions.end());
      positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
      // The stream is not cut at its end.
      const size_t size = StreamSize(chunks_, type);
      if (!positions.empty() && positions.back() >= size) {
        positions.pop_back();
      }
      chunks = CutAt(chunks, type, positions);
    }

    TrackedConnection connection(role_);
    std::vector<Record> records;
    for (const Chunk& chunk : chunks) {
      connection.Add(chunk);
      Append(connection.Iterate(), &records);
      if (connection.upgraded() && rng.OneIn(3)) {
        Append(connection.Iterate(std::chrono::seconds(rng.Between(1, 700))), &records);
      }
    }
    Append(connection.Close(), &records);
    ASSERT_TRUE(Followed(connection, records)) << "seed " << seed;
  }
}

std::string CaseName(
    const ::testing::TestParamInfo<std::tuple<size_t, bool, endpoint_role_t>>& info) {
  return absl::StrCat(TestName(Scenarios()[std::get<0>(info.param)]),
                      std::get<1>(info.param) ? "_reconstructed" : "_as_frames",
                      std::get<2>(info.param) == kRoleClient ? "_client" : "_server");
}

INSTANTIATE_TEST_SUITE_P(Scenarios, TrackerOracleTest,
                         ::testing::Combine(::testing::Range<size_t>(0, kScenarios),
                                            ::testing::Bool(), ::testing::ValuesIn(kRoles)),
                         CaseName);

TEST(TrackerOracleScenariosTest, AllScenariosAreRun) { EXPECT_EQ(Scenarios().size(), kScenarios); }

class RandomConnectionTest
    : public ::testing::TestWithParam<std::tuple<int, bool, endpoint_role_t>> {
 protected:
  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = std::get<1>(GetParam());
    limits_ = CurrentLimits();
  }
  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }

  uint64_t Seed(uint64_t i, uint64_t count) const {
    return 100000 + std::get<0>(GetParam()) * count + i;
  }
  endpoint_role_t role() const { return std::get<2>(GetParam()); }

  Limits limits_;
};

TEST_P(RandomConnectionTest, IsFollowedInAnyDelivery) {
  constexpr uint64_t kSessions = 200;
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i, kSessions);
    Rng rng(seed);
    const Scenario scenario = RandomScenario(seed);
    std::vector<Chunk> chunks = WithHandshake(scenario.conn, WholeWrites(scenario.writes));
    chunks = Join(chunks, rng.Pick(std::vector<size_t>{1, 500, 30720}));
    chunks = CutAtRandom(chunks, rng.Between(1, 3000), &rng);

    TrackedConnection connection(role());
    const std::vector<Record> records = connection.Run(chunks, rng.Between(1, 8), &rng);
    ASSERT_EQ(connection.http_records(), 1U) << "seed " << seed;
    ASSERT_FALSE(connection.disabled()) << "seed " << seed;
    ASSERT_EQ(connection.invalid_frames(), 0) << "seed " << seed;
    ASSERT_TRUE(
        SameRecords(WithoutTimestamps(records),
                    WithoutTimestamps(FrameRecords(scenario.messages, scenario.conn, limits_))))
        << "seed " << seed;
  }
}

// The events of requests and their responses that have nothing to do with WebSocket messages: for
// pages, with and without bodies, and for upgrades that the server refuses.
std::vector<Chunk> RandomHTTPExchanges(size_t count, Rng* rng) {
  std::vector<Chunk> chunks;
  const auto add = [&](message_type_t type, std::string bytes) {
    Chunk chunk;
    chunk.type = type;
    chunk.timestamp_ns = chunks.size() + 1;
    chunk.pos = StreamSize(chunks, type);
    chunk.bytes = std::move(bytes);
    chunks.push_back(std::move(chunk));
  };
  for (size_t i = 0; i < count; ++i) {
    // A body can hold what looks like frames, or like another request.
    std::string body(rng->Below(3), '\x81');
    if (rng->OneIn(2)) {
      body += "GET /in/a/body HTTP/1.1\r\n\r\n";
    }
    body.append(rng->Below(2000), 'b');
    const std::string with_body = absl::StrCat("Content-Length: ", body.size(), "\r\n\r\n", body);
    const std::string page = absl::StrCat("/page/", i, " HTTP/1.1\r\nHost: example.com\r\n");
    switch (rng->Below(5)) {
      case 0:
        add(message_type_t::kRequest, absl::StrCat("GET ", page, "\r\n"));
        add(message_type_t::kResponse, absl::StrCat("HTTP/1.1 200 OK\r\n", with_body));
        break;
      case 1:
        add(message_type_t::kRequest, absl::StrCat("POST ", page, with_body));
        add(message_type_t::kResponse, "HTTP/1.1 204 No Content\r\n\r\n");
        break;
      case 2:
        add(message_type_t::kRequest, absl::StrCat("PUT ", page, with_body));
        add(message_type_t::kResponse,
            "HTTP/1.1 201 Created\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nyes\r\n0\r\n\r\n");
        break;
      default: {
        // With a path and a subprotocol that are not the ones of the connection.
        Connection refused;
        refused.path = absl::StrCat("/refused/", i);
        refused.subprotocol = "v5.channel.k8s.io";
        refused.extensions = "permessage-deflate";
        add(message_type_t::kRequest, UpgradeRequest(refused));
        const std::string_view status = rng->Pick(std::vector<std::string_view>{
            "400 Bad Request", "401 Unauthorized", "426 Upgrade Required", "200 OK"});
        add(message_type_t::kResponse,
            absl::StrCat("HTTP/1.1 ", status,
                         "\r\nUpgrade: websocket\r\nSec-WebSocket-Protocol: chat\r\n", with_body));
        break;
      }
    }
  }
  return chunks;
}

// The events of a connection that go on where the first ones stop.
std::vector<Chunk> After(std::vector<Chunk> first, const std::vector<Chunk>& more) {
  const size_t events = first.size();
  const size_t request_size = StreamSize(first, message_type_t::kRequest);
  const size_t response_size = StreamSize(first, message_type_t::kResponse);
  for (Chunk chunk : more) {
    chunk.pos += chunk.type == message_type_t::kRequest ? request_size : response_size;
    chunk.timestamp_ns += events;
    first.push_back(std::move(chunk));
  }
  return first;
}

TEST_P(RandomConnectionTest, IsFollowedWhateverItWasUsedForBefore) {
  constexpr uint64_t kSessions = 300;
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i, kSessions);
    Rng rng(seed);
    const Scenario scenario = RandomScenario(seed);
    const size_t exchanges = rng.Between(1, 6);
    std::vector<Chunk> chunks = After(RandomHTTPExchanges(exchanges, &rng),
                                      WithHandshake(scenario.conn, WholeWrites(scenario.writes)));
    if (rng.OneIn(2)) {
      chunks = CutAtRandom(chunks, rng.Between(1, 3000), &rng);
    }

    TrackedConnection connection(role());
    const std::vector<Record> records = connection.Run(chunks, rng.Between(1, 8), &rng);
    ASSERT_EQ(connection.http_records(), exchanges + 1) << "seed " << seed;
    ASSERT_TRUE(connection.upgraded()) << "seed " << seed;
    ASSERT_FALSE(connection.disabled()) << "seed " << seed;
    ASSERT_EQ(connection.invalid_frames(), 0) << "seed " << seed;
    ASSERT_TRUE(
        SameRecords(WithoutTimestamps(records),
                    WithoutTimestamps(FrameRecords(scenario.messages, scenario.conn, limits_))))
        << "seed " << seed;
  }
}

// Whatever was lost while the connection was used for something else, nothing is lost of what comes
// after the upgrade. The exchange before the upgrade arrives whole: the end of a body can be among
// the lost bytes, and is then looked for in the next response.
TEST_P(RandomConnectionTest, IsFollowedWhateverWasLostBeforeTheUpgrade) {
  constexpr uint64_t kSessions = 600;
  uint64_t given_up = 0;
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i, kSessions);
    Rng rng(seed);
    const Scenario scenario = RandomScenario(seed);
    const std::vector<Chunk> before = RandomHTTPExchanges(rng.Between(1, 6), &rng);
    const std::vector<Chunk> whole = RandomHTTPExchanges(1, &rng);
    const message_type_t type = rng.OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
    const Loss loss = rng.OneIn(2) ? Loss::kNotCaptured : Loss::kMissing;
    const size_t size = StreamSize(before, type);
    const size_t begin = rng.Below(size);
    const size_t end = std::min(size, begin + rng.Between(1, 2000));
    std::vector<Chunk> chunks =
        After(After(before, whole), WithHandshake(scenario.conn, WholeWrites(scenario.writes)));
    chunks = Lose(chunks, loss, type, begin, end);
    if (rng.OneIn(2)) {
      chunks = CutAtRandom(chunks, rng.Between(100, 3000), &rng);
    }

    TrackedConnection connection(role());
    const std::vector<Record> records = connection.Run(chunks, /*times=*/1, &rng);
    const std::string what = absl::StrCat("seed ", seed, ": ", magic_enum::enum_name(type),
                                          " side, bytes ", begin, " to ", end, " of ", size,
                                          loss == Loss::kMissing ? " missing" : " not captured");
    // The tracer gives up on an HTTP connection if too little of it can be parsed. It does not do
    // so later, for what could not be parsed before the upgrade.
    if (connection.disabled() && !connection.upgraded()) {
      ++given_up;
      continue;
    }
    ASSERT_TRUE(connection.upgraded()) << what;
    ASSERT_FALSE(connection.disabled()) << what;
    ASSERT_GE(connection.http_records(), 1U) << what;
    ASSERT_TRUE(
        SameRecords(WithoutTimestamps(records),
                    WithoutTimestamps(FrameRecords(scenario.messages, scenario.conn, limits_))))
        << what;
  }
  EXPECT_LT(given_up, kSessions / 4);
}

TEST_P(RandomConnectionTest, StaysAnHTTPConnectionIfEveryUpgradeIsRefused) {
  constexpr uint64_t kSessions = 300;
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i, kSessions);
    Rng rng(seed);
    const size_t exchanges = rng.Between(1, 12);
    std::vector<Chunk> chunks = RandomHTTPExchanges(exchanges, &rng);
    if (rng.OneIn(2)) {
      chunks = CutAtRandom(chunks, rng.Between(1, 3000), &rng);
    }

    TrackedConnection connection(role());
    ASSERT_THAT(connection.Run(chunks, rng.Between(1, 8), &rng), ::testing::IsEmpty())
        << "seed " << seed;
    ASSERT_EQ(connection.http_records(), exchanges) << "seed " << seed;
    ASSERT_FALSE(connection.upgraded()) << "seed " << seed;
    ASSERT_FALSE(connection.disabled()) << "seed " << seed;
    ASSERT_EQ(connection.invalid_frames(), 0) << "seed " << seed;
  }
}

TEST_P(RandomConnectionTest, OutlivesTheLossOfBytes) {
  constexpr uint64_t kSessions = 400;
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i, kSessions);
    Rng rng(seed);
    const Scenario before = RandomScenario(seed);
    const Scenario scenario = WithMessagesAfter(before);
    const message_type_t type = rng.OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
    const size_t size = StreamSize(WholeWrites(before.writes), type);
    if (size == 0) {
      continue;
    }
    const Loss loss = rng.OneIn(2) ? Loss::kNotCaptured : Loss::kMissing;
    const size_t begin = rng.Below(size);
    const size_t end = std::min(size, begin + rng.Between(1, 1000));
    std::vector<Chunk> chunks = Lose(WholeWrites(scenario.writes), loss, type, begin, end);
    if (rng.OneIn(2)) {
      chunks = CutAtRandom(chunks, 1500, &rng);
    }
    const Doubt doubt = DoubtAfterLoss(scenario, type, chunks, end);

    TrackedConnection connection(role());
    const std::vector<Record> records =
        connection.Run(WithHandshake(scenario.conn, chunks), rng.Between(1, 8), &rng);
    const std::string what = absl::StrCat("seed ", seed, ": ", magic_enum::enum_name(type),
                                          " side, bytes ", begin, " to ", end);
    ASSERT_FALSE(connection.disabled()) << what;
    const message_type_t other =
        type == message_type_t::kRequest ? message_type_t::kResponse : message_type_t::kRequest;
    ASSERT_EQ(DescribeSide(records, other),
              DescribeSide(FrameRecords(scenario.messages, scenario.conn, limits_), other))
        << what;
    ASSERT_TRUE(RecordsAfterLoss(records, scenario, limits_, loss, type, begin, end, doubt))
        << what;
  }
}

TEST_P(RandomConnectionTest, OutlivesManyLosses) {
  constexpr uint64_t kSessions = 100;
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i, kSessions);
    Rng rng(seed);
    const Scenario before = RandomScenario(seed);
    const Scenario scenario = WithMessagesAfter(before);
    // Some of the writes never reach the tracer, up to most of them.
    const uint64_t times = rng.Between(2, 10);
    std::vector<Chunk> chunks;
    const std::vector<Chunk> whole = WholeWrites(scenario.writes);
    for (size_t j = 0; j < whole.size(); ++j) {
      if (j >= before.writes.size() || !rng.OneIn(times)) {
        chunks.push_back(whole[j]);
      }
    }

    // What is lost here are whole writes, so that each event starts with a frame, and each
    // message that arrives is shown.
    std::vector<Sent> arrived;
    for (const Chunk& chunk : chunks) {
      const auto sent = std::find_if(
          scenario.messages.begin(), scenario.messages.end(),
          [&](const Sent& message) { return message.timestamp_ns == chunk.timestamp_ns; });
      ASSERT_NE(sent, scenario.messages.end());
      arrived.push_back(*sent);
    }
    TrackedConnection connection(role());
    const std::vector<Record> records =
        connection.Run(WithHandshake(scenario.conn, chunks), rng.Between(1, 8), &rng);
    ASSERT_FALSE(connection.disabled()) << "seed " << seed;

    // Compressed messages after a loss cannot be inflated, unless each stands for itself: only
    // the others are compared.
    std::vector<Sent> plain;
    std::copy_if(arrived.begin(), arrived.end(), std::back_inserter(plain),
                 [](const Sent& message) { return !message.compressed; });
    std::vector<Record> plain_records;
    std::copy_if(records.begin(), records.end(), std::back_inserter(plain_records),
                 [](const Record& record) { return !record.msg.compressed; });
    ASSERT_EQ(records.size(), arrived.size()) << "seed " << seed;
    ASSERT_TRUE(SameRecords(plain_records, FrameRecords(plain, scenario.conn, limits_)))
        << "seed " << seed;
  }
}

TEST_P(RandomConnectionTest, MessagesAfterAPauseAreShownWhateverWasLostBeforeIt) {
  constexpr uint64_t kSessions = 300;
  int in_doubt = 0;
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i, kSessions);
    Rng rng(seed);
    const Scenario before = RandomScenario(seed);
    const Scenario scenario = WithMessagesAfter(before);
    const message_type_t type = rng.OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
    const size_t size = StreamSize(WholeWrites(before.writes), type);
    if (size == 0) {
      continue;
    }
    const size_t begin = rng.Below(size);
    const size_t end = std::min(size, begin + rng.Between(1, 300));
    const std::vector<Chunk> chunks =
        Lose(WholeWrites(scenario.writes), Loss::kMissing, type, begin, end);
    if (DoubtAfterLoss(scenario, type, chunks, end) == Doubt::kFramesAreMadeUp) {
      ++in_doubt;
      continue;
    }

    // The messages after the loss arrive one by one, with pauses in between that are longer than
    // the tracer keeps bytes that it cannot make anything of.
    const uint64_t last_before_ns = before.writes.back().timestamp_ns;
    TrackedConnection connection(role());
    std::vector<Record> records;
    bool paused = false;
    for (const Chunk& chunk : WithHandshake(scenario.conn, chunks)) {
      if (!paused && chunk.timestamp_ns > last_before_ns) {
        paused = true;
        for (int j = 0; j < 4; ++j) {
          connection.Iterate(std::chrono::seconds(6));
        }
        records.clear();
      }
      connection.Add(chunk);
      Append(connection.Iterate(), &records);
      if (paused) {
        Append(connection.Iterate(std::chrono::seconds(rng.Between(1, 400))), &records);
      }
    }
    Append(connection.Close(), &records);

    std::vector<Sent> after;
    std::copy_if(scenario.messages.begin(), scenario.messages.end(), std::back_inserter(after),
                 [&](const Sent& message) { return message.timestamp_ns > last_before_ns; });
    // A message that lost its end before the pause is only given up for lost after it.
    records.erase(std::remove_if(records.begin(), records.end(),
                                 [&](const Record& record) {
                                   return record.msg.timestamp_ns <= last_before_ns &&
                                          record.msg.payload == kRemovedIncomplete;
                                 }),
                  records.end());
    ASSERT_FALSE(connection.disabled()) << "seed " << seed;
    ASSERT_TRUE(SameRecords(records, FrameRecords(after, scenario.conn, limits_)))
        << "seed " << seed << ": " << magic_enum::enum_name(type) << " side, bytes " << begin
        << " to " << end;
  }
  EXPECT_LE(in_doubt * 20, static_cast<int>(kSessions));
}

INSTANTIATE_TEST_SUITE_P(Seeds, RandomConnectionTest,
                         ::testing::Combine(::testing::Range(0, 4), ::testing::Bool(),
                                            ::testing::ValuesIn(kRoles)));

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
