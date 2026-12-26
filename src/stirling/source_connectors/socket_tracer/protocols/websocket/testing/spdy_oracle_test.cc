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
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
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
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/spdy_model.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/spdy_writer.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Gives the tracer connections that carry a SPDY/3.1 connection in their binary messages, as
// Kubernetes sends the streams of a port forward, and compares its records to the ones that
// follow from what the two sides sent. The frames of SPDY are put into messages, the messages
// into frames, and the frames into events in many ways, none of which may change the records.
// Where bytes are lost, no record may show what was not sent, and the records are exact again
// once the tracer has found a frame to go on with.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

using spdy::Packing;
using spdy::PortForwardHeaders;
using spdy::Tunnel;
using spdy::TunnelFrame;

constexpr message_type_t kClient = message_type_t::kRequest;
constexpr message_type_t kServer = message_type_t::kResponse;
constexpr message_type_t kSides[] = {kClient, kServer};
constexpr Pipeline::Processing kProcessings[] = {Pipeline::Processing::kAtTheEnd,
                                                 Pipeline::Processing::kAfterEachEvent};
constexpr uint8_t kFin = spdy::kFlagFin;
constexpr uint8_t kUnidirectional = spdy::kFlagUnidirectional;

std::string_view Name(message_type_t side) { return side == kClient ? "client" : "server"; }

std::string_view Name(Pipeline::Processing processing) {
  return processing == Pipeline::Processing::kAtTheEnd ? "at the end" : "after each event";
}

// Whether the tracer makes the given records of the events, whenever it makes its records.
::testing::AssertionResult Delivers(const Tunnel& tunnel, const std::vector<Chunk>& chunks,
                                    const std::vector<Record>& expected) {
  for (const Pipeline::Processing processing : kProcessings) {
    Pipeline pipeline(tunnel.conn());
    const std::vector<Record> records = pipeline.Run(chunks, processing);
    ::testing::AssertionResult same = SameRecords(records, expected);
    if (!same) {
      return same << "\n  with the records made " << Name(processing);
    }
    if (pipeline.error_count() != 0 || pipeline.invalid_frames() != 0) {
      return ::testing::AssertionFailure()
             << pipeline.error_count() << " errors and " << pipeline.invalid_frames()
             << " invalid frames, with the records made " << Name(processing);
    }
  }
  return ::testing::AssertionSuccess();
}

// Whether the tracer makes of the writes of a tunnel the records that the model gives.
::testing::AssertionResult Delivers(const Tunnel& tunnel) {
  return Delivers(tunnel, WholeWrites(tunnel.sent()),
                  spdy::ExpectedRecords(tunnel, CurrentLimits()));
}

// How many bytes of its SPDY connection a side wrote.
size_t SpdySize(const Tunnel& tunnel, message_type_t side) {
  size_t size = 0;
  for (const TunnelFrame& frame : tunnel.frames()) {
    if (frame.side == side) {
      size += frame.bytes.size();
    }
  }
  return size;
}

size_t Count(const std::vector<Record>& records, RecordKind kind) {
  return std::count_if(records.begin(), records.end(),
                       [kind](const Record& record) { return record.kind == kind; });
}

std::vector<Record> OfKind(const std::vector<Record>& records, RecordKind kind) {
  std::vector<Record> out;
  for (const Record& record : records) {
    if (record.kind == kind) {
      out.push_back(record);
    }
  }
  return out;
}

void Shuffle(std::vector<Chunk>* chunks, Rng* rng) {
  for (size_t i = chunks->size(); i > 1; --i) {
    std::swap((*chunks)[i - 1], (*chunks)[rng->Below(i)]);
  }
}

// A frame that a test puts together itself.
TunnelFrame FrameOfKind(message_type_t side, TunnelFrame::Kind kind, uint32_t id,
                        std::string bytes) {
  TunnelFrame frame;
  frame.side = side;
  frame.kind = kind;
  frame.stream_id = id;
  frame.bytes = std::move(bytes);
  return frame;
}

// Turns reconstruction on, and puts the flags back that a test changes.
class SpdyOracleTest : public ::testing::Test {
 protected:
  void SetUp() override {
    reconstruct_ = FLAGS_stirling_websocket_reconstruct_messages;
    payload_limit_ = FLAGS_websocket_payload_limit_bytes;
    reconstruction_limit_ = FLAGS_websocket_reconstruction_limit_bytes;
    FLAGS_stirling_websocket_reconstruct_messages = true;
  }

  void TearDown() override {
    FLAGS_stirling_websocket_reconstruct_messages = reconstruct_;
    FLAGS_websocket_payload_limit_bytes = payload_limit_;
    FLAGS_websocket_reconstruction_limit_bytes = reconstruction_limit_;
  }

  void SetLimits(uint32_t payload_limit, uint32_t reconstruction_limit) {
    FLAGS_websocket_payload_limit_bytes = payload_limit;
    FLAGS_websocket_reconstruction_limit_bytes = reconstruction_limit;
  }

 private:
  bool reconstruct_ = false;
  uint32_t payload_limit_ = 0;
  uint32_t reconstruction_limit_ = 0;
};

//-----------------------------------------------------------------------------
// The scenarios
//-----------------------------------------------------------------------------

// Two connections that are forwarded to a port of a pod. Each has a stream for the errors of the
// server and a stream for its data, with the number of its request in the headers of both.
void PortForward(Tunnel* t) {
  constexpr int kPort = 8080;
  constexpr int kRequests = 2;
  for (int request = 0; request < kRequests; ++request) {
    const uint32_t error = 4 * request + 1;
    const uint32_t data = 4 * request + 3;
    t->Open(kClient, error, PortForwardHeaders("error", kPort, request));
    t->Reply(kServer, error, {});
    // The client sends nothing on the stream of the errors, and says so at once.
    t->Data(kClient, error, "", true);
    t->Open(kClient, data, PortForwardHeaders("data", kPort, request));
    t->Reply(kServer, data, {});
    t->DataOfSize(kClient, data, 78);
    t->DataOfSize(kServer, data, 512);
    t->DataOfSize(kServer, data, 333);
    t->DataOfSize(kClient, data, 120);
    t->DataOfSize(kServer, data, 45);
  }
  for (int request = 0; request < kRequests; ++request) {
    const uint32_t error = 4 * request + 1;
    const uint32_t data = 4 * request + 3;
    t->Data(kClient, data, "", true);
    t->Data(kServer, data, "", true);
    t->Data(kServer, error, "", true);
  }
}

void ManyStreams(Tunnel* t) {
  constexpr uint32_t kStreams = 12;
  constexpr uint32_t kRounds = 4;
  for (uint32_t i = 0; i < kStreams; ++i) {
    t->Open(kClient, 2 * i + 1, PortForwardHeaders(i % 2 == 0 ? "error" : "data", 9000, i / 2));
  }
  for (uint32_t round = 0; round < kRounds; ++round) {
    for (uint32_t i = 0; i < kStreams; ++i) {
      t->DataOfSize(kClient, 2 * i + 1, 10 + i + round);
      if ((i + round) % 3 != 0) {
        t->DataOfSize(kServer, 2 * i + 1, 20 + 3 * i);
      }
    }
    // The server sends on the streams in the other order.
    for (uint32_t i = kStreams; i > 0; --i) {
      if ((i + round) % 4 == 0) {
        t->DataOfSize(kServer, 2 * i - 1, 5);
      }
    }
  }
  for (uint32_t i = 0; i < kStreams; i += 2) {
    t->Data(kClient, 2 * i + 1, "", true);
    t->Data(kServer, 2 * i + 1, "", true);
  }
}

void PingPong(Tunnel* t) {
  constexpr size_t kRounds = 15;
  t->Open(kClient, 1, PortForwardHeaders("data", 5432, 0));
  t->Reply(kServer, 1, {});
  for (size_t round = 0; round < kRounds; ++round) {
    t->DataOfSize(kClient, 1, 1 + 7 * round);
    if (round % 4 == 1) {
      t->DataOfSize(kClient, 1, 3);
    }
    t->DataOfSize(kServer, 1, 200 - 13 * round);
    if (round % 3 == 2) {
      t->DataOfSize(kServer, 1, 1);
      t->DataOfSize(kServer, 1, 64);
    }
  }
  t->Data(kServer, 1, "", true);
  t->Data(kClient, 1, "", true);
}

// A server that speaks first, as the server of a database does, and a stream that the server
// opens.
void ServerFirst(Tunnel* t) {
  t->Open(kClient, 1, PortForwardHeaders("data", 3306, 0));
  t->Reply(kServer, 1, {});
  t->DataOfSize(kServer, 1, 95);
  t->DataOfSize(kServer, 1, 5);
  t->DataOfSize(kClient, 1, 60);
  t->DataOfSize(kServer, 1, 11);
  t->DataOfSize(kClient, 1, 30);
  t->DataOfSize(kClient, 1, 30);

  t->Open(kServer, 2, {{"streamtype", "data"}});
  t->DataOfSize(kServer, 2, 40);
  t->Reply(kClient, 2, {});
  t->DataOfSize(kClient, 2, 40);
  t->DataOfSize(kServer, 2, 40);
  t->Data(kServer, 2, "", true);
  t->Data(kClient, 2, "", true);
  t->DataOfSize(kServer, 1, 7);
}

// A side says in many ways that it sends no more on a stream, and either side says it first.
void HalfCloses(Tunnel* t) {
  const spdy::HeaderList headers = PortForwardHeaders("data", 80, 0);
  // The client first, with a frame without data. The server sends on.
  t->Open(kClient, 1, headers);
  t->DataOfSize(kClient, 1, 20);
  t->Data(kClient, 1, "", true);
  t->DataOfSize(kServer, 1, 20);
  t->DataOfSize(kServer, 1, 20, true);
  // The server first, with its last data. The client sends on.
  t->Open(kClient, 3, headers);
  t->DataOfSize(kClient, 3, 20);
  t->DataOfSize(kServer, 3, 20, true);
  t->DataOfSize(kClient, 3, 20);
  t->DataOfSize(kClient, 3, 20, true);
  // The client with the frame that opens the stream.
  t->Open(kClient, 5, headers, kFin);
  t->DataOfSize(kServer, 5, 20);
  t->Data(kServer, 5, "", true);
  // A stream on which the server sends nothing.
  t->Open(kClient, 7, headers, kUnidirectional);
  t->DataOfSize(kClient, 7, 20);
  t->DataOfSize(kClient, 7, 20, true);
  // The server with its reply, and the client with a frame of headers.
  t->Open(kClient, 9, headers);
  t->Reply(kServer, 9, {}, kFin);
  t->DataOfSize(kClient, 9, 20);
  t->Headers(kClient, 9, {{"trailer", "1"}}, kFin);
  // A stream on which nobody sends anything.
  t->Open(kClient, 11, headers, kFin | kUnidirectional);
  // Both sides without any data.
  t->Open(kClient, 13, headers);
  t->Data(kServer, 13, "", true);
  t->Data(kClient, 13, "", true);
  // The server with a frame of headers, before the client sent anything.
  t->Open(kClient, 15, headers);
  t->Headers(kServer, 15, {{"trailer", "1"}}, kFin);
  t->DataOfSize(kClient, 15, 20, true);
}

