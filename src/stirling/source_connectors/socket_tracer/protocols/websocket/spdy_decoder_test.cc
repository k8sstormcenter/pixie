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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_decoder.h"

#include <string>
#include <utility>
#include <vector>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_test_utils.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

using testing::kDataStreamHeaders;
using testing::kErrorStreamHeaders;
using testing::kReplyHeaders;
using testing::kSecondReplyHeaders;
using testing::kSpdyFlagFin;
using testing::SpdyControlFrame;
using testing::SpdyDataFrame;
using testing::SpdyPing;
using testing::SpdyRstStream;
using testing::SpdySynReply;
using testing::SpdySynStream;
using testing::SpdyWord;

namespace {

constexpr uint64_t kSecond = 1000ULL * 1000 * 1000;
constexpr std::string_view kDataStreamHeaderLines = "port: 80\nrequestid: 0\nstreamtype: data";
constexpr std::string_view kErrorStreamHeaderLines = "port: 80\nrequestid: 0\nstreamtype: error";

Message Binary(message_type_t type, std::string payload, uint64_t timestamp_ns) {
  Message msg;
  msg.timestamp_ns = timestamp_ns;
  msg.end_timestamp_ns = timestamp_ns;
  msg.type = type;
  msg.opcode = Opcode::kBinary;
  msg.fragments = 1;
  msg.payload_size = payload.size();
  msg.payload = std::move(payload);
  return msg;
}

Message Client(std::string payload, uint64_t timestamp_ns) {
  return Binary(message_type_t::kRequest, std::move(payload), timestamp_ns);
}

Message Server(std::string payload, uint64_t timestamp_ns) {
  return Binary(message_type_t::kResponse, std::move(payload), timestamp_ns);
}

// A message whose payload was removed.
Message Removed(message_type_t type, size_t payload_size, uint64_t timestamp_ns) {
  Message msg = Binary(type, "<removed: incomplete>", timestamp_ns);
  msg.payload_size = payload_size;
  msg.removed = true;
  return msg;
}

}  // namespace

class SpdyDecoderTest : public ::testing::Test {
 protected:
  void Decode(std::vector<Message> messages) { decoder_.Decode(std::move(messages), &records_); }

  // The client opens the two streams of a forwarded port, and the server replies.
  void OpenStreams() {
    Decode({Client(SpdySynStream(1, kErrorStreamHeaders), 1),
            Client(SpdySynStream(3, kDataStreamHeaders), 2),
            Server(SpdySynReply(1, kReplyHeaders), 3),
            Server(SpdySynReply(3, kSecondReplyHeaders), 4)});
    ASSERT_EQ(records_.size(), 2U);
    records_.clear();
  }

  SpdyDecoder decoder_;
  std::vector<Record> records_;
};

TEST_F(SpdyDecoderTest, StreamBecomesARecordWithItsHeaders) {
  Decode({Client(SpdySynStream(1, kErrorStreamHeaders), 1),
          Client(SpdySynStream(3, kDataStreamHeaders), 2),
          Server(SpdySynReply(1, kReplyHeaders), 3),
          Server(SpdySynReply(3, kSecondReplyHeaders), 4)});

  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].kind, RecordKind::kStream);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 1U);
  EXPECT_EQ(records_[0].msg.type, message_type_t::kRequest);
  EXPECT_EQ(records_[0].msg.opcode, Opcode::kBinary);
  EXPECT_EQ(records_[0].msg.payload, kErrorStreamHeaderLines);
  EXPECT_EQ(records_[0].msg.payload_size, kErrorStreamHeaderLines.size());
  EXPECT_EQ(records_[1].kind, RecordKind::kStream);
  EXPECT_EQ(records_[1].msg.timestamp_ns, 2U);
  EXPECT_EQ(records_[1].msg.end_timestamp_ns, 2U);
  EXPECT_EQ(records_[1].msg.payload, kDataStreamHeaderLines);
}

TEST_F(SpdyDecoderTest, HeadersAreKeptUpToTheLimit) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 8);
  Decode({Client(SpdySynStream(1, kErrorStreamHeaders), 1)});

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "port: 80");
  EXPECT_EQ(records_[0].msg.payload_size, kErrorStreamHeaderLines.size());
}

