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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <string>
#include <thread>
#include <vector>

#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/testing/container_images/go_websocket_client_container.h"
#include "src/stirling/source_connectors/socket_tracer/testing/container_images/go_websocket_server_container.h"
#include "src/stirling/source_connectors/socket_tracer/testing/socket_trace_bpf_test_fixture.h"
#include "src/stirling/testing/common.h"

namespace px {
namespace stirling {

using ::px::stirling::testing::FindRecordIdxMatchesPID;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::IsSupersetOf;
using ::testing::SizeIs;

class WebSocketTraceTest
    : public testing::SocketTraceBPFTestFixture</* TClientSideTracing */ false> {
 protected:
  WebSocketTraceTest() {
    FLAGS_stirling_enable_websocket_tracing = TraceMode::On;
    PX_CHECK_OK(server_.Run(std::chrono::seconds{60}, {}));
  }

  ~WebSocketTraceTest() override { FLAGS_stirling_enable_websocket_tracing = TraceMode::Off; }

  // Traces the server while the client talks to it in the given mode.
  void TraceClient(std::string_view mode) {
    StartTransferDataThread();
    PX_CHECK_OK(client_.Run(std::chrono::seconds{10},
                            {absl::Substitute("--network=container:$0", server_.container_name())},
                            {"--iters=2", absl::Substitute("--mode=$0", mode)}));
    client_.Wait();
    std::this_thread::sleep_for(5 * kTransferDataPeriod);
    StopTransferDataThread();
  }

  ::px::stirling::testing::GoWebSocketServerContainer server_;
  ::px::stirling::testing::GoWebSocketClientContainer client_;
};

std::string Row(const types::ColumnWrapperRecordBatch& records, size_t i) {
  return absl::Substitute("encrypted=$0 direction=$1 opcode=$2 payload=$3",
                          records[kWebSocketEncryptedIdx]->Get<types::BoolValue>(i).val,
                          records[kWebSocketDirectionIdx]->Get<types::Int64Value>(i).val,
                          records[kWebSocketOpcodeIdx]->Get<types::Int64Value>(i).val,
                          records[kWebSocketPayloadIdx]->Get<types::StringValue>(i));
}

// What a row says about a message, or about what was decoded from messages.
std::string DecodedRow(const types::ColumnWrapperRecordBatch& records, size_t i) {
  return absl::Substitute("kind=$0 direction=$1 compressed=$2 payload=$3 output=$4",
                          records[kWebSocketKindIdx]->Get<types::StringValue>(i),
                          records[kWebSocketDirectionIdx]->Get<types::Int64Value>(i).val,
                          records[kWebSocketCompressedIdx]->Get<types::BoolValue>(i).val,
                          records[kWebSocketPayloadIdx]->Get<types::StringValue>(i),
                          records[kWebSocketOutputIdx]->Get<types::StringValue>(i));
}

std::vector<std::string> DecodedRows(const types::ColumnWrapperRecordBatch& records, int pid) {
  std::vector<std::string> rows;
  for (size_t i : FindRecordIdxMatchesPID(records, kWebSocketUPIDIdx, pid)) {
    rows.push_back(DecodedRow(records, i));
  }
  return rows;
}

class WebSocketEchoTest : public WebSocketTraceTest, public ::testing::WithParamInterface<bool> {};

// Messages of one frame are the same rows, whether messages are reconstructed or not.
TEST_P(WebSocketEchoTest, PlainAndTLSSessions) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, GetParam());
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_pid, server_.process_pid());

  TraceClient("echo");

  std::vector<TaggedRecordBatch> http_tablets = ConsumeRecords(SocketTraceConnector::kHTTPTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& http_batch, http_tablets);
  std::vector<std::string> upgrades;
  for (size_t i : FindRecordIdxMatchesPID(http_batch, kHTTPUPIDIdx, server_.process_pid())) {
    upgrades.push_back(
        absl::Substitute("$0 $1", http_batch[kHTTPReqPathIdx]->Get<types::StringValue>(i),
                         http_batch[kHTTPRespStatusIdx]->Get<types::Int64Value>(i).val));
  }
  ASSERT_THAT(upgrades, ElementsAre("/echo 101", "/echo 101"));

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kWebSocketTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& record_batch, tablets);

  const std::vector<size_t> indices =
      FindRecordIdxMatchesPID(record_batch, kWebSocketUPIDIdx, server_.process_pid());
  std::vector<std::string> rows;
  std::vector<std::string> subprotocols;
  std::vector<std::string> req_paths;
  for (size_t i : indices) {
    rows.push_back(Row(record_batch, i));
    subprotocols.push_back(record_batch[kWebSocketSubprotocolIdx]->Get<types::StringValue>(i));
    req_paths.push_back(record_batch[kWebSocketReqPathIdx]->Get<types::StringValue>(i));
  }

  std::vector<std::string> expected;
  for (bool encrypted : {false, true}) {
    for (std::string_view payload : {"hello-0", "hello-1"}) {
      expected.push_back(
          absl::Substitute("encrypted=$0 direction=1 opcode=1 payload=$1", encrypted, payload));
      expected.push_back(
          absl::Substitute("encrypted=$0 direction=2 opcode=1 payload=$1", encrypted, payload));
    }
    expected.push_back(
        absl::Substitute("encrypted=$0 direction=1 opcode=2 payload=\\x01\\x02hi", encrypted));
  }
  EXPECT_THAT(rows, IsSupersetOf(expected));
  EXPECT_THAT(subprotocols, Each(std::string("echo.pixie")));
  EXPECT_THAT(req_paths, Each(std::string("/echo")));
}