// A stream is reset in every state, by either side.
void Resets(Tunnel* t) {
  const spdy::HeaderList headers = PortForwardHeaders("data", 80, 0);
  t->Open(kClient, 1, headers);
  t->Reset(kClient, 1);

  t->Open(kClient, 3, headers);
  t->Reply(kServer, 3, {});
  t->Reset(kServer, 3);

  t->Open(kClient, 5, headers);
  t->DataOfSize(kClient, 5, 20);
  t->Reset(kClient, 5);

  t->Open(kClient, 7, headers);
  t->DataOfSize(kClient, 7, 20);
  t->DataOfSize(kServer, 7, 20);
  t->Reset(kServer, 7);

  t->Open(kClient, 9, headers);
  t->DataOfSize(kClient, 9, 20, true);
  t->Reset(kServer, 9);

  t->Open(kClient, 11, headers);
  t->Reply(kServer, 11, {}, kFin);
  t->DataOfSize(kClient, 11, 20);
  t->Reset(kClient, 11);

  // A stream that is over, and one that never was.
  t->Open(kClient, 13, headers);
  t->DataOfSize(kClient, 13, 20, true);
  t->DataOfSize(kServer, 13, 20, true);
  t->Reset(kClient, 13);
  t->Reset(kServer, 15);

  // Data that is on its way when the stream is reset arrives after the reset.
  t->Open(kClient, 17, headers);
  t->DataOfSize(kClient, 17, 20);
  t->Reset(kServer, 17);
  t->DataOfSize(kClient, 17, 20);
  t->DataOfSize(kClient, 17, 20);

  // Server data only, and a reset in the middle of an exchange of many frames.
  t->Open(kClient, 19, headers);
  t->DataOfSize(kServer, 19, 20);
  t->Reset(kClient, 19);
  t->Open(kClient, 21, headers);
  t->DataOfSize(kClient, 21, 20);
  t->DataOfSize(kClient, 21, 20);
  t->DataOfSize(kServer, 21, 20);
  t->DataOfSize(kClient, 21, 20);
  t->Reset(kClient, 21);
}

// An id that is used again says that its last stream is over.
void IdsThatAreUsedAgain(Tunnel* t) {
  for (int request = 0; request < 3; ++request) {
    t->Open(kClient, 1, PortForwardHeaders("data", 80, request));
    t->DataOfSize(kClient, 1, 30);
    t->DataOfSize(kServer, 1, 30);
  }
  t->DataOfSize(kClient, 1, 10, true);
  t->DataOfSize(kServer, 1, 10, true);
  t->Open(kClient, 1, PortForwardHeaders("data", 80, 3));
  t->DataOfSize(kServer, 1, 30);

  t->Open(kClient, 3, PortForwardHeaders("error", 80, 0));
  t->Reset(kClient, 3);
  t->Open(kClient, 3, PortForwardHeaders("error", 80, 1));
  t->Open(kClient, 3, PortForwardHeaders("error", 80, 2), kFin);
  t->DataOfSize(kServer, 3, 30);
  // The server opens a stream with an id of the client.
  t->Open(kServer, 3, {{"streamtype", "data"}});
  t->DataOfSize(kServer, 3, 30);
  t->DataOfSize(kClient, 3, 30);
}

// The frames that are about the connection, among the frames of the streams.
void FramesAboutTheConnection(Tunnel* t) {
  t->Settings(kClient);
  t->Settings(kServer);
  t->Open(kClient, 1, PortForwardHeaders("data", 80, 0));
  t->Ping(kClient, 1);
  t->Ping(kServer, 1);
  t->Reply(kServer, 1, {{":status", "200"}});
  t->DataOfSize(kClient, 1, 100);
  t->WindowUpdate(kServer, 1, 100);
  t->WindowUpdate(kServer, 0, 100);
  t->DataOfSize(kClient, 1, 100);
  t->Headers(kClient, 1, {{"more", "headers"}});
  t->DataOfSize(kServer, 1, 100);
  t->Ping(kServer, 2);
  t->WindowUpdate(kClient, 1, 100);
  t->Ping(kClient, 2);
  t->DataOfSize(kServer, 1, 100);
  t->Headers(kServer, 1, {{"more", "headers"}});
  t->DataOfSize(kClient, 1, 100);
  t->GoAway(kServer, 1);
  t->DataOfSize(kServer, 1, 100);
  t->GoAway(kClient, 0);
}

// Data frames without data and with one byte, and frames for streams that nobody opened.
void SmallFramesAndUnknownStreams(Tunnel* t) {
  t->Open(kClient, 1, PortForwardHeaders("data", 80, 0));
  t->Data(kClient, 1, "");
  t->Data(kServer, 1, "");
  for (int i = 0; i < 10; ++i) {
    t->DataOfSize(kClient, 1, 1);
    t->Data(kClient, 1, "");
  }
  for (int i = 0; i < 10; ++i) {
    t->DataOfSize(kServer, 1, 1);
  }
  t->DataOfSize(kClient, 1, 1, true);
  t->DataOfSize(kServer, 1, 1, true);

  // A stream that was opened before the tracer saw the connection is followed all the same.
  t->Data(kClient, 21, "");
  t->DataOfSize(kClient, 21, 30);
  t->DataOfSize(kServer, 21, 30);
  t->DataOfSize(kServer, 23, 30);
  t->DataOfSize(kClient, 23, 30);
  t->Reply(kServer, 25, {}, kFin);
  t->DataOfSize(kClient, 25, 30, true);
  t->Headers(kClient, 27, {{"trailer", "1"}}, kFin);
  t->Reply(kServer, 29, {});
  t->Headers(kServer, 29, {{"trailer", "1"}});
  t->Reset(kServer, 29);
  t->DataOfSize(kServer, 21, 30);
}

// Messages that are not binary are not a part of the tunnel, wherever they are.
void OtherMessagesInBetween(Tunnel* t) {
  t->Other(kClient, kOpText, "a text message before the tunnel");
  t->Open(kClient, 1, PortForwardHeaders("data", 80, 0));
  t->Other(kServer, kOpPing, "ping");
  t->Other(kClient, kOpPong, "ping");
  t->DataOfSize(kClient, 1, 50);
  t->Other(kServer, kOpText, "a text message in three frames", Shape{false, {2, 11}});
  t->DataOfSize(kClient, 1, 50);
  t->Other(kClient, kOpText, "");
  t->DataOfSize(kServer, 1, 50);
  t->Other(kClient, kOpPing, "");
  t->Other(kServer, kOpPong, "");
  t->DataOfSize(kClient, 1, 50);
  t->Other(kServer, kOpText, std::string(3000, 't'));
  t->DataOfSize(kServer, 1, 50);
  t->Other(kClient, kOpClose, std::string("\x03\xe8", 2));
  t->Other(kServer, kOpClose, std::string("\x03\xe8", 2));
}

struct Scenario {
  std::string name;
  std::function<void(Tunnel*)> write;
};

const std::vector<Scenario>& Scenarios() {
  static const auto* scenarios = new std::vector<Scenario>({
      {"port_forward", PortForward},
      {"many_streams", ManyStreams},
      {"ping_pong", PingPong},
      {"server_first", ServerFirst},
      {"half_closes", HalfCloses},
      {"resets", Resets},
      {"ids_that_are_used_again", IdsThatAreUsedAgain},
      {"frames_about_the_connection", FramesAboutTheConnection},
      {"small_frames_and_unknown_streams", SmallFramesAndUnknownStreams},
      {"other_messages_in_between", OtherMessagesInBetween},
  });
  return *scenarios;
}

class SpdyScenarioTest : public SpdyOracleTest, public ::testing::WithParamInterface<size_t> {
 protected:
  // Lets the two sides write the frames of the scenario, and send what the packing held back.
  void Write(Tunnel* tunnel) const {
    Scenarios()[GetParam()].write(tunnel);
    tunnel->Flush();
  }
};

TEST_P(SpdyScenarioTest, AFrameInEachMessage) {
  Tunnel tunnel(spdy::PortForwardConnection());
  Write(&tunnel);
  EXPECT_TRUE(Delivers(tunnel));
}

TEST_P(SpdyScenarioTest, WritesCutAtEveryByte) {
  Tunnel tunnel(spdy::PortForwardConnection());
  Write(&tunnel);
  const std::vector<Chunk> whole = WholeWrites(tunnel.sent());
  const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
  for (const message_type_t side : kSides) {
    const size_t size = StreamSize(whole, side);
    constexpr size_t kMaxSizeForEveryCut = 4000;
    const size_t step = size <= kMaxSizeForEveryCut ? 1 : 7;
    for (size_t pos = 1; pos < size; pos += step) {
      ASSERT_TRUE(Delivers(tunnel, CutAt(whole, side, {pos}), expected))
          << Name(side) << " side cut at " << pos;
    }
  }
}

TEST_P(SpdyScenarioTest, EventsOfEverySize) {
  Tunnel tunnel(spdy::PortForwardConnection());
  Write(&tunnel);
  const std::vector<Chunk> whole = WholeWrites(tunnel.sent());
  const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
  for (const size_t size : {1, 2, 3, 5, 8, 21, 100, 1000}) {
    ASSERT_TRUE(Delivers(tunnel, CutEvery(whole, size), expected)) << "events of " << size;
  }
  // The events as the kernel cuts a write into them.
  ASSERT_TRUE(Delivers(tunnel, CapturedWrites(tunnel.sent()), expected));
}

TEST_P(SpdyScenarioTest, EventsOfRandomSizesAtRandomTimes) {
  constexpr uint64_t kSeeds = 20;
  Tunnel tunnel(spdy::PortForwardConnection());
  Write(&tunnel);
  const std::vector<Chunk> whole = WholeWrites(tunnel.sent());
  const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    const std::vector<Chunk> chunks = CutAtRandom(whole, rng.Between(1, 200), &rng);
    Pipeline pipeline(tunnel.conn());
    ASSERT_TRUE(SameRecords(pipeline.RunAtRandom(chunks, rng.Between(1, 20), &rng), expected))
        << "seed " << seed;
  }
}

TEST_P(SpdyScenarioTest, EventsThatArriveOutOfOrder) {
  constexpr uint64_t kSeeds = 20;
  Tunnel tunnel(spdy::PortForwardConnection());
  Write(&tunnel);
  const std::vector<Chunk> whole = WholeWrites(tunnel.sent());
  const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    std::vector<Chunk> chunks = CutAtRandom(whole, rng.Between(1, 200), &rng);
    Shuffle(&chunks, &rng);
    Pipeline pipeline(tunnel.conn());
    ASSERT_TRUE(SameRecords(pipeline.Run(chunks, Pipeline::Processing::kAtTheEnd), expected))
        << "seed " << seed;
  }
}

// The bytes of the SPDY connection of a side in messages of one size: a message holds many
// frames, or a frame is in many messages, and the first words of a frame are in two of them.
TEST_P(SpdyScenarioTest, FramesInMessagesOfEverySize) {
  for (const bool at_frame_ends : {false, true}) {
    for (const size_t size : {1, 2, 3, 5, 7, 8, 9, 10, 16, 33, 100, 1000, 100000}) {
      Packing packing;
      packing.at_frame_ends = at_frame_ends;
      packing.every = size;
      Tunnel tunnel(spdy::PortForwardConnection(), packing);
      Write(&tunnel);
      ASSERT_TRUE(Delivers(tunnel))
          << "messages of " << size << ", ending with the frames: " << at_frame_ends;
    }
  }
}

// One more message, which ends at each byte of the SPDY connection of a side in turn.
TEST_P(SpdyScenarioTest, FramesCutIntoMessagesAtEveryByte) {
  Tunnel whole(spdy::PortForwardConnection());
  Write(&whole);
  for (const message_type_t side : kSides) {
    const size_t size = SpdySize(whole, side);
    constexpr size_t kMaxSizeForEveryCut = 2500;
    const size_t step = size <= kMaxSizeForEveryCut ? 1 : 5;
    for (size_t pos = 1; pos < size; pos += step) {
      for (const bool at_frame_ends : {true, false}) {
        Packing packing;
        packing.at_frame_ends = at_frame_ends;
        (side == kClient ? packing.client_cuts : packing.server_cuts) = {pos};
        Tunnel tunnel(spdy::PortForwardConnection(), packing);
        Write(&tunnel);
        ASSERT_TRUE(Delivers(tunnel)) << Name(side) << " side cut at " << pos
                                      << ", messages ending with the frames: " << at_frame_ends;
      }
    }
  }
}