TEST_F(SpdyDecoderTest, ExchangeBecomesOneRecord) {
  OpenStreams();
  const std::string request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
  const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";

  Decode({Client(SpdyDataFrame(3, request), 10), Server(SpdyDataFrame(3, response), 11)});
  // The exchange can go on.
  EXPECT_TRUE(records_.empty());

  Decode({Client(SpdyDataFrame(3, "GET /next"), 12)});
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kData);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 10U);
  EXPECT_EQ(records_[0].msg.end_timestamp_ns, 11U);
  EXPECT_EQ(records_[0].msg.type, message_type_t::kRequest);
  EXPECT_EQ(records_[0].msg.opcode, Opcode::kBinary);
  EXPECT_EQ(records_[0].msg.fragments, 1U);
  EXPECT_EQ(records_[0].msg.payload, request);
  EXPECT_EQ(records_[0].msg.payload_size, request.size());
  EXPECT_EQ(records_[0].output, response);
  EXPECT_EQ(records_[0].output_size, response.size());

  decoder_.Finish(&records_);
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[1].kind, RecordKind::kData);
  EXPECT_EQ(records_[1].msg.timestamp_ns, 12U);
  EXPECT_EQ(records_[1].msg.end_timestamp_ns, 12U);
  EXPECT_EQ(records_[1].msg.payload, "GET /next");
  EXPECT_EQ(records_[1].output, "");
  EXPECT_EQ(records_[1].output_size, 0U);
}

TEST_F(SpdyDecoderTest, DataFramesOfOneSideAreJoined) {
  OpenStreams();

  Decode({Client(SpdyDataFrame(3, "Hel"), 10), Client(SpdyDataFrame(3, "lo"), 11),
          Server(SpdyDataFrame(3, "Wor"), 12), Server(SpdyDataFrame(3, "ld"), 13)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "Hello");
  EXPECT_EQ(records_[0].msg.payload_size, 5U);
  EXPECT_EQ(records_[0].msg.fragments, 2U);
  EXPECT_EQ(records_[0].output, "World");
  EXPECT_EQ(records_[0].output_size, 5U);
}

// The time of a write is taken when the system call returns, so that the next message of the client
// can seem to come before the response. The exchanges share a record then, with all of their bytes.
TEST_F(SpdyDecoderTest, ExchangesAreJoinedIfTheNextMessageSeemsToPrecedeTheResponse) {
  OpenStreams();

  Decode({Client(SpdyDataFrame(3, "ping-0"), 10), Client(SpdyDataFrame(3, "ping-1"), 11),
          Server(SpdyDataFrame(3, "pong-0"), 12), Server(SpdyDataFrame(3, "pong-1"), 13)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "ping-0ping-1");
  EXPECT_EQ(records_[0].msg.payload_size, 12U);
  EXPECT_EQ(records_[0].output, "pong-0pong-1");
  EXPECT_EQ(records_[0].output_size, 12U);
}

// The messages of the two sides can overlap: the one that began last is not always the last to end.
TEST_F(SpdyDecoderTest, ExchangeEndsWithTheLastOfItsMessages) {
  OpenStreams();
  Message request = Client(SpdyDataFrame(3, "ping"), 10);
  request.end_timestamp_ns = 30;
  Message response = Server(SpdyDataFrame(3, "pong"), 11);
  response.end_timestamp_ns = 20;

  Decode({std::move(request), std::move(response)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 10U);
  EXPECT_EQ(records_[0].msg.end_timestamp_ns, 30U);
}

TEST_F(SpdyDecoderTest, FrameCanComeInSeveralMessages) {
  OpenStreams();
  const uint32_t size = 5;

  // The id of the stream, the flags and the size, and the bytes, each in a message.
  Decode({Client(SpdyWord(3), 10), Client(SpdyWord(size), 11), Client("Hello", 12)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 12U);
  EXPECT_EQ(records_[0].msg.payload, "Hello");
  EXPECT_EQ(records_[0].msg.fragments, 1U);
}

TEST_F(SpdyDecoderTest, StreamsHaveTheirOwnExchanges) {
  OpenStreams();

  Decode({Client(SpdyDataFrame(3, "ping"), 10), Server(SpdyDataFrame(1, "no such port"), 11),
          Server(SpdyDataFrame(3, "pong"), 12)});
  decoder_.Finish(&records_);

  // In the order of the ids of the streams.
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].msg.type, message_type_t::kResponse);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 11U);
  EXPECT_EQ(records_[0].msg.payload, "");
  EXPECT_EQ(records_[0].output, "no such port");
  EXPECT_EQ(records_[1].msg.type, message_type_t::kRequest);
  EXPECT_EQ(records_[1].msg.payload, "ping");
  EXPECT_EQ(records_[1].output, "pong");
}

TEST_F(SpdyDecoderTest, ServerCanBeginAnExchange) {
  OpenStreams();

  Decode({Server(SpdyDataFrame(3, "greeting"), 10), Client(SpdyDataFrame(3, "login"), 11)});
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kData);
  EXPECT_EQ(records_[0].msg.type, message_type_t::kResponse);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 10U);
  EXPECT_EQ(records_[0].msg.fragments, 1U);
  EXPECT_EQ(records_[0].msg.payload, "");
  EXPECT_EQ(records_[0].msg.payload_size, 0U);
  EXPECT_EQ(records_[0].output, "greeting");
  EXPECT_EQ(records_[0].output_size, 8U);

  decoder_.Finish(&records_);
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[1].msg.type, message_type_t::kRequest);
  EXPECT_EQ(records_[1].msg.payload, "login");
}

