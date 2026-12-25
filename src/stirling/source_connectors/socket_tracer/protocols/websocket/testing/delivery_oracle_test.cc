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
#include <cctype>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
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

// A stream up to this size is cut at every position, and a longer one at some.
constexpr size_t kMaxSizeForEveryCut = 3000;
// A stream up to this size is cut at every pair of positions.
constexpr size_t kMaxSizeForEveryPair = 150;

struct Scenario {
  std::string name;
  Connection conn;
  // What the two sides wrote: one write for each entry.
  std::vector<Sent> writes;
  // The messages that the writes hold, in the order in which the records of a side are expected.
  std::vector<Sent> messages;
};

Scenario FromSession(std::string name, const Session& session) {
  Scenario scenario;
  scenario.name = std::move(name);
  scenario.conn = session.conn();
  scenario.writes = session.sent();
  scenario.messages = session.sent();
  return scenario;
}

Connection Deflate(std::string_view params = "") {
  Connection conn;
  conn.path = "/socket";
  conn.extensions = absl::Substitute("permessage-deflate$0", params);
  return conn;
}

Scenario Greetings() {
  Session session{Connection()};
  session.Request(kOpText, "Hello");
  session.Response(kOpText, "hi");
  session.Request(kOpBinary, std::string("\x00\x01\x02\xff", 4));
  session.Response(kOpBinary, std::string("\xfe\x00", 2));
  return FromSession("greetings", session);
}

Scenario EmptyMessages() {
  Session session{Connection()};
  session.Request(kOpText, "");
  session.Response(kOpBinary, "");
  session.Request(kOpPing, "");
  session.Response(kOpPong, "");
  session.Request(kOpText, "", Shape{false, {0, 0}});
  session.Response(kOpClose, "");
  session.Request(kOpClose, "");
  return FromSession("empty messages", session);
}

Scenario Fragments() {
  Session session{Connection()};
  session.Request(kOpText, "a message in several frames", Shape{false, {1, 2, 3, 4}});
  session.Response(kOpBinary, "frames without payload in between", Shape{false, {0, 5, 0, 0, 7}});
  session.Request(kOpBinary, "x", Shape{false, {1}});
  session.Response(kOpText, "the last frame is empty", Shape{false, {23}});
  return FromSession("fragments", session);
}

Scenario ControlFrames() {
  Session session{Connection()};
  session.Request(kOpPing, "are you there");
  session.Response(kOpPong, "are you there");
  session.Response(kOpPing, std::string(125, 'p'));
  session.Request(kOpPong, std::string(125, 'p'));
  session.Request(kOpClose, std::string("\x03\xe8", 2) + "done");
  session.Response(kOpClose, std::string("\x03\xe8", 2));
  return FromSession("control frames", session);
}

// A ping of the client between the frames of a message of the client, in one write. The ping
// is shown before the message, which ends after it.
Scenario ControlFrameInsideAMessage() {
  const std::string key("\x11\x22\x33\x44", 4);
  WireFrame first;
  first.fin = false;
  first.opcode = kOpText;
  first.masking_key = key;
  first.payload = "Hel";
  WireFrame ping;
  ping.opcode = kOpPing;
  ping.masking_key = key;
  ping.payload = "p";
  WireFrame last;
  last.opcode = kOpContinuation;
  last.masking_key = key;
  last.payload = "lo";

  Sent write;
  write.type = message_type_t::kRequest;
  write.wire = Encode(first) + Encode(ping) + Encode(last);
  write.timestamp_ns = 1000;

  Sent ping_message;
  ping_message.type = message_type_t::kRequest;
  ping_message.opcode = kOpPing;
  ping_message.payload = "p";
  ping_message.frames = 1;
  ping_message.timestamp_ns = 1000;
  Sent text_message;
  text_message.type = message_type_t::kRequest;
  text_message.opcode = kOpText;
  text_message.payload = "Hello";
  text_message.frames = 2;
  text_message.wire_payload_size = 5;
  text_message.timestamp_ns = 1000;

  Scenario scenario;
  scenario.name = "control frame inside a message";
  scenario.writes = {write};
  scenario.messages = {ping_message, text_message};
  return scenario;
}

Scenario LengthsOfEveryForm() {
  Session session{Connection()};
  Rng rng(7);
  for (const size_t size : {124, 125, 126, 127, 128, 255, 256}) {
    session.Request(kOpBinary, rng.Bytes(size));
    session.Response(kOpText, rng.Text(size));
  }
  return FromSession("lengths of every form", session);
}

// Lengths that are written in more bytes than they take, which RFC 6455 does not allow, and
// which a peer can send all the same.
Scenario LengthsInMoreBytesThanTheyTake() {
  Scenario scenario;
  scenario.name = "lengths in more bytes than they take";
  uint64_t timestamp_ns = 0;
  for (const WireFrame::Length length : {WireFrame::Length::k16Bits, WireFrame::Length::k64Bits}) {
    for (const message_type_t type : kSides) {
      WireFrame frame;
      frame.opcode = kOpBinary;
      frame.length = length;
      frame.payload = "short";
      if (type == message_type_t::kRequest) {
        frame.masking_key = std::string("\xa1\xb2\xc3\xd4", 4);
      }
      Sent sent;
      sent.type = type;
      sent.opcode = kOpBinary;
      sent.payload = frame.payload;
      sent.wire = Encode(frame);
      sent.frames = 1;
      sent.wire_payload_size = frame.payload.size();
      sent.timestamp_ns = timestamp_ns += 1000;
      scenario.writes.push_back(sent);
    }
  }
  scenario.messages = scenario.writes;
  return scenario;
}