// The messages of the tunnel in WebSocket frames of many sizes, some of them without payload.
TEST_P(SpdyScenarioTest, MessagesInManyFrames) {
  const std::vector<std::vector<size_t>> shapes = {
      {1}, {0}, {2, 3}, {8}, {7, 1}, {0, 0, 9}, {1, 1, 1, 1, 1, 1, 1, 1, 1}, {125}, {126, 1}};
  for (const std::vector<size_t>& frame_sizes : shapes) {
    for (const size_t every : {0, 150}) {
      Packing packing;
      packing.every = every;
      packing.shape = [frame_sizes](size_t) {
        Shape shape;
        shape.frame_sizes = frame_sizes;
        return shape;
      };
      Tunnel tunnel(spdy::PortForwardConnection(), packing);
      Write(&tunnel);
      ASSERT_TRUE(Delivers(tunnel))
          << "first frame of " << frame_sizes[0] << ", " << frame_sizes.size() + 1 << " frames";
      // The frames, in turn, in events of a few bytes.
      ASSERT_TRUE(Delivers(tunnel, CutEvery(WholeWrites(tunnel.sent()), 3),
                           spdy::ExpectedRecords(tunnel, CurrentLimits())))
          << "first frame of " << frame_sizes[0] << ", " << frame_sizes.size() + 1 << " frames";
    }
  }
}

// The messages of the tunnel are compressed, as the extension lets a side do for any message.
TEST_P(SpdyScenarioTest, MessagesThatAreCompressed) {
  const std::string_view extensions[] = {
      "permessage-deflate",
      "permessage-deflate; client_no_context_takeover",
      "permessage-deflate; server_no_context_takeover; client_no_context_takeover",
      "permessage-deflate; client_max_window_bits=15; server_max_window_bits=15",
  };
  for (const std::string_view extension : extensions) {
    for (const size_t every : {0, 40}) {
      for (const bool many_frames : {false, true}) {
        Connection conn = spdy::PortForwardConnection();
        conn.extensions = std::string(extension);
        Packing packing;
        packing.every = every;
        packing.shape = [many_frames](size_t) {
          Shape shape;
          shape.compressed = true;
          if (many_frames) {
            shape.frame_sizes = {1, 4, 9};
          }
          return shape;
        };
        Tunnel tunnel(conn, packing);
        Write(&tunnel);
        ASSERT_TRUE(Delivers(tunnel))
            << extension << ", messages of " << every << ", in many frames: " << many_frames;
        ASSERT_TRUE(Delivers(tunnel, CutEvery(WholeWrites(tunnel.sent()), 5),
                             spdy::ExpectedRecords(tunnel, CurrentLimits())))
            << extension << ", messages of " << every << ", in many frames: " << many_frames;
      }
    }
  }
}

// With limits below the sizes of the messages, the tracer holds the beginning of a message
// only. It goes on behind the rest if that is all of one frame, and loses track otherwise.
TEST_P(SpdyScenarioTest, LimitsBelowTheSizesOfTheMessages) {
  const std::pair<uint32_t, uint32_t> limits[] = {{1024, 7}, {1024, 100}, {100, 100}, {64, 24},
                                                  {16, 48},  {9, 9},      {8, 8}};
  for (const auto& [payload_limit, reconstruction_limit] : limits) {
    SetLimits(payload_limit, reconstruction_limit);
    for (const bool at_frame_ends : {true, false}) {
      for (const size_t every : {0, 50, 97, 200}) {
        Packing packing;
        packing.at_frame_ends = at_frame_ends;
        packing.every = every;
        Tunnel tunnel(spdy::PortForwardConnection(), packing);
        Write(&tunnel);
        ASSERT_TRUE(Delivers(tunnel))
            << "limits of " << payload_limit << " and " << reconstruction_limit << ", messages of "
            << every << ", ending with the frames: " << at_frame_ends;
      }
    }
  }
}

// Without reconstruction, every message is a record of its own.
TEST_P(SpdyScenarioTest, WithoutReconstruction) {
  FLAGS_stirling_websocket_reconstruct_messages = false;
  for (const size_t every : {0, 60}) {
    Packing packing;
    packing.every = every;
    Tunnel tunnel(spdy::PortForwardConnection(), packing);
    Write(&tunnel);
    const std::vector<Record> expected =
        FrameRecords(tunnel.sent(), tunnel.conn(), CurrentLimits());
    ASSERT_EQ(Count(expected, RecordKind::kFrame), tunnel.sent().size());
    ASSERT_TRUE(Delivers(tunnel, WholeWrites(tunnel.sent()), expected)) << "messages of " << every;
    ASSERT_TRUE(Delivers(tunnel, CutEvery(WholeWrites(tunnel.sent()), 7), expected))
        << "messages of " << every;
  }
}

INSTANTIATE_TEST_SUITE_P(Scenarios, SpdyScenarioTest,
                         ::testing::Range(size_t{0}, Scenarios().size()),
                         [](const ::testing::TestParamInfo<size_t>& info) {
                           return Scenarios()[info.param].name;
                         });

//-----------------------------------------------------------------------------
// What the records say, written out
//-----------------------------------------------------------------------------

// The records of a forwarded connection, as they are written here and not worked out.
TEST_F(SpdyOracleTest, APortForwardAsItIsShown) {
  const std::string request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
  const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
  Tunnel tunnel(spdy::PortForwardConnection());
  tunnel.Open(kClient, 1, PortForwardHeaders("error", 80, 0));
  tunnel.Open(kClient, 3, PortForwardHeaders("data", 80, 0));
  tunnel.Reply(kServer, 1, {});
  tunnel.Reply(kServer, 3, {});
  tunnel.Data(kClient, 3, request.substr(0, 16));
  tunnel.Data(kClient, 3, request.substr(16));
  tunnel.Data(kServer, 3, response);
  tunnel.Data(kClient, 3, "", true);
  tunnel.Data(kServer, 3, "", true);

  for (const Pipeline::Processing processing : kProcessings) {
    Pipeline pipeline(tunnel.conn());
    const std::vector<Record> records = pipeline.Run(WholeWrites(tunnel.sent()), processing);
    ASSERT_EQ(records.size(), 3U);
    EXPECT_EQ(records[0].kind, RecordKind::kStream);
    EXPECT_EQ(records[0].msg.type, kClient);
    EXPECT_EQ(records[0].msg.payload, "port: 80\nrequestid: 0\nstreamtype: error");
    EXPECT_EQ(records[0].msg.timestamp_ns, tunnel.sent()[0].timestamp_ns);
    EXPECT_EQ(records[1].kind, RecordKind::kStream);
    EXPECT_EQ(records[1].msg.payload, "port: 80\nrequestid: 0\nstreamtype: data");
    EXPECT_EQ(records[1].msg.payload_size, records[1].msg.payload.size());

    const Record& exchange = records[2];
    EXPECT_EQ(exchange.kind, RecordKind::kData);
    EXPECT_EQ(exchange.msg.type, kClient);
    EXPECT_EQ(exchange.msg.opcode, Opcode::kBinary);
    EXPECT_EQ(exchange.msg.timestamp_ns, tunnel.sent()[4].timestamp_ns);
    EXPECT_EQ(exchange.msg.fragments, 2U);
    EXPECT_EQ(exchange.msg.payload, request);
    EXPECT_EQ(exchange.msg.payload_size, request.size());
    EXPECT_EQ(exchange.output, response);
    EXPECT_EQ(exchange.output_size, response.size());
    EXPECT_EQ(exchange.subprotocol, spdy::kPortForwardProtocol);
    EXPECT_EQ(exchange.req_path, tunnel.conn().path);
  }
  // The model says the same.
  EXPECT_TRUE(Delivers(tunnel));
}

//-----------------------------------------------------------------------------
// The limits of the tracer
//-----------------------------------------------------------------------------

// The tracer follows a number of streams. For one more, it gives up the one with the lowest id,
// whose exchange becomes a record. What is sent on a stream that it gave up is followed again.
TEST_F(SpdyOracleTest, MoreStreamsThanAreFollowed) {
  constexpr uint32_t kStreams = spdy::kMaxStreams + 44;
  for (const uint32_t opened_at_once : {kStreams, uint32_t{spdy::kMaxStreams}, uint32_t{7}}) {
    Tunnel tunnel(spdy::PortForwardConnection());
    for (uint32_t first = 0; first < kStreams; first += opened_at_once) {
      const uint32_t last = std::min(kStreams, first + opened_at_once);
      for (uint32_t i = first; i < last; ++i) {
        tunnel.Open(kClient, 2 * i + 1, PortForwardHeaders("data", 80, i));
        tunnel.DataOfSize(kClient, 2 * i + 1, 10 + i % 5);
      }
      for (uint32_t i = first; i < last; ++i) {
        tunnel.DataOfSize(kServer, 2 * i + 1, 20);
      }
    }
    for (uint32_t i = 0; i < kStreams; ++i) {
      tunnel.DataOfSize(kClient, 2 * i + 1, 3, true);
      tunnel.Data(kServer, 2 * i + 1, "", true);
    }
    // The exchanges of the streams that were given up are records of their own.
    const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
    EXPECT_GT(Count(expected, RecordKind::kData), kStreams);
    EXPECT_EQ(Count(expected, RecordKind::kStream), kStreams);
    EXPECT_TRUE(Delivers(tunnel)) << opened_at_once << " streams opened at once";
  }
}

// The exchanges of all the streams hold a megabyte together. With more, they all become records.
TEST_F(SpdyOracleTest, MoreKeptThanTheLimit) {
  constexpr uint32_t kStreams = 6;
  constexpr size_t kFrameSize = 50000;
  constexpr size_t kFrames = 4;
  for (const message_type_t side : kSides) {
    Tunnel tunnel(spdy::PortForwardConnection());
    for (uint32_t i = 0; i < kStreams; ++i) {
      tunnel.Open(kClient, 2 * i + 1, PortForwardHeaders("data", 80, i));
    }
    for (uint32_t i = 0; i < kStreams; ++i) {
      for (size_t frame = 0; frame < kFrames; ++frame) {
        tunnel.DataOfSize(side, 2 * i + 1, kFrameSize);
      }
    }
    for (uint32_t i = 0; i < kStreams; ++i) {
      tunnel.DataOfSize(kClient, 2 * i + 1, 100);
      tunnel.DataOfSize(kServer, 2 * i + 1, 100, true);
      tunnel.Data(kClient, 2 * i + 1, "", true);
    }
    ASSERT_GT(kStreams * kFrames * kFrameSize, spdy::kMaxKeptBytes);
    const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
    EXPECT_GT(Count(expected, RecordKind::kData), kStreams);
    EXPECT_TRUE(Delivers(tunnel)) << Name(side) << " side sends";
  }
}

// The exchanges go on as long as they hold no more together than the limit, to the byte.
TEST_F(SpdyOracleTest, ExchangesThatHoldAsMuchAsTheLimitAllows) {
  constexpr size_t kFrames = 4;
  const size_t limit = CurrentLimits().reconstruction_limit;
  const uint32_t full = spdy::kMaxKeptBytes / limit;
  ASSERT_EQ(full * limit, spdy::kMaxKeptBytes);
  for (const message_type_t side : kSides) {
    for (const size_t more : {0, 1}) {
      Tunnel tunnel(spdy::PortForwardConnection());
      for (uint32_t i = 0; i <= full; ++i) {
        tunnel.Open(kClient, 2 * i + 1, PortForwardHeaders("data", 80, i));
      }
      for (uint32_t i = 0; i < full; ++i) {
        for (size_t frame = 0; frame < kFrames; ++frame) {
          tunnel.DataOfSize(side, 2 * i + 1, limit / kFrames);
        }
      }
      tunnel.DataOfSize(side, 2 * full + 1, more);
      // The first exchange ends here if it went on until now.
      tunnel.DataOfSize(side, 1, 100);
      const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
      EXPECT_EQ(Count(expected, RecordKind::kData), full + 2 * more);
      EXPECT_TRUE(Delivers(tunnel)) << Name(side) << " side sends " << more << " more";
    }
  }
}