TEST_F(SpdyDecoderTest, StreamThatBothSidesEndedBecomesARecord) {
  OpenStreams();

  Decode({Client(SpdyDataFrame(3, "bye", kSpdyFlagFin), 10)});
  EXPECT_TRUE(records_.empty());
  Decode({Server(SpdyDataFrame(3, "", kSpdyFlagFin), 11)});

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "bye");
  EXPECT_EQ(records_[0].output, "");

  // Nothing is left of the stream.
  records_.clear();
  decoder_.Finish(&records_);
  EXPECT_TRUE(records_.empty());
}

TEST_F(SpdyDecoderTest, StreamThatWasResetBecomesARecord) {
  OpenStreams();

  Decode({Client(SpdyDataFrame(3, "Hello"), 10), Server(SpdyRstStream(3), 11)});

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "Hello");
}

TEST_F(SpdyDecoderTest, StreamThatWasNotSeenToOpenIsFollowed) {
  Decode({Client(SpdyDataFrame(7, "Hello"), 10), Server(SpdyDataFrame(7, "World"), 11)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kData);
  EXPECT_EQ(records_[0].msg.payload, "Hello");
  EXPECT_EQ(records_[0].output, "World");
}

TEST_F(SpdyDecoderTest, ExchangeIsKeptUpToTheLimit) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 8);
  OpenStreams();

  Decode({Client(SpdyDataFrame(3, "01234"), 10), Client(SpdyDataFrame(3, "56789"), 11),
          Server(SpdyDataFrame(3, "abcdefghij"), 12)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "01234567");
  EXPECT_EQ(records_[0].msg.payload_size, 10U);
  EXPECT_EQ(records_[0].output, "abcdefgh");
  EXPECT_EQ(records_[0].output_size, 10U);
}

TEST_F(SpdyDecoderTest, EndOfAMessageThatWasNotKeptIsPassedOver) {
  OpenStreams();
  const std::string frame = SpdyDataFrame(3, std::string(100, 'x'));
  Message cut = Client(frame.substr(0, 18), 10);
  cut.payload_size = frame.size();

  Decode({std::move(cut), Client(SpdyDataFrame(3, "y"), 11)});
  decoder_.Finish(&records_);

  // What follows the bytes that were not kept is not shown in their place.
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, std::string(10, 'x'));
  EXPECT_EQ(records_[0].msg.payload_size, 101U);
  EXPECT_EQ(records_[0].msg.fragments, 2U);
}

