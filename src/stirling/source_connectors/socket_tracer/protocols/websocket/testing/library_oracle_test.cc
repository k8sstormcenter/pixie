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
#include <filesystem>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/strings/escaping.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_split.h>

#include "src/common/base/file.h"
#include "src/common/exec/exec.h"
#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/tracked_connection.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Compares what the tracer makes of connections with what their two sides sent, where the bytes
// were written by libraries that others wrote: github.com/gorilla/websocket and
// github.com/moby/spdystream. What the other suites take from the RFCs, these take from use.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr char kRecorder[] =
    "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/recorder/recorder_/"
    "recorder";
constexpr int kSessions = 40;

// A connection that the recorder recorded.
struct RecordedSession {
  Connection conn;
  // What the two sides wrote, from the first byte of the HTTP request on.
  std::vector<Chunk> writes;
  std::vector<Sent> messages;
  // The headers of the streams that were opened, and what went back and forth on them.
  std::vector<std::string> streams;
  std::vector<std::pair<std::string, std::string>> exchanges;
};

message_type_t Side(std::string_view name) {
  return name == "client" ? message_type_t::kRequest : message_type_t::kResponse;
}

void AddLine(std::string_view line, RecordedSession* session) {
  const std::vector<std::string_view> fields = absl::StrSplit(line, ' ');
  const auto text = [&](size_t i) { return absl::HexStringToBytes(fields[i]); };
  if (fields[0] == "write") {
    Chunk chunk;
    chunk.type = Side(fields[1]);
    chunk.timestamp_ns = session->writes.size() + 1;
    chunk.pos = StreamSize(session->writes, chunk.type);
    chunk.bytes = text(2);
    session->writes.push_back(std::move(chunk));
  } else if (fields[0] == "open") {
    session->conn.path = text(1);
    session->conn.subprotocol = text(2);
    session->conn.extensions = text(3);
  } else if (fields[0] == "message") {
    Sent sent;
    sent.type = Side(fields[1]);
    int opcode = 0;
    ASSERT_TRUE(absl::SimpleAtoi(fields[2], &opcode));
    sent.opcode = static_cast<uint8_t>(opcode);
    sent.compressed = fields[3] == "1";
    sent.payload = text(4);
    session->messages.push_back(std::move(sent));
  } else if (fields[0] == "stream") {
    session->streams.push_back(text(1));
  } else if (fields[0] == "exchange") {
    session->exchanges.emplace_back(text(1), text(2));
  } else {
    FAIL() << "unknown line: " << fields[0];
  }
}

// Has the recorder record sessions.
void RecordSessions(int seed, bool tunnel, std::vector<RecordedSession>* sessions) {
  const std::filesystem::path binary = ::px::testing::BazelRunfilePath(kRecorder);
  const std::filesystem::path output =
      std::filesystem::path(::testing::TempDir()) / absl::StrCat("sessions_", seed, tunnel);
  ASSERT_OK(px::Exec(absl::StrCat(binary.string(), " --seed=", seed, " --sessions=", kSessions,
                                  tunnel ? " --tunnel" : "", " --output=", output.string())));
  ASSERT_OK_AND_ASSIGN(const std::string content, px::ReadFileToString(output));

  RecordedSession session;
  for (const std::string_view line : absl::StrSplit(content, '\n', absl::SkipEmpty())) {
    if (line == "end") {
      // A session is recorded from its beginning on.
      ASSERT_FALSE(session.writes.empty());
      ASSERT_EQ(session.writes[0].type, message_type_t::kRequest);
      ASSERT_TRUE(absl::StartsWith(session.writes[0].bytes, "GET "));
      sessions->push_back(std::move(session));
      session = RecordedSession();
      continue;
    }
    ASSERT_NO_FATAL_FAILURE(AddLine(line, &session));
  }
  ASSERT_EQ(sessions->size(), static_cast<size_t>(kSessions));
}

// The libraries do not say in how many frames, nor in how many bytes, they send a message.
std::vector<Record> WithoutFraming(std::vector<Record> records) {
  records = WithoutTimestamps(std::move(records));
  for (Record& record : records) {
    record.msg.fragments = 0;
    if (record.msg.removed) {
      record.msg.payload_size = 0;
    }
  }
  return records;
}