// Once the tracer lost track of a side, a very long data frame is a sign that it went on in a wrong
// place. The other side is not concerned, and neither is a side before it was lost.
TEST_F(SpdyOracleTest, LongDataFramesOnceFramesWereLost) {
  constexpr size_t kMax = spdy::kMaxDataFrameSizeAfterLoss;
  for (const message_type_t side : kSides) {
    const message_type_t other = side == kClient ? kServer : kClient;
    Tunnel tunnel(spdy::PortForwardConnection());
    tunnel.Open(kClient, 1, PortForwardHeaders("data", 80, 0));
    tunnel.DataOfSize(side, 1, kMax + 1);
    tunnel.AddUnreadable(side, spdy::ControlFrame(5, 0, spdy::Word(1)));
    tunnel.Ping(side, 1);
    tunnel.DataOfSize(side, 1, kMax);
    tunnel.DataOfSize(other, 1, kMax + 1);
    tunnel.DataOfSize(side, 1, kMax + 1);
    tunnel.DataOfSize(side, 1, 10);
    tunnel.Ping(side, 3);
    tunnel.DataOfSize(side, 1, 20);
    EXPECT_TRUE(Delivers(tunnel)) << Name(side) << " side lost";
  }
}

// An exchange that began more than half a minute ago becomes a record when the next binary
// message arrives, if the tracer did not look at the ages within the last second.
TEST_F(SpdyOracleTest, ExchangesThatWaitTooLong) {
  constexpr uint64_t kMs = 1000 * 1000;
  Tunnel tunnel(spdy::PortForwardConnection());
  for (const uint32_t id : {1, 3, 5, 7}) {
    tunnel.Open(kClient, id, PortForwardHeaders("data", 80, id / 2));
  }
  tunnel.DataOfSize(kClient, 1, 10);
  // Not long enough.
  tunnel.Wait(29000 * kMs);
  tunnel.DataOfSize(kClient, 3, 10);
  // Long enough, but the ages were looked at less than a second ago.
  tunnel.Wait(spdy::kCheckPeriodNs - 1500);
  tunnel.DataOfSize(kServer, 1, 10);
  // A message that is not binary does not make the tracer look.
  tunnel.Wait(2000 * kMs);
  tunnel.Other(kClient, kOpText, "not a part of the tunnel");
  // The exchange of stream 1 becomes a record before this is added to it.
  tunnel.DataOfSize(kServer, 1, 10);
  tunnel.DataOfSize(kClient, 1, 10);

  // An exchange that is half a minute old to the nanosecond stays. It goes when the tracer
  // looks the next time, a second later.
  tunnel.Wait(5000 * kMs);
  tunnel.DataOfSize(kClient, 5, 10);
  const uint64_t began_ns = tunnel.sent().back().timestamp_ns;
  tunnel.Wait(spdy::kMaxExchangeNs - 1000);
  tunnel.DataOfSize(kServer, 5, 10);
  EXPECT_EQ(tunnel.sent().back().timestamp_ns, began_ns + spdy::kMaxExchangeNs);
  tunnel.Wait(spdy::kCheckPeriodNs);
  tunnel.DataOfSize(kServer, 5, 10);

  // Many exchanges at once, and a stream without one.
  tunnel.Wait(40000 * kMs);
  tunnel.Ping(kServer, 1);
  tunnel.Wait(40000 * kMs);
  tunnel.Ping(kClient, 1);
  for (const uint32_t id : {1, 3, 5, 7}) {
    tunnel.DataOfSize(kServer, id, 10, true);
    tunnel.Data(kClient, id, "", true);
  }

  const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
  // Without the ages, the streams had five exchanges.
  EXPECT_EQ(Count(expected, RecordKind::kData), 10U);
  EXPECT_TRUE(Delivers(tunnel));
  EXPECT_TRUE(Delivers(tunnel, CutEvery(WholeWrites(tunnel.sent()), 5), expected));
}

// With limits below the size of the first two words of a frame, the tracer never holds these
// words of a frame that is a message of its own, and it shows nothing of the streams. It holds
// them if they come in messages each of which is within the limits.
TEST_F(SpdyOracleTest, LimitsBelowTheFirstWordsOfAFrame) {
  for (const uint32_t limit : {1, 2, 3, 7}) {
    SetLimits(limit, limit);
    for (const size_t every : {0, 5, 64}) {
      Packing packing;
      packing.every = every;
      Tunnel tunnel(spdy::PortForwardConnection(), packing);
      PortForward(&tunnel);
      ManyStreams(&tunnel);
      tunnel.Flush();
      if (every == 0) {
        EXPECT_TRUE(spdy::ExpectedRecords(tunnel, CurrentLimits()).empty()) << "limit of " << limit;
      }
      EXPECT_TRUE(Delivers(tunnel)) << "limit of " << limit << ", messages of " << every;
    }
  }
}

// The record of an exchange holds the beginning of what each side sent, up to a limit, and the
// sizes of all of it.
TEST_F(SpdyOracleTest, ExchangesLongerThanTheLimit) {
  const std::pair<uint32_t, uint32_t> limits[] = {{1024, 100}, {1024, 1}, {2048, 2000}, {50, 500}};
  for (const auto& [payload_limit, reconstruction_limit] : limits) {
    SetLimits(payload_limit, reconstruction_limit);
    Tunnel tunnel(spdy::PortForwardConnection());
    tunnel.Open(kClient, 1, PortForwardHeaders("data", 80, 0));
    for (const size_t size : {60, 39, 1, 1, 130, 400}) {
      tunnel.DataOfSize(kClient, 1, size);
    }
    for (const size_t size : {99, 1, 1, 400}) {
      tunnel.DataOfSize(kServer, 1, size);
    }
    tunnel.DataOfSize(kClient, 1, reconstruction_limit);
    tunnel.DataOfSize(kServer, 1, reconstruction_limit + 1);
    tunnel.DataOfSize(kClient, 1, reconstruction_limit - 1, true);
    tunnel.Data(kServer, 1, "", true);
    EXPECT_TRUE(Delivers(tunnel)) << "limits of " << payload_limit << " and "
                                  << reconstruction_limit;
  }
}

// A data frame of the largest size that a frame can say, in messages that are longer than what
// the tracer holds of a message.
TEST_F(SpdyOracleTest, ADataFrameOfTheLargestSize) {
  constexpr size_t kMessageSize = 300000;
  Packing packing;
  packing.every = kMessageSize;
  Tunnel tunnel(spdy::PortForwardConnection(), packing);
  tunnel.Open(kClient, 1, PortForwardHeaders("data", 80, 0));
  tunnel.DataOfSize(kServer, 1, 100);
  tunnel.DataOfSize(kClient, 1, spdy::kMaxFrameLength, true);
  tunnel.DataOfSize(kServer, 1, 100, true);
  tunnel.Open(kClient, 3, PortForwardHeaders("data", 80, 1));
  tunnel.DataOfSize(kClient, 3, 100, true);
  tunnel.DataOfSize(kServer, 3, 100, true);

  const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
  const std::vector<Record> exchanges = OfKind(expected, RecordKind::kData);
  ASSERT_EQ(exchanges.size(), 3U);
  EXPECT_EQ(exchanges[1].msg.payload_size, spdy::kMaxFrameLength);
  EXPECT_LT(exchanges[1].msg.payload.size(), CurrentLimits().reconstruction_limit);
  EXPECT_EQ(exchanges[1].msg.fragments, 1U);
  EXPECT_TRUE(Delivers(tunnel));
}

// The same frame from the server, in one write of which the kernel captures the beginning only:
// the tracer knows the size of what it did not get, and goes on behind it.
TEST_F(SpdyOracleTest, ADataFrameOfTheLargestSizeThatIsNotCaptured) {
  constexpr size_t kHeld = 1000;
  Packing packing;
  packing.server_cuts = {spdy::kFrameHeaderSize + kHeld};
  Tunnel tunnel(spdy::PortForwardConnection(), packing);
  tunnel.Open(kClient, 1, PortForwardHeaders("data", 80, 0));
  tunnel.DataOfSize(kClient, 1, 100, true);
  tunnel.DataOfSize(kServer, 1, spdy::kMaxFrameLength, true);
  const size_t not_captured = tunnel.sent().size() - 1;
  // The tracer may have lost its place among the frames of the WebSocket connection.
  tunnel.Ping(kServer, 1);
  tunnel.Open(kClient, 3, PortForwardHeaders("data", 80, 1));
  tunnel.DataOfSize(kClient, 3, 100, true);
  tunnel.DataOfSize(kServer, 3, 100, true);

  spdy::Seen seen;
  seen.held[not_captured] = 0;
  const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits(), seen);
  const std::vector<Record> exchanges = OfKind(expected, RecordKind::kData);
  ASSERT_EQ(exchanges.size(), 2U);
  EXPECT_EQ(exchanges[0].output_size, spdy::kMaxFrameLength);
  EXPECT_EQ(exchanges[0].output.size(), kHeld);

  // The tracer makes records after each event, as it does while a connection is in use. A
  // stream that is given an event so far behind its last one gives up the bytes that it did not
  // parse yet.
  Pipeline pipeline(tunnel.conn());
  const std::vector<Record> records =
      pipeline.Run(CapturedWrites(tunnel.sent()), Pipeline::Processing::kAfterEachEvent);
  EXPECT_TRUE(SameRecords(OfKind(records, RecordKind::kData), exchanges));
}

//-----------------------------------------------------------------------------
// Random sessions
//-----------------------------------------------------------------------------

size_t RandomDataSize(Rng* rng) {
  switch (rng->Below(12)) {
    case 0:
      return 0;
    case 1:
      return 1;
    case 2:
      return rng->Between(7, 9);
    case 3:
      return rng->Between(1000, 3000);
    case 4:
      return rng->OneIn(4) ? rng->Between(60000, 70000) : 100;
    default:
      return rng->Below(200);
  }
}

// Lets a side write a frame of any kind for one of a few streams. The frames follow no rule of
// the draft about what a stream may carry when, and the tracer is expected to follow them all
// the same.
void WriteRandomFrame(Rng* rng, bool other_messages, Tunnel* t) {
  // The numbers are taken one in a statement, so that every compiler takes them in this order.
  const message_type_t side = rng->OneIn(2) ? kClient : kServer;
  const uint32_t id = rng->Between(1, 9);
  const uint8_t fin = rng->OneIn(4) ? kFin : 0;
  const uint8_t open_flags = rng->OneIn(5) ? rng->Below(4) : 0;
  switch (rng->Below(24)) {
    case 0:
    case 1:
      t->Open(kClient, id, PortForwardHeaders("data", 8000 + id, rng->Below(100)), open_flags);
      break;
    case 2:
      t->Open(kServer, id, {{"streamtype", "error"}}, open_flags);
      break;
    case 3:
      t->Reply(side, id, {{":status", "200"}}, fin);
      break;
    case 4:
      t->Headers(side, id, {{"more", "headers"}}, fin);
      break;
    case 5:
      t->Reset(side, id);
      break;
    case 6:
      t->Ping(side, rng->Below(1000));
      break;
    case 7:
      t->WindowUpdate(side, id, rng->Between(1, 100000));
      break;
    case 8:
      if (rng->OneIn(2)) {
        t->Settings(side);
      } else {
        t->GoAway(side, id);
      }
      break;
    case 9:
      if (other_messages) {
        const uint8_t opcode = rng->OneIn(2) ? kOpText : kOpPing;
        t->Other(side, opcode, rng->Text(rng->Below(100)));
      }
      break;
    default:
      t->DataOfSize(side, id, RandomDataSize(rng), fin);
      break;
  }
}