TEST_F(SpdyDecoderTest, RemovedMessageInsideAFrameIsPassedOver) {
  OpenStreams();
  const uint32_t size = 10;

  Decode({Client(SpdyWord(3) + SpdyWord(size) + "Hello", 10),
          Removed(message_type_t::kRequest, 5, 11), Client(SpdyDataFrame(3, "next"), 12)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "Hello");
  EXPECT_EQ(records_[0].msg.payload_size, 14U);
}

TEST_F(SpdyDecoderTest, RemovedMessageBetweenFramesLosesTheFrames) {
  OpenStreams();

  Decode({Client(SpdyDataFrame(3, "before"), 10), Removed(message_type_t::kRequest, 20, 11),
          Client(SpdyDataFrame(3, "lost"), 12), Client(SpdyPing(1), 13),
          Client(SpdyDataFrame(3, "after"), 14)});

  // What comes after the lost frames does not go on where the exchange stopped.
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "before");
  EXPECT_EQ(records_[0].msg.payload_size, 6U);

  // The frames are followed again from the first message that begins with a control frame.
  decoder_.Finish(&records_);
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[1].msg.timestamp_ns, 14U);
  EXPECT_EQ(records_[1].msg.payload, "after");
  EXPECT_EQ(records_[1].msg.payload_size, 5U);
}

TEST_F(SpdyDecoderTest, MessageThatWasNotInflatedLosesTheFrames) {
  OpenStreams();
  // A frame begins with these bytes, so that a known number of lost bytes would be passed over.
  Message removed = Removed(message_type_t::kRequest, 5, 11);
  removed.compressed = true;

  Decode({Client(SpdyWord(3) + SpdyWord(10) + "Hello", 10), std::move(removed),
          Client(SpdyDataFrame(3, "lost"), 12)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "Hello");
  EXPECT_EQ(records_[0].msg.payload_size, 5U);
}

TEST_F(SpdyDecoderTest, MessageAfterLostBytesIsNotReadAsWhatFollowsTheLastOne) {
  OpenStreams();
  // The first 4 of the 16 bytes of a data frame. The rest of the frame was lost, and messages
  // after it.
  Decode({Client(SpdyDataFrame(3, "GET / HTTP/1.1\r\n").substr(0, 12), 5)});
  // What comes next is from the middle of the connection.
  Message after = Client(SpdyDataFrame(9, "not the rest"), 6);
  after.after_gap = true;
  Decode({after});

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kData);
  EXPECT_EQ(records_[0].msg.payload, "GET ");
  EXPECT_EQ(records_[0].msg.payload_size, 4U);

  // The connection is followed again from a message that begins with a control frame.
  records_.clear();
  Decode({Client(SpdyPing(1) + SpdyDataFrame(3, "again"), 7)});
  decoder_.Finish(&records_);
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.payload, "again");
}

TEST_F(SpdyDecoderTest, ExchangeEndsWhereFramesWereLostAlsoIfTheNextMessageBeginsWithAFrame) {
  OpenStreams();
  Message after = Client(SpdyPing(1) + SpdyDataFrame(3, "after"), 6);
  after.after_gap = true;
  Decode({Client(SpdyDataFrame(3, "before"), 5), after, Client(SpdyDataFrame(3, " it"), 7)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].msg.payload, "before");
  EXPECT_EQ(records_[0].msg.payload_size, 6U);
  EXPECT_EQ(records_[1].msg.payload, "after it");
  EXPECT_EQ(records_[1].msg.timestamp_ns, 6U);
}