Scenario ManySmallMessages() {
  Session session{Connection()};
  Rng rng(11);
  for (int i = 0; i < 40; ++i) {
    const message_type_t type = rng.OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
    const uint8_t opcode = rng.OneIn(2) ? kOpText : kOpBinary;
    session.Send(type, opcode, rng.Text(rng.Below(4)));
  }
  return FromSession("many small messages", session);
}

// Payloads of zeros, and frames whose bytes are all zeros: bytes that were captured, however
// much they look like bytes that were not.
Scenario Zeros() {
  Session session{Connection()};
  session.Response(kOpBinary, std::string(40, '\0'));
  session.Response(kOpBinary, std::string(9, '\0'), Shape{false, {0, 0, 3, 0}});
  session.Request(kOpBinary, std::string(40, '\0'));
  session.Response(kOpBinary, "", Shape{false, {0, 0, 0}});
  session.Response(kOpText, "after the zeros");
  return FromSession("zeros", session);
}

// Payloads that are the bytes of frames.
Scenario FramesInPayloads() {
  Session inner{Connection()};
  inner.Request(kOpText, "inner request");
  inner.Response(kOpText, "inner response");
  inner.Response(kOpPing, "inner ping");

  Session session{Connection()};
  for (const Sent& sent : inner.sent()) {
    session.Request(kOpBinary, sent.wire);
    session.Response(kOpBinary, sent.wire, Shape{false, {1, 1}});
  }
  return FromSession("frames in payloads", session);
}

Scenario AroundThePayloadLimit() {
  Session session{Connection()};
  Rng rng(13);
  for (const size_t size : {1023, 1024, 1025, 2000}) {
    session.Request(kOpBinary, rng.Bytes(size));
    session.Response(kOpText, rng.Text(size), Shape{false, {500, 500}});
  }
  session.Request(kOpText, "after the long ones");
  return FromSession("around the payload limit", session);
}

// Frames that are longer than what the parser takes as a whole.
Scenario LongFrames() {
  Session session{Connection()};
  Rng rng(17);
  session.Request(kOpBinary, rng.Bytes(70000));
  session.Response(kOpBinary, rng.Bytes(100000), Shape{false, {66000, 10}});
  session.Request(kOpText, "after the long frames");
  session.Response(kOpText, "and on the other side");
  return FromSession("long frames", session);
}

Scenario Compressed(std::string name, std::string_view params) {
  Session session{Deflate(params)};
  Rng rng(19);
  const std::string text = rng.Text(300);
  session.Request(kOpText, text, Shape{true, {}});
  session.Response(kOpText, text, Shape{true, {}});
  // The same text again: with a window that is kept, it is sent as a reference to the first one.
  session.Request(kOpText, text, Shape{true, {5, 1}});
  session.Response(kOpText, text, Shape{true, {1}});
  session.Request(kOpText, "not compressed in between");
  session.Response(kOpBinary, "", Shape{true, {}});
  session.Request(kOpBinary, rng.Bytes(64), Shape{true, {10, 10}});
  session.Response(kOpText, text + text, Shape{true, {3, 3, 3}});
  session.Request(kOpPing, "ping");
  session.Request(kOpText, text.substr(100), Shape{true, {}});
  return FromSession(std::move(name), session);
}

Scenario CompressedLong() {
  Session session{Deflate()};
  Rng rng(23);
  session.Request(kOpText, rng.Text(200000), Shape{true, {}});
  session.Response(kOpBinary, rng.Bytes(70000), Shape{true, {66000}});
  session.Request(kOpText, rng.Text(5000), Shape{true, {100}});
  session.Response(kOpText, "the end", Shape{true, {}});
  return FromSession("compressed and long", session);
}

const std::vector<Scenario>& Scenarios() {
  static const std::vector<Scenario>* scenarios = new std::vector<Scenario>{
      Greetings(),
      EmptyMessages(),
      Fragments(),
      ControlFrames(),
      ControlFrameInsideAMessage(),
      LengthsOfEveryForm(),
      LengthsInMoreBytesThanTheyTake(),
      ManySmallMessages(),
      Zeros(),
      FramesInPayloads(),
      AroundThePayloadLimit(),
      LongFrames(),
      Compressed("compressed", ""),
      Compressed("compressed, client without takeover", "; client_no_context_takeover"),
      Compressed("compressed, server without takeover", "; server_no_context_takeover"),
      Compressed("compressed, neither with takeover",
                 "; client_no_context_takeover; server_no_context_takeover"),
      CompressedLong(),
  };
  return *scenarios;
}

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
  std::string name = Scenarios()[std::get<0>(info.param)].name;
  for (char& c : name) {
    if (!std::isalnum(static_cast<unsigned char>(c))) {
      c = '_';
    }
  }
  return name + (std::get<1>(info.param) ? "_reconstructed" : "_as_frames");
}

INSTANTIATE_TEST_SUITE_P(Scenarios, DeliveryOracleTest,
                         ::testing::Combine(::testing::Range<size_t>(0, 17), ::testing::Bool()),
                         CaseName);

TEST(DeliveryOracleScenariosTest, AllScenariosAreRun) { EXPECT_EQ(Scenarios().size(), 17U); }

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