// Lets a side write bytes that are no frame of SPDY/3.1, or a frame of which the tracer does not
// read all.
void WriteHostileFrame(Rng* rng, Tunnel* t) {
  const message_type_t side = rng->OneIn(2) ? kClient : kServer;
  const uint32_t id = rng->Between(1, 9);
  const size_t size = rng->Below(8);
  switch (rng->Below(6)) {
    case 0:
      // A type that SPDY/3.1 does not have.
      t->AddUnreadable(side, spdy::ControlFrame(rng->Pick<uint16_t>({0, 5, 10, 0x100}), 0,
                                                std::string(2 * size, '\0')));
      break;
    case 1:
      // Another version.
      t->AddUnreadable(
          side, spdy::ControlFrame(spdy::kPing, 0, spdy::Word(1), rng->Pick<uint16_t>({2, 4})));
      break;
    case 2:
      // Too short for its type.
      t->AddUnreadable(side, spdy::ControlFrame(spdy::kRstStream, 0, std::string(size, '\0')));
      break;
    case 3:
      // Longer than what the tracer keeps of a control frame.
      t->AddOther(side,
                  spdy::ControlFrame(spdy::kSettings, 0,
                                     std::string(spdy::kMaxControlFrameSize + 4 + 8 * size, 'x')));
      break;
    case 4: {
      // Bytes that are no zlib stream where the headers belong.
      TunnelFrame frame = FrameOfKind(side, TunnelFrame::Kind::kOpen, id,
                                      spdy::SynStreamFrame(id, std::string(8 + size, 'x')));
      frame.breaks_headers = true;
      t->Add(std::move(frame));
      break;
    }
    default: {
      // Headers that end before the last of them.
      const std::string block = spdy::Word(3) + spdy::Word(4) + "name" + spdy::Word(5) + "value";
      TunnelFrame frame = FrameOfKind(side, TunnelFrame::Kind::kOpen, id,
                                      spdy::SynStreamFrame(id, t->writer(side)->Deflate(block)));
      frame.headers_shown = false;
      t->Add(std::move(frame));
      break;
    }
  }
}

Packing RandomPacking(Rng* rng) {
  Packing packing;
  switch (rng->Below(5)) {
    case 0:
      packing.every = rng->Between(1, 300);
      break;
    case 1:
      packing.at_frame_ends = false;
      packing.every = rng->Between(1, 2000);
      break;
    case 2:
      packing.at_frame_ends = false;
      packing.every = rng->Between(60000, 140000);
      break;
    default:
      break;
  }
  if (rng->OneIn(3)) {
    auto shape_rng = std::make_shared<Rng>(rng->Next());
    packing.shape = [shape_rng](size_t size) {
      Shape shape;
      const size_t frames = shape_rng->Below(4);
      for (size_t i = 0; i < frames; ++i) {
        shape.frame_sizes.push_back(shape_rng->Below(size + 2));
      }
      return shape;
    };
  }
  return packing;
}

class SpdyRandomTest : public SpdyOracleTest, public ::testing::WithParamInterface<uint64_t> {};

TEST_P(SpdyRandomTest, RandomFramesInRandomMessagesAndEvents) {
  constexpr uint64_t kSeedsInAShard = 12;
  constexpr size_t kFrames = 120;
  const std::pair<uint32_t, uint32_t> limits[] = {
      {1024, 256 * 1024}, {1024, 256 * 1024}, {1024, 50}, {64, 100}, {200, 3000}};
  for (uint64_t i = 0; i < kSeedsInAShard; ++i) {
    const uint64_t seed = GetParam() * kSeedsInAShard + i + 1;
    Rng rng(seed);
    const auto& [payload_limit, reconstruction_limit] = limits[rng.Below(std::size(limits))];
    SetLimits(payload_limit, reconstruction_limit);

    Tunnel tunnel(spdy::PortForwardConnection(), RandomPacking(&rng), seed);
    for (size_t frame = 0; frame < kFrames; ++frame) {
      WriteRandomFrame(&rng, true, &tunnel);
    }
    tunnel.Flush();

    const std::vector<Chunk> whole = WholeWrites(tunnel.sent());
    const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
    ASSERT_TRUE(Delivers(tunnel, whole, expected)) << "seed " << seed;
    const std::vector<Chunk> chunks = CutAtRandom(whole, rng.Between(1, 5000), &rng);
    Pipeline pipeline(tunnel.conn());
    ASSERT_TRUE(SameRecords(pipeline.RunAtRandom(chunks, rng.Between(1, 30), &rng), expected))
        << "seed " << seed;
  }
}

// Random frames with bytes among them that are no frames, and with frames of which the tracer
// does not read all. A message holds some frames. If the tracer lost track before, it goes on
// with a message whose first frame is a control frame, and it can lose track in that message
// again.
TEST_P(SpdyRandomTest, RandomFramesWithBytesThatAreNoFramesAmongThem) {
  constexpr uint64_t kSeedsInAShard = 12;
  constexpr uint64_t kFirstSeed = 1000;
  constexpr size_t kFrames = 150;
  for (uint64_t i = 0; i < kSeedsInAShard; ++i) {
    const uint64_t seed = kFirstSeed + GetParam() * kSeedsInAShard + i;
    Rng rng(seed);
    Packing packing;
    packing.at_frame_ends = rng.OneIn(3);
    Tunnel tunnel(spdy::PortForwardConnection(), packing, seed);
    for (size_t frame = 0; frame < kFrames; ++frame) {
      if (rng.OneIn(8)) {
        WriteHostileFrame(&rng, &tunnel);
      } else {
        WriteRandomFrame(&rng, true, &tunnel);
      }
      if (rng.OneIn(3)) {
        tunnel.Flush(rng.OneIn(2) ? kClient : kServer);
      }
    }
    tunnel.Flush();

    const std::vector<Chunk> whole = WholeWrites(tunnel.sent());
    const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
    ASSERT_TRUE(Delivers(tunnel, whole, expected)) << "seed " << seed;
    const std::vector<Chunk> chunks = CutAtRandom(whole, rng.Between(1, 5000), &rng);
    Pipeline pipeline(tunnel.conn());
    ASSERT_TRUE(SameRecords(pipeline.RunAtRandom(chunks, rng.Between(1, 30), &rng), expected))
        << "seed " << seed;
  }
}

INSTANTIATE_TEST_SUITE_P(Seeds, SpdyRandomTest, ::testing::Range(uint64_t{0}, uint64_t{10}));

//-----------------------------------------------------------------------------
// Bytes that the tracer does not get
//-----------------------------------------------------------------------------

// The two ways in which the tracer loses bytes: bytes of a write that were not captured, in
// whose place there are zeros, and events that never arrive.
enum class Loss { kNotCaptured, kMissing };

std::vector<Chunk> Lose(const std::vector<Chunk>& chunks, Loss loss, message_type_t side,
                        size_t begin, size_t end) {
  return loss == Loss::kNotCaptured ? Blank(chunks, side, begin, end)
                                    : Drop(chunks, side, begin, end);
}

// The part of a session in which bytes are lost. On each side, data frames of one exchange are
// before and after a frame that is about the connection, so that a frame to go on with follows
// some of the lost bytes at once.
void WriteFirstPart(Tunnel* t) {
  t->Open(kClient, 1, PortForwardHeaders("error", 8080, 0));
  t->Open(kClient, 3, PortForwardHeaders("data", 8080, 0));
  t->Reply(kServer, 1, {});
  t->Reply(kServer, 3, {});
  t->Data(kClient, 1, "", true);
  t->DataOfSize(kClient, 3, 40);
  t->DataOfSize(kClient, 3, 40);
  t->Ping(kClient, 1);
  t->DataOfSize(kClient, 3, 40);
  t->DataOfSize(kServer, 3, 60);
  t->DataOfSize(kServer, 3, 60);
  t->Ping(kServer, 1);
  t->DataOfSize(kServer, 3, 60);
  t->WindowUpdate(kServer, 3, 120);
  t->DataOfSize(kServer, 3, 60);

  t->Open(kClient, 5, PortForwardHeaders("error", 8080, 1));
  t->Open(kClient, 7, PortForwardHeaders("data", 8080, 1));
  t->Reply(kServer, 5, {});
  t->Reply(kServer, 7, {});
  t->DataOfSize(kClient, 7, 30);
  t->DataOfSize(kServer, 7, 30);
  t->DataOfSize(kClient, 7, 30);
  t->DataOfSize(kClient, 3, 40);
  t->WindowUpdate(kClient, 3, 240);
  t->DataOfSize(kClient, 3, 40);
  t->DataOfSize(kServer, 7, 30);
  t->Data(kClient, 7, "", true);
  t->Data(kServer, 7, "", true);
  t->Data(kServer, 5, "", true);
  t->DataOfSize(kServer, 3, 60);
}

// The part of a session that follows the lost bytes: frames that begin a message, with which the
// tracer can go on, and after them streams that were not open before.
void WriteSecondPart(Tunnel* t) {
  constexpr uint32_t kPings = 8;
  for (uint32_t i = 0; i < kPings; ++i) {
    t->Ping(kClient, 2 * i + 1);
    t->Ping(kServer, 2 * i + 1);
  }
  t->Open(kClient, 101, PortForwardHeaders("error", 9090, 7));
  t->Open(kClient, 103, PortForwardHeaders("data", 9090, 7));
  t->Reply(kServer, 101, {});
  t->Reply(kServer, 103, {});
  t->Data(kClient, 101, "", true);
  t->DataOfSize(kClient, 103, 50);
  t->DataOfSize(kServer, 103, 70);
  t->DataOfSize(kServer, 103, 10);
  t->DataOfSize(kClient, 103, 20);
  t->DataOfSize(kClient, 103, 20);
  t->DataOfSize(kServer, 103, 10);
  t->Data(kClient, 103, "", true);
  t->Data(kServer, 103, "", true);
  t->Data(kServer, 101, "", true);
}

// A session whose first part loses bytes.
struct LossySession {
  // The first message of the second part, and when it was sent.
  size_t second_part = 0;
  uint64_t second_part_ns = 0;
  // The sizes of the streams of the two sides at the end of the first part.
  size_t client_size = 0;
  size_t server_size = 0;
  std::vector<Chunk> whole;
  // The records of the second part, if the headers of the side that lost bytes can be read, and
  // if they cannot.
  std::vector<Record> with_headers;
  std::vector<Record> without_headers;
};

LossySession Finish(message_type_t lossy_side, Tunnel* tunnel) {
  LossySession session;
  session.second_part = tunnel->sent().size();
  const std::vector<Chunk> first_part = WholeWrites(tunnel->sent());
  session.client_size = StreamSize(first_part, kClient);
  session.server_size = StreamSize(first_part, kServer);
  WriteSecondPart(tunnel);
  session.second_part_ns = tunnel->sent()[session.second_part].timestamp_ns;
  session.whole = WholeWrites(tunnel->sent());

  spdy::Seen seen;
  seen.first_message = session.second_part;
  session.with_headers = spdy::ExpectedRecords(*tunnel, CurrentLimits(), seen);
  (lossy_side == kClient ? seen.client_headers_lost : seen.server_headers_lost) = true;
  session.without_headers = spdy::ExpectedRecords(*tunnel, CurrentLimits(), seen);
  return session;
}

// Whether the records of the second part of a session are the ones that follow from what was
// sent in it. The headers of the streams that a side opens after it lost bytes stay unreadable
// if the lost bytes held headers, because the headers of a side are one zlib stream: the record
// of such a stream has no headers.
::testing::AssertionResult Recovers(const LossySession& session,
                                    const std::vector<Record>& records) {
  std::vector<Record> second_part;
  for (const Record& record : records) {
    if (record.kind != RecordKind::kFrame && record.msg.timestamp_ns >= session.second_part_ns) {
      second_part.push_back(record);
    }
  }
  if (SameRecords(second_part, session.with_headers)) {
    return ::testing::AssertionSuccess();
  }
  return SameRecords(second_part, session.without_headers);
}