TEST_F(SpdyDecoderTest, ExchangeEndsWhereFramesWereFoundAndLostInOneMessage) {
  OpenStreams();
  // A control frame of a type that there is not.
  const std::string unknown = SpdyControlFrame(/*type=*/5, /*flags=*/0, SpdyWord(1));
  Decode({Client(SpdyDataFrame(3, "one") + unknown, 5),
          Client(SpdyPing(1) + SpdyDataFrame(3, "two") + unknown, 6),
          Client(SpdyDataFrame(3, "not read"), 7),
          Client(SpdyPing(3) + SpdyDataFrame(3, "three"), 8)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 3U);
  EXPECT_EQ(records_[0].msg.payload, "one");
  EXPECT_EQ(records_[1].msg.payload, "two");
  EXPECT_EQ(records_[2].msg.payload, "three");
}

TEST_F(SpdyDecoderTest, LostBytesBeforeAMessageThatIsNotBinaryLoseTheFramesToo) {
  OpenStreams();
  Decode({Client(SpdyDataFrame(3, "GET / HTTP/1.1\r\n").substr(0, 12), 5)});
  Message text = Client("note", 6);
  text.opcode = Opcode::kText;
  text.after_gap = true;
  Decode({text, Client(std::string(12, 'x'), 7)});
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].kind, RecordKind::kData);
  EXPECT_EQ(records_[0].msg.payload, "GET ");
  EXPECT_EQ(records_[1].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[1].msg.payload, "note");
}

TEST_F(SpdyDecoderTest, StreamOpenedAfterLostFramesHasNoHeaders) {
  Decode({Client(SpdySynStream(1, kErrorStreamHeaders), 1),
          Removed(message_type_t::kRequest, 20, 2),
          Client(SpdySynStream(3, kDataStreamHeaders), 3)});

  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].msg.payload, kErrorStreamHeaderLines);
  EXPECT_EQ(records_[1].kind, RecordKind::kStream);
  EXPECT_EQ(records_[1].msg.payload, "");
}

TEST_F(SpdyDecoderTest, MessagesThatAreNotBinaryBecomeRecordsOfTheirOwn) {
  Message text = Client("Hello", 1);
  text.opcode = Opcode::kText;
  Message ping = Server("", 2);
  ping.opcode = Opcode::kPing;

  Decode({std::move(text), std::move(ping)});

  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[0].msg.payload, "Hello");
  EXPECT_EQ(records_[1].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[1].msg.opcode, Opcode::kPing);
}

TEST_F(SpdyDecoderTest, ExchangeThatWaitsForLongBecomesARecord) {
  Decode({Client(SpdyDataFrame(3, "Hello"), 1 * kSecond)});
  Decode({Server(SpdyPing(2), 20 * kSecond)});
  EXPECT_TRUE(records_.empty());

  Decode({Server(SpdyPing(4), 40 * kSecond)});
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 1 * kSecond);
  EXPECT_EQ(records_[0].msg.payload, "Hello");

  // The stream goes on with the next exchange.
  Decode({Server(SpdyDataFrame(3, "World"), 41 * kSecond)});
  decoder_.Finish(&records_);
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[1].msg.type, message_type_t::kResponse);
  EXPECT_EQ(records_[1].output, "World");
}

TEST_F(SpdyDecoderTest, ExchangesThatHoldTooMuchBecomeRecords) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 600 * 1024);
  const std::string large(600 * 1024, 'x');

  Decode({Client(SpdyDataFrame(3, large), 10)});
  EXPECT_TRUE(records_.empty());
  Decode({Client(SpdyDataFrame(5, large), 11)});

  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].msg.payload_size, large.size());
  EXPECT_EQ(records_[1].msg.payload_size, large.size());
}

TEST_F(SpdyDecoderTest, IdThatIsUsedAgainEndsItsLastStream) {
  Decode({Client(SpdySynStream(1, kErrorStreamHeaders), 1), Client(SpdyDataFrame(1, "old"), 2),
          Client(SpdySynStream(1, kDataStreamHeaders), 3)});

  ASSERT_EQ(records_.size(), 3U);
  EXPECT_EQ(records_[0].kind, RecordKind::kStream);
  EXPECT_EQ(records_[0].msg.payload, kErrorStreamHeaderLines);
  EXPECT_EQ(records_[1].kind, RecordKind::kData);
  EXPECT_EQ(records_[1].msg.payload, "old");
  EXPECT_EQ(records_[2].kind, RecordKind::kStream);
  EXPECT_EQ(records_[2].msg.payload, kDataStreamHeaderLines);
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
