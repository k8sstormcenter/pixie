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

#include <zlib.h>

#include <chrono>
#include <deque>
#include <string>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/common/event_parser.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_test_utils.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/stitcher.h"

// Measures what it costs to turn the bytes of a WebSocket connection into records, with and
// without the reconstruction of messages. The numbers are logged, and nothing is expected of them.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

// How often the tracer takes bytes of a connection in a run, how many exchanges it takes each
// time, how large what a side sends in an exchange is, and how many runs there are.
constexpr size_t kRounds = 256;
constexpr size_t kExchangesPerRound = 64;
constexpr size_t kExchanges = kRounds * kExchangesPerRound;
constexpr size_t kPayloadSize = 1024;
constexpr int kRuns = 3;

constexpr uint8_t kTextOpcode = 0x1;
constexpr uint8_t kBinaryOpcode = 0x2;

// A frame that is a message of its own, the way a client or a server sends it.
std::string WireFrame(uint8_t opcode, bool compressed, bool client, std::string_view payload) {
  constexpr std::string_view kMaskingKey("\x37\xfa\x21\x3d", 4);
  constexpr uint8_t kFin = 0x80;
  constexpr uint8_t kRsv1 = 0x40;
  const uint8_t mask = client ? 0x80 : 0;

  std::string frame;
  frame.push_back(static_cast<char>(kFin | (compressed ? kRsv1 : 0) | opcode));
  if (payload.size() < 126) {
    frame.push_back(static_cast<char>(mask | payload.size()));
  } else {
    // Payloads are shorter than 64 KiB here.
    frame.push_back(static_cast<char>(mask | 126));
    frame.push_back(static_cast<char>(payload.size() >> 8));
    frame.push_back(static_cast<char>(payload.size() & 0xff));
  }
  if (!client) {
    return frame.append(payload);
  }
  frame.append(kMaskingKey);
  for (size_t i = 0; i < payload.size(); ++i) {
    frame.push_back(static_cast<char>(payload[i] ^ kMaskingKey[i % kMaskingKey.size()]));
  }
  return frame;
}

// Deflates the messages of one side the way permessage-deflate does with context takeover
// (RFC 7692, section 7.2.1).
class MessageDeflater {
 public:
  MessageDeflater() {
    CHECK_EQ(
        deflateInit2(&zs_, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY),
        Z_OK);
  }

  ~MessageDeflater() { deflateEnd(&zs_); }

  std::string Deflate(std::string_view in) {
    zs_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs_.avail_in = in.size();

    std::string out;
    char block[4096];
    do {
      zs_.next_out = reinterpret_cast<Bytef*>(block);
      zs_.avail_out = sizeof(block);
      deflate(&zs_, Z_SYNC_FLUSH);
      out.append(block, sizeof(block) - zs_.avail_out);
    } while (zs_.avail_out == 0);
    // The four bytes that the flush ends with are not sent.
    out.resize(out.size() - 4);
    return out;
  }

 private:
  z_stream zs_ = {};
};

// Text of the given size that differs from one exchange to the next, and that deflates to less.
std::string Filler(size_t exchange, size_t size) {
  std::string text;
  for (size_t i = 0; text.size() < size; ++i) {
    text += absl::Substitute("item-$0 ", (exchange * 7919 + i * 31) % 1000);
  }
  text.resize(size);
  return text;
}

// What the two sides of a connection send, in the pieces in which the tracer takes it.
struct Traffic {
  std::vector<std::string> client_rounds = std::vector<std::string>(kRounds);
  std::vector<std::string> server_rounds = std::vector<std::string>(kRounds);
  // How many frames a side sends in an exchange.
  size_t frames_per_exchange = 1;
  size_t bytes = 0;
};

// Requests and their responses, as a protocol sends them that pairs the two by an id.
Traffic JsonTraffic(bool compressed) {
  Traffic traffic;
  MessageDeflater client_deflater;
  MessageDeflater server_deflater;
  for (size_t i = 0; i < kExchanges; ++i) {
    const std::string filler = Filler(i, kPayloadSize);
    std::string request = absl::Substitute(
        R"({"id":$0,"method":"Runtime.evaluate","params":{"expression":"$1"}})", i, filler);
    std::string response =
        absl::Substitute(R"({"id":$0,"result":{"type":"string","value":"$1"}})", i, filler);
    if (compressed) {
      request = client_deflater.Deflate(request);
      response = server_deflater.Deflate(response);
    }
    const size_t round = i / kExchangesPerRound;
    traffic.client_rounds[round] += WireFrame(kTextOpcode, compressed, true, request);
    traffic.server_rounds[round] += WireFrame(kTextOpcode, compressed, false, response);
  }
  return traffic;
}