INSTANTIATE_TEST_SUITE_P(Reconstruct, WebSocketEchoTest, ::testing::Bool());

TEST_F(WebSocketTraceTest, CompressedMessagesAreRemovedByDefault) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_pid, server_.process_pid());

  TraceClient("deflate");

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kWebSocketTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& record_batch, tablets);
  EXPECT_THAT(DecodedRows(record_batch, server_.process_pid()),
              IsSupersetOf({
                  "kind=frame direction=1 compressed=true payload=<removed: compressed> output=",
                  "kind=frame direction=2 compressed=true payload=<removed: compressed> output=",
              }));
}

TEST_F(WebSocketTraceTest, CompressedMessagesAreInflatedWhenReconstructed) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_pid, server_.process_pid());

  TraceClient("deflate");

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kWebSocketTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& record_batch, tablets);
  EXPECT_THAT(DecodedRows(record_batch, server_.process_pid()),
              IsSupersetOf({
                  "kind=frame direction=1 compressed=true payload=compressed-hello-0 output=",
                  "kind=frame direction=2 compressed=true payload=compressed-hello-0 output=",
                  "kind=frame direction=1 compressed=true payload=compressed-hello-1 output=",
                  "kind=frame direction=2 compressed=true payload=compressed-hello-1 output=",
              }));
}

TEST_F(WebSocketTraceTest, RequestsArePairedWithTheirResponsesWhenReconstructed) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_pid, server_.process_pid());

  TraceClient("call");

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kWebSocketTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& record_batch, tablets);
  EXPECT_THAT(DecodedRows(record_batch, server_.process_pid()),
              IsSupersetOf({
                  R"(kind=call direction=1 compressed=false payload={"id":0,"method":"greet"} )"
                  R"(output={"id":0,"result":"greet done"})",
                  R"(kind=call direction=1 compressed=false payload={"id":1,"method":"greet"} )"
                  R"(output={"id":1,"result":"greet done"})",
              }));
}

TEST_F(WebSocketTraceTest, SpdyConnectionIsDecodedWhenReconstructed) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_pid, server_.process_pid());

  TraceClient("tunnel");

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kWebSocketTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& record_batch, tablets);
  EXPECT_THAT(DecodedRows(record_batch, server_.process_pid()),
              IsSupersetOf({
                  "kind=stream direction=1 compressed=false "
                  "payload=port: 80\nrequestid: 0\nstreamtype: error output=",
                  "kind=stream direction=1 compressed=false "
                  "payload=port: 80\nrequestid: 0\nstreamtype: data output=",
                  "kind=data direction=1 compressed=false "
                  "payload=forwarded-hello-0 output=forwarded-hello-0",
                  "kind=data direction=1 compressed=false "
                  "payload=forwarded-hello-1 output=forwarded-hello-1",
              }));
}

// What the server sent of one connection of the "push" mode, as payloads and their sizes.
class WebSocketPushTest : public WebSocketTraceTest {
 protected:
  // The size of the long message. How much of it is captured depends on the kernel, and on whether
  // it is written by a system call or by a TLS library.
  static constexpr int64_t kLongSize = 200000;

  struct Pushed {
    std::vector<std::string> payloads;
    std::vector<int64_t> sizes;
  };

