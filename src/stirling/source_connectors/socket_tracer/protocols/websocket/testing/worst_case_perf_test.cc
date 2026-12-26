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

#include <chrono>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http/credentials.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Measures what the bytes cost that cost the most: a peer that wants to keep the tracer busy
// sends them, and some of them are sent by chance. The numbers are logged, and nothing is expected
// of them but that the work was done.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr int kRuns = 3;
// As much as a stream holds between two iterations.
constexpr size_t kStreamSize = 1024 * 1024;

void Measure(std::string_view name, size_t bytes, const std::function<std::string()>& work) {
  for (int run = 0; run < kRuns; ++run) {
    const auto start = std::chrono::steady_clock::now();
    const std::string result = work();
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    LOG(INFO) << absl::Substitute("$0, run $1: $2 ms, $3 ns per byte, $4", name, run, 1e3 * seconds,
                                  1e9 * seconds / bytes, result);
  }
}

std::string Repeat(std::string_view unit, size_t size) {
  std::string bytes;
  bytes.reserve(size + unit.size());
  while (bytes.size() < size) {
    bytes.append(unit);
  }
  bytes.resize(size);
  return bytes;
}

// Looks for a frame in bytes that hold none, as a tracer does that lost its place in them. The
// first of the bytes read as the header of a frame that is as long as the stream can hold, so that
// the tracer keeps all of them until the next iteration, and then looks at all of them again.
void MeasureSearch(std::string_view name, message_type_t type, std::string_view bytes) {
  Measure(absl::StrCat("search, ", name), bytes.size(), [&] {
    StateWrapper state;
    HandleStreamGap(type, &state, /*size=*/0);
    std::string_view buf = bytes;
    Frame frame;
    const ParseState parsed = ParseFrame(type, &buf, &frame, &state);
    EXPECT_NE(parsed, ParseState::kSuccess);
    return absl::StrCat(bytes.size() - buf.size(), " bytes passed");
  });
}

TEST(WorstCasePerfTest, SearchForAFrame) {
  // A binary frame with one byte less than 1 MiB of payload, which is never whole here.
  const std::string long_response("\x82\x7f\x00\x00\x00\x00\x00\x0f\xff\xff", 10);
  const std::string long_request =
      std::string("\x82\xff\x00\x00\x00\x00\x00\x0f\xff\xff", 10) + "\x01\x02\x03\x04";
  Rng rng(1);
  const size_t size = kStreamSize - 100;
  const std::string random = rng.Bytes(size);
  const std::string text = rng.Text(size);

  MeasureSearch("random bytes of a client", message_type_t::kRequest, long_request + random);
  MeasureSearch("random bytes of a server", message_type_t::kResponse, long_response + random);
  MeasureSearch("text of a server", message_type_t::kResponse, long_response + text);
  MeasureSearch("zeros of a server", message_type_t::kResponse,
                long_response + std::string(size, '\0'));
  // Every fourth place reads as a header that the same header follows, again and again.
  MeasureSearch("zeros of a client with an unlucky key", message_type_t::kRequest,
                long_request + Repeat("\x82\x82\x37\xfa", size));
  // Every other place starts a message that frames without an end continue.
  MeasureSearch("empty frames of a server", message_type_t::kResponse,
                long_response + Repeat(std::string("\x01\x02\x00\x00\x00\x02", 6), size));
}

// The same bytes in events of a few bytes each: what the first bytes are is not known until the
// last ones arrive, and the tracer looks for a frame each time.
TEST(WorstCasePerfTest, SearchForAFrameInManyIterations) {
  constexpr size_t kEventSize = 1000;
  constexpr message_type_t kType = message_type_t::kResponse;
  const std::string long_response("\x82\x7f\x00\x00\x00\x00\x00\x0f\xff\xff", 10);
  Rng rng(1);
  const std::string bytes = long_response + rng.Bytes(kStreamSize - 100);
  Measure("search, random bytes of a server in many iterations", bytes.size(), [&] {
    StateWrapper state;
    HandleStreamGap(kType, &state, /*size=*/0);
    size_t begin = 0;
    for (size_t end = kEventSize; end < bytes.size(); end += kEventSize) {
      std::string_view buf = std::string_view(bytes).substr(begin, end - begin);
      Frame frame;
      EXPECT_NE(ParseFrame(kType, &buf, &frame, &state), ParseState::kSuccess);
      begin = end - buf.size();
    }
    return absl::StrCat(begin, " bytes passed");
  });
}