class LibraryOracleTest : public ::testing::TestWithParam<std::tuple<int, bool, endpoint_role_t>> {
 protected:
  void SetUp() override { FLAGS_stirling_websocket_reconstruct_messages = std::get<1>(GetParam()); }
  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }

  int seed() const { return 1000 * std::get<0>(GetParam()); }
  endpoint_role_t role() const { return std::get<2>(GetParam()); }

  // The ways in which the bytes of a session reach the tracer.
  static std::vector<std::vector<Chunk>> Deliveries(const RecordedSession& session, Rng* rng) {
    return {
        session.writes,
        Join(session.writes, 30720),
        CutEvery(session.writes, 1448),
        CutAtRandom(Join(session.writes, 30720), rng->Between(20, 20000), rng),
    };
  }

  void Trace(const std::vector<Chunk>& chunks, Rng* rng, std::vector<Record>* records) {
    TrackedConnection connection(role());
    *records = connection.Run(chunks, rng->Between(1, 10), rng);
    EXPECT_EQ(connection.http_records(), 1U);
    EXPECT_TRUE(connection.upgraded());
    EXPECT_FALSE(connection.disabled());
    EXPECT_EQ(connection.invalid_frames(), 0);
  }
};

TEST_P(LibraryOracleTest, Messages) {
  std::vector<RecordedSession> sessions;
  ASSERT_NO_FATAL_FAILURE(RecordSessions(seed(), /*tunnel=*/false, &sessions));

  Rng rng(seed());
  size_t messages = 0;
  size_t compressed = 0;
  for (size_t i = 0; i < sessions.size(); ++i) {
    const RecordedSession& session = sessions[i];
    const std::vector<Record> expected =
        WithoutFraming(FrameRecords(session.messages, session.conn, CurrentLimits()));
    for (const std::vector<Chunk>& chunks : Deliveries(session, &rng)) {
      std::vector<Record> records;
      Trace(chunks, &rng, &records);
      ASSERT_TRUE(SameRecordsBesideControlFrames(WithoutFraming(std::move(records)), expected))
          << "session " << i << " of seed " << seed();
    }
    messages += session.messages.size();
    compressed += std::count_if(session.messages.begin(), session.messages.end(),
                                [](const Sent& sent) { return sent.compressed; });
  }
  // The recorder sent what this is about.
  EXPECT_GT(messages, 10U * kSessions);
  EXPECT_GT(compressed, 2U * kSessions);
}

TEST_P(LibraryOracleTest, Tunnels) {
  if (!FLAGS_stirling_websocket_reconstruct_messages) {
    GTEST_SKIP() << "The streams are only followed if messages are reconstructed.";
  }
  std::vector<RecordedSession> sessions;
  ASSERT_NO_FATAL_FAILURE(RecordSessions(seed(), /*tunnel=*/true, &sessions));

  Rng rng(seed());
  for (size_t i = 0; i < sessions.size(); ++i) {
    const RecordedSession& session = sessions[i];
    for (const std::vector<Chunk>& chunks : Deliveries(session, &rng)) {
      std::vector<Record> records;
      Trace(chunks, &rng, &records);
      // An exchange becomes a record when it is over, which one on another stream can be sooner.
      std::stable_sort(records.begin(), records.end(), [](const Record& a, const Record& b) {
        return a.msg.timestamp_ns < b.msg.timestamp_ns;
      });

      std::vector<std::string> streams;
      std::vector<std::pair<std::string, std::string>> exchanges;
      for (Record& record : records) {
        ASSERT_EQ(record.req_path, session.conn.path);
        if (record.kind == RecordKind::kStream) {
          streams.push_back(std::move(record.msg.payload));
        } else if (record.kind == RecordKind::kData) {
          EXPECT_EQ(record.msg.payload_size, record.msg.payload.size());
          EXPECT_EQ(record.output_size, record.output.size());
          exchanges.emplace_back(std::move(record.msg.payload), std::move(record.output));
        }
      }
      ASSERT_EQ(streams, session.streams) << "session " << i << " of seed " << seed();
      ASSERT_EQ(exchanges.size(), session.exchanges.size())
          << "session " << i << " of seed " << seed();
      for (size_t j = 0; j < exchanges.size(); ++j) {
        ASSERT_TRUE(exchanges[j] == session.exchanges[j])
            << "exchange " << j << " of session " << i << " of seed " << seed();
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Seeds, LibraryOracleTest,
                         ::testing::Combine(::testing::Range(1, 5), ::testing::Bool(),
                                            ::testing::Values(kRoleClient, kRoleServer)));

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