class SpdyLossTest : public SpdyOracleTest,
                     public ::testing::WithParamInterface<std::tuple<message_type_t, Loss>> {
 protected:
  message_type_t side() const { return std::get<0>(GetParam()); }
  Loss loss() const { return std::get<1>(GetParam()); }

  // Takes bytes of the first part of a session away, and looks at the records.
  ::testing::AssertionResult SoundAndRecovers(const Tunnel& tunnel, const LossySession& session,
                                              size_t begin, size_t end) {
    const std::vector<Chunk> chunks = Lose(session.whole, loss(), side(), begin, end);
    for (const Pipeline::Processing processing : kProcessings) {
      Pipeline pipeline(tunnel.conn());
      const std::vector<Record> records = pipeline.Run(chunks, processing);
      ::testing::AssertionResult sound = spdy::ShowsOnlyWhatWasSent(records, tunnel);
      if (!sound) {
        return sound << "\n  with the records made " << Name(processing);
      }
      ::testing::AssertionResult recovers = Recovers(session, records);
      if (!recovers) {
        return recovers << "\n  after the loss, with the records made " << Name(processing);
      }
    }
    return ::testing::AssertionSuccess();
  }
};

// Bytes are lost at every place of a short session. No record shows what was not sent, and the
// records of what follows a frame that the tracer can go on with are exact.
TEST_P(SpdyLossTest, EveryLossInAShortSession) {
  Tunnel tunnel(spdy::PortForwardConnection());
  WriteFirstPart(&tunnel);
  const LossySession session = Finish(side(), &tunnel);
  const size_t size = side() == kClient ? session.client_size : session.server_size;
  for (size_t begin = 0; begin < size; ++begin) {
    for (const size_t lost : {1, 2, 9, 60, 400}) {
      const size_t end = std::min(begin + lost, size);
      ASSERT_TRUE(SoundAndRecovers(tunnel, session, begin, end))
          << Name(side()) << " side lost from " << begin << " to " << end;
    }
  }
}

// The events of whole messages are lost, which is what a tracer loses most often: every run of
// the messages of a side, each of which is one event.
TEST_P(SpdyLossTest, EveryLossOfWholeMessages) {
  Tunnel tunnel(spdy::PortForwardConnection());
  WriteFirstPart(&tunnel);
  const LossySession session = Finish(side(), &tunnel);
  // Where the messages of the side begin among its bytes, and where the last one ends.
  std::vector<size_t> bounds = {0};
  for (size_t i = 0; i < session.second_part; ++i) {
    if (tunnel.sent()[i].type == side()) {
      bounds.push_back(bounds.back() + tunnel.sent()[i].wire.size());
    }
  }
  for (size_t first = 0; first + 1 < bounds.size(); ++first) {
    for (size_t last = first + 1; last < bounds.size(); ++last) {
      ASSERT_TRUE(SoundAndRecovers(tunnel, session, bounds[first], bounds[last]))
          << Name(side()) << " side lost from its message " << first << " to its message "
          << last - 1;
    }
  }
}