// Gives the tracer what a side sent in events as large as they get.
std::string Trace(const Connection& conn, message_type_t type, std::string_view bytes) {
  constexpr size_t kEventSize = 30720;
  Pipeline pipeline(conn);
  for (size_t pos = 0; pos < bytes.size(); pos += kEventSize) {
    Chunk chunk;
    chunk.type = type;
    chunk.timestamp_ns = pos + 1;
    chunk.pos = pos;
    chunk.bytes = std::string(bytes.substr(pos, kEventSize));
    pipeline.Add(chunk);
  }
  size_t records = 0;
  size_t payload = 0;
  std::vector<Record> all = pipeline.Process();
  for (Record& record : pipeline.Close()) {
    all.push_back(std::move(record));
  }
  for (const Record& record : all) {
    ++records;
    payload += record.msg.payload.size() + record.output.size();
  }
  return absl::StrCat(records, " records with ", payload, " bytes of payload");
}

void MeasureTrace(std::string_view name, const Connection& conn, std::string_view bytes) {
  for (const bool reconstruct : {false, true}) {
    PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, reconstruct);
    Measure(absl::StrCat(name, reconstruct ? ", reconstructed" : ", as frames"), bytes.size(),
            [&] { return Trace(conn, message_type_t::kResponse, bytes); });
  }
}

std::string ServerFrame(uint8_t opcode, std::string payload, bool fin = true, uint8_t rsv = 0) {
  WireFrame frame;
  frame.fin = fin;
  frame.rsv = rsv;
  frame.opcode = opcode;
  frame.payload = std::move(payload);
  return Encode(frame);
}

TEST(WorstCasePerfTest, SmallestMessages) {
  MeasureTrace("messages without a payload", Connection(),
               Repeat(ServerFrame(kOpText, ""), kStreamSize));
  MeasureTrace("pings of one byte", Connection(), Repeat(ServerFrame(kOpPing, "p"), kStreamSize));
}

TEST(WorstCasePerfTest, SmallestFramesOfOneMessage) {
  std::string bytes = ServerFrame(kOpBinary, "x", /*fin=*/false);
  bytes += Repeat(ServerFrame(kOpContinuation, "x", /*fin=*/false), kStreamSize / 3 * 3);
  bytes += ServerFrame(kOpContinuation, "x");
  MeasureTrace("a message in frames of one byte", Connection(), bytes);
}

TEST(WorstCasePerfTest, MessagesThatInflateToMuchMore) {
  Connection conn;
  conn.extensions = "permessage-deflate; server_no_context_takeover";
  // Zeros deflate to about a thousandth.
  for (const size_t inflated : {size_t{1} << 20, size_t{16} << 20, size_t{65} << 20}) {
    Deflater::Options options;
    options.context_takeover = false;
    Deflater deflater(options);
    const std::string message =
        ServerFrame(kOpBinary, deflater.Deflate(std::string(inflated, '\0')), true, kRsv1);
    std::string bytes;
    while (bytes.size() + message.size() <= kStreamSize) {
      bytes += message;
    }
    MeasureTrace(
        absl::Substitute("messages of $0 bytes that inflate to $1", message.size(), inflated), conn,
        bytes);
  }
}

// The messages that are shown are searched for credentials first, up to the limit of what is kept
// of a message.
TEST(WorstCasePerfTest, SearchForCredentials) {
  const size_t size = FLAGS_websocket_reconstruction_limit_bytes;
  Rng rng(1);
  const auto measure = [](std::string_view name, const std::string& message) {
    Measure(absl::StrCat("credentials, ", name), message.size(), [&] {
      return absl::StrCat(http::RedactCredentialBody(message).size(), " bytes shown");
    });
  };
  measure("random bytes", rng.Bytes(size));
  measure("JSON without any", "[" + Repeat(R"({"name":"value","count":12},)", size));
  measure("JSON with nothing but secrets", "{" + Repeat(R"("token":"x",)", size));
  measure("names of secrets without a value", "\"" + Repeat("token ", size));
  measure("names of secrets and spaces", "\"" + Repeat("token" + std::string(1000, ' '), size));
  measure("a secret that does not end", R"({"token":")" + rng.Text(size));
  measure("a form with nothing but secrets", Repeat("token=x&", size));
}

TEST(WorstCasePerfTest, JsonThatIsNestedDeeply) {
  const size_t depth = kStreamSize / 4;
  const std::string json = absl::StrCat(R"({"id":1,"method":"m","params":)",
                                        std::string(depth, '['), std::string(depth, ']'), "}");
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, kStreamSize);
  MeasureTrace("json that is nested deeply", Connection(), ServerFrame(kOpText, json));
}

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