  // The first bytes of the long message.
  static std::string LongMessage(size_t size) {
    constexpr std::string_view kWord = "long-";
    std::string message;
    while (message.size() < size) {
      message.append(kWord);
    }
    message.resize(size);
    return message;
  }

  Pushed Trace(bool encrypted) {
    Pushed pushed;
    for (size_t i : FindRecordIdxMatchesPID(records_, kWebSocketUPIDIdx, server_.process_pid())) {
      if (records_[kWebSocketEncryptedIdx]->Get<types::BoolValue>(i).val == encrypted &&
          records_[kWebSocketOpcodeIdx]->Get<types::Int64Value>(i).val == 1) {
        pushed.payloads.push_back(records_[kWebSocketPayloadIdx]->Get<types::StringValue>(i));
        pushed.sizes.push_back(records_[kWebSocketPayloadSizeIdx]->Get<types::Int64Value>(i).val);
      }
    }
    return pushed;
  }

  void TracePush() {
    TraceClient("push");
    std::vector<TaggedRecordBatch> tablets =
        ConsumeRecords(SocketTraceConnector::kWebSocketTableNum);
    ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& records, tablets);
    records_ = records;
  }

  types::ColumnWrapperRecordBatch records_;
};

// The messages come with the response that opens the connection, and what follows a message that
// was not captured in full is not lost.
TEST_F(WebSocketPushTest, MessagesThatComeWithTheHandshake) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_pid, server_.process_pid());
  ASSERT_NO_FATAL_FAILURE(TracePush());

  for (const bool encrypted : {false, true}) {
    const Pushed pushed = Trace(encrypted);
    ASSERT_THAT(pushed.payloads, SizeIs(3)) << "encrypted " << encrypted;
    EXPECT_EQ(pushed.payloads[0], "pushed-first");
    EXPECT_EQ(pushed.payloads[1],
              absl::StrCat(LongMessage(FLAGS_max_body_bytes), DataTable::kTruncatedMsg))
        << "encrypted " << encrypted;
    EXPECT_EQ(pushed.payloads[2], "pushed-last");
    EXPECT_THAT(pushed.sizes, ElementsAre(12, kLongSize, 11)) << "encrypted " << encrypted;
  }
}

TEST_F(WebSocketPushTest, MessagesThatComeWithTheHandshakeWhenReconstructed) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_pid, server_.process_pid());
  ASSERT_NO_FATAL_FAILURE(TracePush());

  constexpr std::string_view kIncomplete = "<removed: incomplete>";
  for (const bool encrypted : {false, true}) {
    const Pushed pushed = Trace(encrypted);
    ASSERT_THAT(pushed.payloads, SizeIs(3)) << "encrypted " << encrypted;
    EXPECT_EQ(pushed.payloads[0], "pushed-first");
    // The message is shown if it was captured in full, and nothing of it if it was not.
    EXPECT_TRUE(pushed.payloads[1] == kIncomplete || pushed.payloads[1] == LongMessage(kLongSize))
        << "encrypted " << encrypted << ", size " << pushed.payloads[1].size();
    EXPECT_EQ(pushed.payloads[2], "pushed-last");
    EXPECT_THAT(pushed.sizes, ElementsAre(12, kLongSize, 11)) << "encrypted " << encrypted;
  }
}

class WebSocketCopyTest : public WebSocketTraceTest, public ::testing::WithParamInterface<bool> {};

// The list of the files goes on behind the content that was not captured.
TEST_P(WebSocketCopyTest, FilesAreListed) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, GetParam());
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_pid, server_.process_pid());

  TraceClient("copy");

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kWebSocketTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& record_batch, tablets);
  const std::string exec = "kind=exec direction=1 compressed=false payload=tar output=";
  const std::string exit =
      "kind=exit direction=2 compressed=false "
      R"(payload={"metadata":{},"status":"Success"} )"
      "output=long.txt mode=0640 size=200000 "
      "head=\"0123456789012345678901234567890123456789012345678901234567890123\"\n"
      "short.txt mode=0640 size=5 head=\"short\"\n";
  // One connection without TLS, and one with it.
  EXPECT_THAT(DecodedRows(record_batch, server_.process_pid()),
              ElementsAre(exec, exit, exec, exit));
}

INSTANTIATE_TEST_SUITE_P(Reconstruct, WebSocketCopyTest, ::testing::Bool());

}  // namespace stirling
}  // namespace px