// The same for sessions of random frames, each of which is a message, with bytes lost at random
// places.
TEST_P(SpdyLossTest, LossesAtRandomPlacesOfLongSessions) {
  constexpr uint64_t kSeeds = 30;
  constexpr size_t kFrames = 150;
  constexpr size_t kLosses = 25;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    Tunnel tunnel(spdy::PortForwardConnection(), {}, seed);
    for (size_t frame = 0; frame < kFrames; ++frame) {
      WriteRandomFrame(&rng, false, &tunnel);
    }
    const LossySession session = Finish(side(), &tunnel);
    const size_t size = side() == kClient ? session.client_size : session.server_size;
    if (size == 0) {
      continue;
    }
    for (size_t i = 0; i < kLosses; ++i) {
      const size_t begin = rng.Below(size);
      const size_t end = std::min(size, begin + rng.Pick<size_t>({1, 5, 100, 3000, 100000}));
      ASSERT_TRUE(SoundAndRecovers(tunnel, session, begin, end))
          << "seed " << seed << ", " << Name(side()) << " side lost from " << begin << " to "
          << end;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    Losses, SpdyLossTest,
    ::testing::Combine(::testing::ValuesIn(kSides),
                       ::testing::Values(Loss::kNotCaptured, Loss::kMissing)),
    [](const ::testing::TestParamInfo<std::tuple<message_type_t, Loss>>& info) {
      return absl::StrCat(
          Name(std::get<0>(info.param)), "_",
          std::get<1>(info.param) == Loss::kNotCaptured ? "not_captured" : "missing");
    });

// Where a server message begins among the bytes that the server wrote, and how long it is.
std::pair<size_t, size_t> ServerWrite(const Tunnel& tunnel, size_t index) {
  size_t pos = 0;
  for (size_t i = 0; i < index; ++i) {
    if (tunnel.sent()[i].type == kServer) {
      pos += tunnel.sent()[i].wire.size();
    }
  }
  return {pos, tunnel.sent()[index].wire.size()};
}

// The tracer goes on with a message that begins with a control frame. An exchange does not go
// on over the bytes that were lost before that message: what a side sent after them is not the
// continuation of what it sent before them.
TEST_F(SpdyOracleTest, AnExchangeDoesNotGoOnOverLostFrames) {
  for (const Loss loss : {Loss::kNotCaptured, Loss::kMissing}) {
    Tunnel tunnel(spdy::PortForwardConnection());
    tunnel.Open(kClient, 3, PortForwardHeaders("data", 80, 0));
    tunnel.DataOfSize(kServer, 3, 50);
    const size_t lost = tunnel.sent().size();
    tunnel.DataOfSize(kServer, 3, 50);
    tunnel.Ping(kServer, 1);
    tunnel.DataOfSize(kServer, 3, 50);
    tunnel.DataOfSize(kServer, 3, 50, true);

    const auto [pos, size] = ServerWrite(tunnel, lost);
    const std::vector<Chunk> chunks =
        Lose(WholeWrites(tunnel.sent()), loss, kServer, pos, pos + size);
    for (const Pipeline::Processing processing : kProcessings) {
      Pipeline pipeline(tunnel.conn());
      EXPECT_TRUE(spdy::ShowsOnlyWhatWasSent(pipeline.Run(chunks, processing), tunnel))
          << "records made " << Name(processing);
    }
  }
}

// The same without any loss of bytes: the tracer loses track over bytes that are no frame, in a
// message with which it had just found a frame to go on with.
TEST_F(SpdyOracleTest, TrackLostInTheMessageThatItWasFoundIn) {
  Packing packing;
  packing.at_frame_ends = false;
  Tunnel tunnel(spdy::PortForwardConnection(), packing);
  tunnel.Open(kClient, 1, PortForwardHeaders("data", 80, 0));
  tunnel.DataOfSize(kClient, 1, 30);
  tunnel.AddUnreadable(kClient, spdy::ControlFrame(5, 0, spdy::Word(1)));
  tunnel.Flush(kClient);
  // A frame to go on with, data, and bytes that are no frame again, in one message.
  tunnel.Ping(kClient, 1);
  tunnel.DataOfSize(kClient, 1, 30);
  tunnel.AddUnreadable(kClient, spdy::ControlFrame(5, 0, spdy::Word(2)));
  tunnel.Flush(kClient);
  // This is not read.
  tunnel.DataOfSize(kClient, 1, 30);
  tunnel.Flush(kClient);
  tunnel.Ping(kClient, 3);
  tunnel.DataOfSize(kClient, 1, 30);
  tunnel.Flush(kClient);
  tunnel.DataOfSize(kServer, 1, 30, true);
  tunnel.Flush();

  const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
  // What the client sent before, between and after the bytes that are no frames.
  EXPECT_EQ(Count(expected, RecordKind::kData), 3U);
  EXPECT_TRUE(Delivers(tunnel));
  for (const Pipeline::Processing processing : kProcessings) {
    Pipeline pipeline(tunnel.conn());
    EXPECT_TRUE(
        spdy::ShowsOnlyWhatWasSent(pipeline.Run(WholeWrites(tunnel.sent()), processing), tunnel))
        << "records made " << Name(processing);
  }
}

// A message that the tracer gives up, because the next message begins before it ended, held
// bytes of the SPDY connection: what follows it is not the continuation of what was before it.
TEST_F(SpdyOracleTest, AMessageThatIsGivenUp) {
  constexpr size_t kSize = 100;
  constexpr size_t kPlace = 40;
  // Data in which two bytes are what a WebSocket frame of the server begins with: a binary
  // frame that is not the last of its message, with as many bytes as follow in the data.
  std::string data = spdy::StreamBytes(kServer, 3, 50, kSize);
  data[kPlace] = '\x02';
  data[kPlace + 1] = static_cast<char>(kSize - kPlace - 2);

  Tunnel tunnel(spdy::PortForwardConnection());
  tunnel.Open(kClient, 3, PortForwardHeaders("data", 80, 0));
  tunnel.DataOfSize(kServer, 3, 50);
  const size_t given_up = tunnel.sent().size();
  tunnel.Data(kServer, 3, data);
  tunnel.DataOfSize(kServer, 3, 50);
  tunnel.DataOfSize(kServer, 3, 50, true);
  const auto [pos, size] = ServerWrite(tunnel, given_up);

  // The frame of the message does not say that it is the last one of its message.
  std::vector<Chunk> not_ended = WholeWrites(tunnel.sent());
  for (Chunk& chunk : not_ended) {
    if (chunk.type == kServer && chunk.pos == pos) {
      chunk.bytes[0] &= 0x7f;
    }
  }
  // The beginning of the message is lost, and the tracer takes the two bytes in the data for
  // the beginning of a frame, which ends where the message ends.
  const std::vector<Chunk> beginning_lost =
      Drop(WholeWrites(tunnel.sent()), kServer, pos, pos + 12);

  const std::pair<std::string, std::vector<Chunk>> cases[] = {
      {"a message that does not end", not_ended},
      {"a message whose beginning is lost", beginning_lost},
  };
  for (const auto& [name, chunks] : cases) {
    for (const Pipeline::Processing processing : kProcessings) {
      Pipeline pipeline(tunnel.conn());
      EXPECT_TRUE(spdy::ShowsOnlyWhatWasSent(pipeline.Run(chunks, processing), tunnel))
          << name << ", records made " << Name(processing);
    }
  }
}

// The size of each of the three parts in which the data of a frame is sent below.
constexpr size_t kPieceSize = 400;

// Messages that end after the first and after the second part of the data of the first frame of
// the server.
Packing ThreePieces() {
  Packing packing;
  packing.server_cuts = {spdy::kFrameHeaderSize + kPieceSize,
                         spdy::kFrameHeaderSize + 2 * kPieceSize};
  return packing;
}

// Lets the server send the data of one frame in three messages, the last of which begins with
// the given bytes, and more frames after it. Returns the second of the three messages.
size_t WriteDataInThreeMessages(std::string_view third_begins_with, Tunnel* t) {
  std::string data = spdy::StreamBytes(kServer, 3, 0, 3 * kPieceSize);
  data.replace(2 * kPieceSize, third_begins_with.size(), third_begins_with);
  t->Open(kClient, 3, PortForwardHeaders("data", 80, 0));
  t->Open(kClient, 5, PortForwardHeaders("data", 80, 1));
  const size_t first = t->sent().size();
  t->Data(kServer, 3, data);
  CHECK_EQ(t->sent().size(), first + 3);
  for (int i = 0; i < 3; ++i) {
    t->DataOfSize(kServer, 5, 300);
    t->DataOfSize(kServer, 3, 300);
  }
  return first + 1;
}

// Loses the first bytes of the second of the three messages, with which its frame begins: the
// tracer finds the third message without knowing that it is in the middle of a data frame.
// Whether no record shows what was not sent, but for one record of the given kind if there is one,
// and the records are exact again after the frames that the tracer can go on with.
::testing::AssertionResult SoundAfterLosingTheSecondMessage(
    std::string_view third_begins_with,
    const std::function<bool(const Record&)>& is_the_exception = nullptr) {
  constexpr size_t kLost = 3;
  for (const Loss loss : {Loss::kNotCaptured, Loss::kMissing}) {
    Tunnel tunnel(spdy::PortForwardConnection(), ThreePieces());
    const size_t second = WriteDataInThreeMessages(third_begins_with, &tunnel);
    const LossySession session = Finish(kServer, &tunnel);
    const size_t pos = ServerWrite(tunnel, second).first;
    const std::vector<Chunk> chunks = Lose(session.whole, loss, kServer, pos, pos + kLost);
    const std::string_view lost = loss == Loss::kMissing ? "missing" : "not captured";
    for (const Pipeline::Processing processing : kProcessings) {
      Pipeline pipeline(tunnel.conn());
      std::vector<Record> records = pipeline.Run(chunks, processing);
      if (is_the_exception != nullptr) {
        const auto it = std::find_if(records.begin(), records.end(), is_the_exception);
        if (it == records.end()) {
          return ::testing::AssertionFailure() << "the exception is not among the records, with "
                                               << "bytes " << lost;
        }
        records.erase(it);
      }
      ::testing::AssertionResult sound = spdy::ShowsOnlyWhatWasSent(records, tunnel);
      if (!sound) {
        return sound << "\n  with bytes " << lost << ", and the records made " << Name(processing);
      }
      ::testing::AssertionResult recovers = Recovers(session, records);
      if (!recovers) {
        return recovers << "\n  after the loss, with bytes " << lost << ", and the records made "
                        << Name(processing);
      }
    }
  }
  return ::testing::AssertionSuccess();
}

// After lost bytes, the tracer can be in the middle of a data frame without knowing it. The data
// of a stream is anything, and a message with more of it can begin with the bytes that a control
// frame begins with. It is not taken for one if the length that follows them is not one that
// the type has, and the tracer goes on with the next message that begins with a frame.
TEST_F(SpdyOracleTest, DataThatBeginsLikeAControlFrameOfAnotherLengthAfterALoss) {
  constexpr uint32_t kMax = spdy::kMaxControlFrameSize;
  const std::pair<uint16_t, uint32_t> headers[] = {
      {spdy::kPing, 5},
      {spdy::kPing, 8},
      {spdy::kPing, 0x303030},
      {spdy::kRstStream, 12},
      {spdy::kGoAway, 4},
      {spdy::kWindowUpdate, 9},
      {spdy::kSettings, 8},
      {spdy::kSettings, kMax + 4},
      {spdy::kSynStream, 9},
      {spdy::kSynStream, kMax + 1},
      {spdy::kSynReply, kMax + 1},
      {spdy::kHeaders, 3},
      {5, 4},
  };
  for (const auto& [type, length] : headers) {
    EXPECT_TRUE(SoundAfterLosingTheSecondMessage(spdy::ControlHeader(type, 0, length)))
        << "type " << type << " with a length of " << length;
  }
}

// The same with a length that the type has. The data of a stream can be the frames of a SPDY
// connection themselves, as when the forwarded port speaks SPDY. Nothing tells them apart from the
// frames of the tunnel if a message begins with one of them right after a loss. The tracer takes
// them for frames of the tunnel, which is a limit of it: one record shows the frame that was found
// in the data, and all the others show what was sent.
TEST_F(SpdyOracleTest, DataThatIsFramesAfterALossIsTakenForFrames) {
  // A PING frame, and the first words of a data frame that is longer than the message.
  constexpr size_t kSize = kPieceSize + 200;
  EXPECT_TRUE(SoundAfterLosingTheSecondMessage(
      spdy::PingFrame(1) + spdy::DataHeader(77, 0, kSize), [](const Record& record) {
        return record.kind == RecordKind::kData && record.msg.payload_size == 0 &&
               record.output_size == kSize;
      }));
  // The first words of a SYN_STREAM frame that ends in the message.
  EXPECT_TRUE(SoundAfterLosingTheSecondMessage(
      spdy::ControlHeader(spdy::kSynStream, 0, 100), [](const Record& record) {
        return record.kind == RecordKind::kStream && record.msg.type == kServer &&
               record.msg.payload.empty();
      }));
}

//-----------------------------------------------------------------------------
// Frames that no well-behaved peer sends
//-----------------------------------------------------------------------------

// A session in which the client sends the given frames among the frames of streams. If the
// tracer loses track over them, it goes on with the frame that begins a message after them.
void WriteAround(const std::function<void(Tunnel*)>& write, Tunnel* t) {
  t->Open(kClient, 1, PortForwardHeaders("data", 80, 0));
  t->DataOfSize(kClient, 1, 30);
  t->DataOfSize(kServer, 1, 30);
  write(t);
  t->DataOfSize(kClient, 1, 30);
  t->DataOfSize(kServer, 1, 30);
  t->Ping(kClient, 9);
  t->Open(kClient, 3, PortForwardHeaders("data", 80, 1));
  t->DataOfSize(kClient, 3, 20);
  t->DataOfSize(kServer, 3, 20);
  t->DataOfSize(kClient, 1, 10, true);
  t->DataOfSize(kServer, 1, 10, true);
  t->DataOfSize(kClient, 3, 10, true);
  t->DataOfSize(kServer, 3, 10, true);
}

// Whether the tracer makes the records of the model of such a session, with a frame in each
// message and with the frames in messages of some sizes.
::testing::AssertionResult DeliversAround(const std::function<void(Tunnel*)>& write) {
  for (const size_t every : {0, 1, 13, 1000}) {
    Packing packing;
    packing.every = every;
    Tunnel tunnel(spdy::PortForwardConnection(), packing);
    WriteAround(write, &tunnel);
    tunnel.Flush();
    ::testing::AssertionResult delivers = Delivers(tunnel);
    if (!delivers) {
      return delivers << "\n  with messages of " << every;
    }
  }
  return ::testing::AssertionSuccess();
}

// A control frame that is too short for its type, of an unknown type, or of another version is
// no frame: the tracer cannot tell where the next one begins.
TEST_F(SpdyOracleTest, ControlFramesThatAreNoFrames) {
  // The types, and the fewest bytes that a frame of the type has after its first two words.
  const std::pair<uint16_t, size_t> types[] = {
      {spdy::kSynStream, 10}, {spdy::kSynReply, 4}, {spdy::kRstStream, 8}, {spdy::kSettings, 4},
      {spdy::kPing, 4},       {spdy::kGoAway, 8},   {spdy::kHeaders, 4},   {spdy::kWindowUpdate, 8},
  };
  for (const auto& [type, min_size] : types) {
    for (size_t size = 0; size < min_size; ++size) {
      const std::string frame = spdy::ControlFrame(type, 0, std::string(size, '\0'));
      EXPECT_TRUE(DeliversAround([&frame](Tunnel* t) { t->AddUnreadable(kClient, frame); }))
          << "type " << type << " with " << size << " bytes";
    }
  }
  const std::string body(16, '\0');
  for (const int type : {0, 5, 10, 0x100, 0xffff}) {
    const std::string frame = spdy::ControlFrame(type, 0, body);
    EXPECT_TRUE(DeliversAround([&frame](Tunnel* t) { t->AddUnreadable(kClient, frame); }))
        << "type " << type;
  }
  for (const int version : {0, 2, 4, 0x7fff}) {
    const std::string frame = spdy::ControlFrame(spdy::kPing, 0, body, version);
    EXPECT_TRUE(DeliversAround([&frame](Tunnel* t) { t->AddUnreadable(kClient, frame); }))
        << "version " << version;
  }
}

struct FirstFrame {
  uint16_t type = 0;
  // How many bytes follow the first two words of the frame.
  size_t size = 0;
  // Whether the tracer goes on with the frame if it is the first one after lost bytes.
  bool goes_on = false;
};

// A control frame of the given type and size for stream 1, as a frame of the client. What
// follows the id of the stream is zeros.
TunnelFrame FrameOfSize(uint16_t type, size_t size) {
  TunnelFrame::Kind kind = TunnelFrame::Kind::kOther;
  size_t fixed_size = size;
  if (type == spdy::kSynStream) {
    kind = TunnelFrame::Kind::kOpen;
    fixed_size = 10;
  } else if (type == spdy::kSynReply || type == spdy::kHeaders) {
    kind = type == spdy::kSynReply ? TunnelFrame::Kind::kReply : TunnelFrame::Kind::kHeaders;
    fixed_size = sizeof(uint32_t);
  } else if (type == spdy::kRstStream) {
    kind = TunnelFrame::Kind::kReset;
  }
  const std::string body = spdy::Word(1) + std::string(size - sizeof(uint32_t), '\0');
  TunnelFrame frame = FrameOfKind(kClient, kind, 1, spdy::ControlFrame(type, 0, body));
  // Zeros are no headers. Five of them are no zlib stream either: they begin a stored block
  // whose two lengths do not fit each other. With fewer, zlib waits for more bytes.
  constexpr size_t kStoredBlockStart = 5;
  frame.headers_shown = false;
  frame.breaks_headers = size >= fixed_size + kStoredBlockStart;
  return frame;
}

// Lets the client send the frame as the first one of a message: after bytes that are no frame,
// or after frames that the tracer read. With messages that end where the tunnel is told to, the
// frame and the data frame after it are one message. The client sends no headers after the
// frame.
void WriteAsFirstFrame(const TunnelFrame& frame, bool after_loss, Tunnel* t) {
  t->Open(kClient, 1, PortForwardHeaders("data", 80, 0));
  t->DataOfSize(kClient, 1, 30);
  t->Flush(kClient);
  t->DataOfSize(kServer, 1, 30);
  t->Flush(kServer);
  if (after_loss) {
    t->AddUnreadable(kClient, spdy::ControlFrame(5, 0, spdy::Word(1)));
    t->Flush(kClient);
  }
  t->DataOfSize(kClient, 1, 30);
  t->Flush(kClient);
  t->Add(frame);
  t->DataOfSize(kClient, 1, 30);
  t->Flush(kClient);
  t->DataOfSize(kServer, 1, 30);
  t->Flush(kServer);
  t->Ping(kClient, 9);
  t->DataOfSize(kClient, 1, 30);
  t->Flush(kClient);
  t->DataOfSize(kServer, 1, 30, true);
  t->Flush();
}

// After lost bytes, the tracer goes on with a message that begins with a control frame whose
// length is one that the draft gives its type (sections 2.6.3 to 2.6.8), and of which it keeps
// all. The same frame after frames that it read is taken whatever its length is, as long as it
// is not too short for its type.
TEST_F(SpdyOracleTest, TheFirstFrameAfterBytesThatAreNoFrames) {
  constexpr size_t kMax = spdy::kMaxControlFrameSize;
  const FirstFrame frames[] = {
      {spdy::kSynStream, 10, true},
      {spdy::kSynStream, 11, true},
      {spdy::kSynStream, 30, true},
      {spdy::kSynStream, kMax, true},
      {spdy::kSynStream, kMax + 1, false},
      {spdy::kSynReply, 4, true},
      {spdy::kSynReply, 5, true},
      {spdy::kSynReply, kMax, true},
      {spdy::kSynReply, kMax + 1, false},
      {spdy::kRstStream, 8, true},
      {spdy::kRstStream, 9, false},
      {spdy::kRstStream, 12, false},
      {spdy::kRstStream, 16, false},
      {spdy::kSettings, 4, true},
      {spdy::kSettings, 5, false},
      {spdy::kSettings, 8, false},
      {spdy::kSettings, 11, false},
      {spdy::kSettings, 12, true},
      {spdy::kSettings, 13, false},
      {spdy::kSettings, 20, true},
      {spdy::kSettings, kMax - 4, true},
      {spdy::kSettings, kMax, false},
      {spdy::kSettings, kMax + 4, false},
      {spdy::kPing, 4, true},
      {spdy::kPing, 5, false},
      {spdy::kPing, 8, false},
      {spdy::kPing, 12, false},
      {spdy::kGoAway, 8, true},
      {spdy::kGoAway, 9, false},
      {spdy::kGoAway, 12, false},
      {spdy::kGoAway, 16, false},
      {spdy::kHeaders, 4, true},
      {spdy::kHeaders, 5, true},
      {spdy::kHeaders, kMax, true},
      {spdy::kHeaders, kMax + 1, false},
      {spdy::kWindowUpdate, 8, true},
      {spdy::kWindowUpdate, 9, false},
      {spdy::kWindowUpdate, 12, false},
      {spdy::kWindowUpdate, 16, false},
  };
  // What the client sends on its stream right after the frame.
  const std::string after = spdy::StreamBytes(kClient, 1, 60, 30);
  for (const FirstFrame& c : frames) {
    for (const bool after_loss : {true, false}) {
      for (const bool in_one_message : {false, true}) {
        Packing packing;
        packing.at_frame_ends = !in_one_message;
        Tunnel tunnel(spdy::PortForwardConnection(), packing);
        WriteAsFirstFrame(FrameOfSize(c.type, c.size), after_loss, &tunnel);
        const std::string name =
            absl::StrCat("type ", c.type, " with ", c.size, " bytes, ",
                         after_loss ? "after bytes that are no frame" : "after frames",
                         in_one_message ? ", in a message with the frame after it" : "");

        // The data after the frame is read if the tracer goes on with the frame.
        const std::vector<Record> expected = spdy::ExpectedRecords(tunnel, CurrentLimits());
        const bool read =
            std::any_of(expected.begin(), expected.end(), [&after](const Record& record) {
              return record.kind == RecordKind::kData &&
                     (record.msg.payload.find(after) != std::string::npos ||
                      record.output.find(after) != std::string::npos);
            });
        EXPECT_EQ(read, c.goes_on || !after_loss) << name;
        EXPECT_TRUE(Delivers(tunnel)) << name;
      }
    }
  }
}

// A control frame up to a size is kept until it ended. A longer one is passed over: it says
// nothing, and if it carried headers, the headers after it cannot be read.
TEST_F(SpdyOracleTest, ControlFramesAtTheLargestSize) {
  const std::string reset = spdy::Word(1) + spdy::Word(5);
  for (const size_t size : {spdy::kMaxControlFrameSize, spdy::kMaxControlFrameSize + 1}) {
    EXPECT_TRUE(DeliversAround([&](Tunnel* t) {
      t->Add(FrameOfKind(
          kClient, TunnelFrame::Kind::kReset, 1,
          spdy::ControlFrame(spdy::kRstStream, 0, reset + std::string(size - reset.size(), 'x'))));
    })) << "RST_STREAM of "
        << size;
    EXPECT_TRUE(DeliversAround([&](Tunnel* t) {
      t->AddOther(kClient, spdy::ControlFrame(spdy::kSettings, 0, std::string(size, '\0')));
    })) << "SETTINGS of "
        << size;
    EXPECT_TRUE(DeliversAround([&](Tunnel* t) {
      // Bytes that are no headers are where the headers of the frame belong.
      TunnelFrame frame = FrameOfKind(kClient, TunnelFrame::Kind::kOpen, 5,
                                      spdy::SynStreamFrame(5, std::string(size - 10, 'x')));
      frame.breaks_headers = true;
      t->Add(std::move(frame));
    })) << "SYN_STREAM of "
        << size;
  }
}

// Headers are read if they inflate to no more than a size. Headers that inflate to more are not
// inflated to their end, and neither are the headers that the side sends after them.
TEST_F(SpdyOracleTest, HeadersThatInflateToTheLargestSize) {
  constexpr size_t kOtherBytes = 3 * sizeof(uint32_t) + 1;
  for (const size_t size :
       {spdy::kMaxHeadersSize, spdy::kMaxHeadersSize + 1, size_t{16 * 1024 * 1024}}) {
    const spdy::HeaderList headers = {{"a", std::string(size - kOtherBytes, 'v')}};
    EXPECT_TRUE(DeliversAround([&](Tunnel* t) {
      TunnelFrame frame = FrameOfKind(
          kClient, TunnelFrame::Kind::kOpen, 5,
          spdy::SynStreamFrame(5, t->writer(kClient)->Deflate(spdy::HeaderBlock(headers))));
      frame.headers = headers;
      frame.breaks_headers = size > spdy::kMaxHeadersSize;
      t->Add(std::move(frame));
    })) << "headers of "
        << size;
  }
}

struct HeaderBlockCase {
  std::string name;
  // The headers before they are deflated.
  std::string block;
  // Whether the record of the stream shows headers, and which ones.
  bool shown = false;
  spdy::HeaderList headers;
};

// Headers that are not what the draft says: the record of their stream shows them only if all
// of them can be read, and the headers of the streams after it are shown in any case.
TEST_F(SpdyOracleTest, HeadersThatAreNotWellFormed) {
  using spdy::Word;
  const std::string header = Word(4) + "name" + Word(5) + "value";
  const HeaderBlockCase cases[] = {
      {"no bytes", "", false, {}},
      {"no headers", Word(0), true, {}},
      {"more headers than there are", Word(2) + header, false, {}},
      {"as many headers as a number can say", Word(0xffffffff) + header, false, {}},
      {"a name that ends behind the headers", Word(1) + Word(5) + "name", false, {}},
      {"a name of the largest length", Word(1) + Word(0xffffffff) + "name", false, {}},
      {"a value that ends behind the headers",
       Word(1) + Word(4) + "name" + Word(6) + "value",
       false,
       {}},
      {"a value of the largest length",
       Word(1) + Word(4) + "name" + Word(0xffffffff) + "value",
       false,
       {}},
      {"an empty name", Word(1) + Word(0) + Word(5) + "value", true, {{"", "value"}}},
      {"an empty value", Word(1) + Word(4) + "name" + Word(0), true, {{"name", ""}}},
      {"a name that is sent twice",
       spdy::HeaderBlock({{"name", "first"}, {"name", "second"}}),
       true,
       {{"name", "first"}, {"name", "second"}}},
      {"values with a NUL between them",
       spdy::HeaderBlock({{"name", std::string("first\0second", 12)}}),
       true,
       {{"name", std::string("first\0second", 12)}}},
      {"a line break in a value",
       spdy::HeaderBlock({{"name", "a\nother: b"}}),
       true,
       {{"name", "a\nother: b"}}},
  };
  for (const HeaderBlockCase& c : cases) {
    EXPECT_TRUE(DeliversAround([&c](Tunnel* t) {
      TunnelFrame frame =
          FrameOfKind(kClient, TunnelFrame::Kind::kOpen, 5,
                      spdy::SynStreamFrame(5, t->writer(kClient)->Deflate(c.block)));
      frame.headers = c.headers;
      frame.headers_shown = c.shown;
      t->Add(std::move(frame));
    })) << c.name;
  }
}

// Headers that were deflated with another dictionary cannot be inflated, and neither can the
// headers that the side sends after them.
TEST_F(SpdyOracleTest, HeadersOfAnotherDictionary) {
  const std::string block = spdy::HeaderDeflater("another dictionary", 9)
                                .Deflate(spdy::HeaderBlock(PortForwardHeaders("data", 80, 5)));
  EXPECT_TRUE(DeliversAround([&block](Tunnel* t) {
    TunnelFrame frame =
        FrameOfKind(kClient, TunnelFrame::Kind::kOpen, 5, spdy::SynStreamFrame(5, block));
    frame.breaks_headers = true;
    t->Add(std::move(frame));
  }));
}

// Headers of which the end is missing. The tracer has no way to tell. It shows the headers of the
// frame if it has all of them, which it has without the last bytes that zlib wrote, and none
// otherwise. The headers that the side sends after them do not continue the zlib stream that
// the tracer has: what they inflate to is what zlib makes of them, for the tracer as for the
// peer, and nothing is expected of them here. The exchanges are the same as without the cut.
TEST_F(SpdyOracleTest, HeadersCutAtEveryByte) {
  const spdy::HeaderList headers = PortForwardHeaders("data", 80, 5);
  bool whole = false;
  for (size_t size = 0; !whole; ++size) {
    Tunnel tunnel(spdy::PortForwardConnection());
    WriteAround(
        [&](Tunnel* t) {
          const std::string block = t->writer(kClient)->Deflate(spdy::HeaderBlock(headers));
          whole = size >= block.size();
          TunnelFrame frame = FrameOfKind(kClient, TunnelFrame::Kind::kOpen, 5,
                                          spdy::SynStreamFrame(5, block.substr(0, size)));
          frame.headers = headers;
          t->Add(std::move(frame));
        },
        &tunnel);
    if (whole) {
      ASSERT_TRUE(Delivers(tunnel)) << "all " << size << " bytes";
      break;
    }
    const std::vector<Record> exchanges =
        OfKind(spdy::ExpectedRecords(tunnel, CurrentLimits()), RecordKind::kData);
    for (const Pipeline::Processing processing : kProcessings) {
      Pipeline pipeline(tunnel.conn());
      const std::vector<Record> records = pipeline.Run(WholeWrites(tunnel.sent()), processing);
      ASSERT_TRUE(SameRecords(OfKind(records, RecordKind::kData), exchanges)) << "cut at " << size;
      // The stream that was opened before, the one with the cut headers, and the one after it.
      const std::vector<Record> streams = OfKind(records, RecordKind::kStream);
      ASSERT_EQ(streams.size(), 3U) << "cut at " << size;
      EXPECT_EQ(streams[0].msg.payload, spdy::HeaderLines(PortForwardHeaders("data", 80, 0)))
          << "cut at " << size;
      EXPECT_TRUE(streams[1].msg.payload.empty() ||
                  streams[1].msg.payload == spdy::HeaderLines(headers))
          << "cut at " << size << ": " << Describe(streams[1]);
    }
  }
}

// Random bytes in the binary messages of both sides. Whatever frames the tracer finds in them,
// it finds no more data than the sides sent.
TEST_F(SpdyOracleTest, RandomBytes) {
  constexpr uint64_t kSeeds = 300;
  constexpr size_t kMessages = 30;
  Connection conn = spdy::PortForwardConnection();
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    Session session(conn, seed);
    size_t client_size = 0;
    size_t server_size = 0;
    for (size_t i = 0; i < kMessages; ++i) {
      const message_type_t side = rng.OneIn(2) ? kClient : kServer;
      std::string bytes = rng.Bytes(rng.Below(600));
      // Some messages begin with a frame that the tracer reads, so that it reads on.
      if (rng.OneIn(3)) {
        bytes = spdy::PingFrame(1) + bytes;
      }
      (side == kClient ? client_size : server_size) += bytes.size();
      session.Send(side, kOpBinary, bytes);
    }
    for (const Pipeline::Processing processing : kProcessings) {
      Pipeline pipeline(conn);
      size_t client_found = 0;
      size_t server_found = 0;
      for (const Record& record : pipeline.Run(WholeWrites(session.sent()), processing)) {
        ASSERT_NE(record.kind, RecordKind::kFrame) << "seed " << seed;
        ASSERT_LE(record.msg.payload.size(), record.msg.payload_size) << "seed " << seed;
        ASSERT_LE(record.output.size(), record.output_size) << "seed " << seed;
        if (record.kind == RecordKind::kData) {
          client_found += record.msg.payload_size;
          server_found += record.output_size;
        }
      }
      ASSERT_LE(client_found, client_size) << "seed " << seed;
      ASSERT_LE(server_found, server_size) << "seed " << seed;
    }
  }
}

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