// Bytes that go back and forth on a stream of a SPDY connection, with each frame of the stream in
// three messages: the id of the stream, the flags and the size, and the bytes.
Traffic SpdyTraffic() {
  constexpr uint32_t kStreamId = 3;
  Traffic traffic;
  traffic.frames_per_exchange = 3;
  for (size_t i = 0; i < kExchanges; ++i) {
    const std::string data = Filler(i, kPayloadSize);
    const size_t round = i / kExchangesPerRound;
    for (bool client : {true, false}) {
      std::string* bytes = client ? &traffic.client_rounds[round] : &traffic.server_rounds[round];
      *bytes += WireFrame(kBinaryOpcode, false, client, testing::SpdyWord(kStreamId));
      *bytes += WireFrame(kBinaryOpcode, false, client,
                          testing::SpdyWord(static_cast<uint32_t>(data.size())));
      *bytes += WireFrame(kBinaryOpcode, false, client, data);
    }
  }
  return traffic;
}

size_t Bytes(const Traffic& traffic) {
  size_t bytes = 0;
  for (size_t i = 0; i < kRounds; ++i) {
    bytes += traffic.client_rounds[i].size() + traffic.server_rounds[i].size();
  }
  return bytes;
}

// Gives the frames of a side the times at which its exchanges take place: the client sends at
// even times, and the server answers at odd ones.
void SetTimes(std::deque<Frame>* frames, size_t frames_per_exchange, bool client, size_t* count) {
  for (Frame& frame : *frames) {
    frame.timestamp_ns = 2 * (*count / frames_per_exchange) + (client ? 0 : 1);
    ++*count;
  }
}

struct Result {
  size_t records = 0;
  double seconds = 0;
};

Result Run(const Traffic& traffic, StateWrapper state) {
  absl::flat_hash_map<stream_id_t, std::deque<Frame>> requests;
  absl::flat_hash_map<stream_id_t, std::deque<Frame>> responses;
  size_t request_count = 0;
  size_t response_count = 0;
  Result result;

  const auto start = std::chrono::steady_clock::now();
  for (size_t i = 0; i < kRounds; ++i) {
    ParseFramesLoop(message_type_t::kRequest, traffic.client_rounds[i], &requests, &state);
    ParseFramesLoop(message_type_t::kResponse, traffic.server_rounds[i], &responses, &state);
    SetTimes(&requests[0], traffic.frames_per_exchange, true, &request_count);
    SetTimes(&responses[0], traffic.frames_per_exchange, false, &response_count);
    result.records += StitchFrames<Record>(&requests[0], &responses[0], &state).records.size();
  }
  // What waits for more becomes a record after the connection closed.
  state.global.conn_closed = true;
  for (int i = 0; i < 2; ++i) {
    result.records += StitchFrames<Record>(&requests[0], &responses[0], &state).records.size();
  }
  result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  return result;
}

void Measure(std::string_view name, const Traffic& traffic, const StateWrapper& state,
             bool reconstruct, size_t want_records) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, reconstruct);
  const size_t bytes = Bytes(traffic);
  for (int run = 0; run < kRuns; ++run) {
    const Result result = Run(traffic, state);
    EXPECT_EQ(result.records, want_records);
    LOG(INFO) << absl::Substitute(
        "$0, reconstruct=$1, run $2: $3 ns per exchange, $4 MiB/s, $5 records", name, reconstruct,
        run, 1e9 * result.seconds / kExchanges, bytes / result.seconds / (1024 * 1024),
        result.records);
  }
}

}  // namespace

TEST(ReconstructionPerfTest, JsonCalls) {
  const Traffic traffic = JsonTraffic(false);
  const StateWrapper state;

  Measure("json", traffic, state, false, 2 * kExchanges);
  Measure("json", traffic, state, true, kExchanges);
}

TEST(ReconstructionPerfTest, CompressedJsonCalls) {
  const Traffic traffic = JsonTraffic(true);
  StateWrapper state;
  state.global.extensions = "permessage-deflate";

  Measure("deflated json", traffic, state, false, 2 * kExchanges);
  Measure("deflated json", traffic, state, true, kExchanges);
}

TEST(ReconstructionPerfTest, SpdyStream) {
  const Traffic traffic = SpdyTraffic();
  StateWrapper state;
  state.global.subprotocol = "SPDY/3.1+portforward.k8s.io";

  Measure("spdy", traffic, state, false, 2 * 3 * kExchanges);
  Measure("spdy", traffic, state, true, kExchanges);
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
