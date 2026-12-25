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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/call_decoder.h"

#include <string>
#include <utility>
#include <vector>

#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

constexpr uint64_t kSecond = 1000ULL * 1000 * 1000;

Message Text(message_type_t type, std::string payload, uint64_t timestamp_ns) {
  Message msg;
  msg.timestamp_ns = timestamp_ns;
  msg.end_timestamp_ns = timestamp_ns;
  msg.type = type;
  msg.opcode = Opcode::kText;
  msg.fragments = 1;
  msg.payload_size = payload.size();
  msg.payload = std::move(payload);
  return msg;
}

Message Request(std::string payload, uint64_t timestamp_ns) {
  return Text(message_type_t::kRequest, std::move(payload), timestamp_ns);
}

Message Response(std::string payload, uint64_t timestamp_ns) {
  return Text(message_type_t::kResponse, std::move(payload), timestamp_ns);
}

// {"id":1,"result":"Hello"} as a gzip member.
constexpr std::string_view kGzipResponse(
    "\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\x03\xab\x56\xca\x4c\x51\xb2\x32\xd4\x51\x2a"
    "\x4a\x2d\x2e\xcd\x29\x51\xb2\x52\xf2\x48\xcd\xc9\xc9\x57\xaa\x05\x00\x2a\xdc\xed"
    "\x79\x19\x00\x00\x00",
    45);

}  // namespace

class CallDecoderTest : public ::testing::Test {
 protected:
  void Decode(Message msg) {
    std::vector<Message> messages;
    messages.push_back(std::move(msg));
    decoder_.Decode(std::move(messages), &records_);
  }

  CallDecoder decoder_;
  std::vector<Record> records_;
};

TEST_F(CallDecoderTest, RequestAndResponseBecomeOneRecord) {
  Decode(Request(R"({"id":1,"method":"Target.getTargets"})", 10));
  EXPECT_TRUE(records_.empty());

  Decode(Response(R"({"id":1,"result":{"targetInfos":[]}})", 20));
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kCall);
  EXPECT_EQ(records_[0].msg.type, message_type_t::kRequest);
  EXPECT_EQ(records_[0].msg.opcode, Opcode::kText);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 10U);
  EXPECT_EQ(records_[0].msg.end_timestamp_ns, 20U);
  EXPECT_EQ(records_[0].msg.payload, R"({"id":1,"method":"Target.getTargets"})");
  EXPECT_EQ(records_[0].msg.payload_size, 37U);
  EXPECT_EQ(records_[0].output, R"({"id":1,"result":{"targetInfos":[]}})");
  EXPECT_EQ(records_[0].output_size, 36U);

  decoder_.Finish(&records_);
  EXPECT_EQ(records_.size(), 1U);
}

TEST_F(CallDecoderTest, ResponsesAreMatchedById) {
  Decode(Request(R"({"id":1,"method":"first"})", 10));
  Decode(Request(R"({"id":"1","method":"second"})", 11));
  Decode(Request(R"({"id":2,"method":"third"})", 12));

  Decode(Response(R"({"id":2,"result":3})", 20));
  Decode(Response(R"({"id":"1","error":{"code":2}})", 21));
  Decode(Response(R"({"id":1,"result":1})", 22));

  ASSERT_EQ(records_.size(), 3U);
  EXPECT_EQ(records_[0].msg.payload, R"({"id":2,"method":"third"})");
  EXPECT_EQ(records_[0].output, R"({"id":2,"result":3})");
  EXPECT_EQ(records_[1].msg.payload, R"({"id":"1","method":"second"})");
  EXPECT_EQ(records_[1].output, R"({"id":"1","error":{"code":2}})");
  EXPECT_EQ(records_[2].msg.payload, R"({"id":1,"method":"first"})");
  EXPECT_EQ(records_[2].output, R"({"id":1,"result":1})");
}

TEST_F(CallDecoderTest, EitherSideCanCall) {
  Decode(Request(R"({"id":1,"method":"of the client"})", 10));
  Decode(Response(R"({"id":1,"method":"of the server"})", 11));
  EXPECT_TRUE(records_.empty());

  Decode(Request(R"({"id":1,"result":"of the client"})", 12));
  Decode(Response(R"({"id":1,"result":"of the server"})", 13));

  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].kind, RecordKind::kCall);
  EXPECT_EQ(records_[0].msg.type, message_type_t::kResponse);
  EXPECT_EQ(records_[0].msg.payload, R"({"id":1,"method":"of the server"})");
  EXPECT_EQ(records_[0].output, R"({"id":1,"result":"of the client"})");
  EXPECT_EQ(records_[1].kind, RecordKind::kCall);
  EXPECT_EQ(records_[1].msg.type, message_type_t::kRequest);
  EXPECT_EQ(records_[1].msg.payload, R"({"id":1,"method":"of the client"})");
  EXPECT_EQ(records_[1].output, R"({"id":1,"result":"of the server"})");
}

TEST_F(CallDecoderTest, OtherMessagesBecomeOneRecordEach) {
  Message ping = Request("p", 3);
  ping.opcode = Opcode::kPing;

  Decode(Response(R"({"method":"Target.targetCreated","params":{}})", 1));
  Decode(Request("Hello", 2));
  Decode(std::move(ping));
  // A response to nothing, and one from the side that sent the request.
  Decode(Response(R"({"id":9,"result":0})", 4));
  Decode(Request(R"({"id":5,"method":"m"})", 5));
  Decode(Request(R"({"id":5,"result":0})", 6));
  // A round without messages.
  decoder_.Decode({}, &records_);

  ASSERT_EQ(records_.size(), 5U);
  for (const Record& record : records_) {
    EXPECT_EQ(record.kind, RecordKind::kFrame);
    EXPECT_TRUE(record.output.empty());
  }
  EXPECT_EQ(records_[0].msg.payload, R"({"method":"Target.targetCreated","params":{}})");
  EXPECT_EQ(records_[1].msg.payload, "Hello");
  EXPECT_EQ(records_[2].msg.opcode, Opcode::kPing);
  EXPECT_EQ(records_[3].msg.payload, R"({"id":9,"result":0})");
  EXPECT_EQ(records_[4].msg.payload, R"({"id":5,"result":0})");
}

// What a control frame carries is for the connection, whatever it looks like.
TEST_F(CallDecoderTest, ControlFramesAreNoCalls) {
  Message ping = Request(R"({"id":1,"method":"m"})", 10);
  ping.opcode = Opcode::kPing;
  Decode(std::move(ping));
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[0].msg.opcode, Opcode::kPing);

  Decode(Request(R"({"id":2,"method":"m"})", 11));
  Message pong = Response(R"({"id":2,"result":0})", 12);
  pong.opcode = Opcode::kPong;
  Decode(std::move(pong));
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[1].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[1].msg.opcode, Opcode::kPong);

  Decode(Response(R"({"id":2,"result":1})", 13));
  ASSERT_EQ(records_.size(), 3U);
  EXPECT_EQ(records_[2].kind, RecordKind::kCall);
  EXPECT_EQ(records_[2].output, R"({"id":2,"result":1})");
}

TEST_F(CallDecoderTest, RequestWithoutResponseIsARecordAtTheEnd) {
  Decode(Request(R"({"id":1,"method":"m"})", 10));
  Decode(Request(R"({"id":2,"method":"m"})", 11));
  EXPECT_TRUE(records_.empty());

  decoder_.Finish(&records_);
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[0].msg.payload, R"({"id":1,"method":"m"})");
  EXPECT_EQ(records_[1].msg.payload, R"({"id":2,"method":"m"})");

  decoder_.Finish(&records_);
  EXPECT_EQ(records_.size(), 2U);
}

TEST_F(CallDecoderTest, IdThatIsUsedAgainEndsTheWaitOfItsRequest) {
  Decode(Request(R"({"id":1,"method":"first"})", 10));
  Decode(Request(R"({"id":1,"method":"second"})", 11));
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[0].msg.payload, R"({"id":1,"method":"first"})");

  Decode(Response(R"({"id":1,"result":0})", 12));
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[1].kind, RecordKind::kCall);
  EXPECT_EQ(records_[1].msg.payload, R"({"id":1,"method":"second"})");
}

TEST_F(CallDecoderTest, RequestDoesNotWaitForLong) {
  Decode(Request(R"({"id":1,"method":"m"})", 1 * kSecond));
  Decode(Request(R"({"id":2,"method":"m"})", 20 * kSecond));
  Decode(Response("tick", 30 * kSecond));
  ASSERT_EQ(records_.size(), 1U);

  Decode(Response("tick", 32 * kSecond));
  ASSERT_EQ(records_.size(), 3U);
  EXPECT_EQ(records_[1].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[1].msg.payload, R"({"id":1,"method":"m"})");
  EXPECT_EQ(records_[2].msg.payload, "tick");

  // Too late.
  Decode(Response(R"({"id":1,"result":0})", 33 * kSecond));
  Decode(Response(R"({"id":2,"result":0})", 34 * kSecond));
  ASSERT_EQ(records_.size(), 5U);
  EXPECT_EQ(records_[3].kind, RecordKind::kCall);
  EXPECT_EQ(records_[3].output, R"({"id":2,"result":0})");
  EXPECT_EQ(records_[4].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[4].msg.payload, R"({"id":1,"result":0})");
}

// A response can arrive while the request is still on its way.
TEST_F(CallDecoderTest, CallEndsWithTheLastOfItsMessages) {
  Message request = Request(R"({"id":1,"method":"m"})", 10);
  request.end_timestamp_ns = 30;
  Decode(std::move(request));
  Decode(Response(R"({"id":1,"result":0})", 20));

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 10U);
  EXPECT_EQ(records_[0].msg.end_timestamp_ns, 30U);
}

TEST_F(CallDecoderTest, RequestWithoutAResponseEndsWhenItArrived) {
  Message request = Request(R"({"id":1,"method":"m"})", 10);
  request.end_timestamp_ns = 12;
  Decode(std::move(request));
  decoder_.Finish(&records_);

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 10U);
  EXPECT_EQ(records_[0].msg.end_timestamp_ns, 12U);
}

TEST_F(CallDecoderTest, ResponseCanArriveOneRoundBeforeItsRequest) {
  Decode(Response(R"({"id":1,"result":"of the server"})", 20));
  EXPECT_TRUE(records_.empty());

  Decode(Request(R"({"id":1,"method":"m"})", 10));
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kCall);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 10U);
  EXPECT_EQ(records_[0].output, R"({"id":1,"result":"of the server"})");

  decoder_.Finish(&records_);
  EXPECT_EQ(records_.size(), 1U);
}

TEST_F(CallDecoderTest, EarlyResponseWaitsForARequestOfTheOtherSide) {
  std::vector<Message> responses;
  responses.push_back(Request(R"({"id":1,"result":"of the client"})", 20));
  responses.push_back(Response(R"({"id":1,"result":"of the server"})", 21));
  decoder_.Decode(std::move(responses), &records_);

  Decode(Request(R"({"id":1,"method":"m"})", 10));
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].kind, RecordKind::kCall);
  EXPECT_EQ(records_[0].output, R"({"id":1,"result":"of the server"})");
  EXPECT_EQ(records_[1].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[1].msg.payload, R"({"id":1,"result":"of the client"})");
}

TEST_F(CallDecoderTest, EarlyResponseWaitsForARequestWithItsId) {
  std::vector<Message> responses;
  responses.push_back(Response(R"({"id":2,"result":"second"})", 20));
  responses.push_back(Response(R"({"id":3,"result":"third"})", 21));
  decoder_.Decode(std::move(responses), &records_);

  Decode(Request(R"({"id":3,"method":"m"})", 10));
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[0].kind, RecordKind::kCall);
  EXPECT_EQ(records_[0].output, R"({"id":3,"result":"third"})");
  EXPECT_EQ(records_[1].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[1].msg.payload, R"({"id":2,"result":"second"})");
}

TEST_F(CallDecoderTest, EarlyResponseWaitsForNoMoreThanOneRound) {
  Decode(Response(R"({"id":1,"result":0})", 20));
  decoder_.Decode({}, &records_);
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);

  Decode(Request(R"({"id":1,"method":"m"})", 10));
  decoder_.Finish(&records_);
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[1].kind, RecordKind::kFrame);
}

TEST_F(CallDecoderTest, EarlyResponseIsARecordAtTheEnd) {
  Decode(Response(R"({"id":1,"result":0})", 20));
  decoder_.Finish(&records_);
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);

  decoder_.Finish(&records_);
  EXPECT_EQ(records_.size(), 1U);
}

TEST_F(CallDecoderTest, ResponseIsNotOneToALaterRequest) {
  // The request that was sent after the response arrives with it.
  std::vector<Message> messages;
  messages.push_back(Response(R"({"id":1,"result":0})", 10));
  messages.push_back(Request(R"({"id":1,"method":"m"})", 20));
  decoder_.Decode(std::move(messages), &records_);
  decoder_.Decode({}, &records_);
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);

  // A response that arrives late, after a request that was sent later.
  Decode(Response(R"({"id":1,"result":1})", 15));
  Decode(Response(R"({"id":1,"result":2})", 30));
  decoder_.Decode({}, &records_);
  ASSERT_EQ(records_.size(), 3U);
  EXPECT_EQ(records_[1].kind, RecordKind::kCall);
  EXPECT_EQ(records_[1].output, R"({"id":1,"result":2})");
  EXPECT_EQ(records_[2].msg.payload, R"({"id":1,"result":1})");
}

TEST_F(CallDecoderTest, NoMoreThanSoManyRequestsWait) {
  for (int i = 0; i < 128; ++i) {
    Decode(Request(absl::Substitute(R"({"id":$0,"method":"m"})", i), 10 + i));
  }
  EXPECT_TRUE(records_.empty());

  Decode(Request(R"({"id":128,"method":"m"})", 200));
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[0].msg.payload, R"({"id":0,"method":"m"})");

  Decode(Response(R"({"id":1,"result":0})", 201));
  ASSERT_EQ(records_.size(), 2U);
  EXPECT_EQ(records_[1].kind, RecordKind::kCall);
}

TEST_F(CallDecoderTest, NoMoreThanSoManyBytesWait) {
  const std::string params(400 * 1024, 'x');
  for (int i = 0; i < 2; ++i) {
    Decode(Request(absl::Substitute(R"({"id":$0,"method":"m","params":"$1"})", i, params), 10 + i));
  }
  EXPECT_TRUE(records_.empty());

  Decode(Request(absl::Substitute(R"({"id":2,"method":"m","params":"$0"})", params), 12));
  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[0].msg.timestamp_ns, 10U);

  Decode(Response(R"({"id":1,"result":0})", 13));
  Decode(Response(R"({"id":2,"result":0})", 14));
  ASSERT_EQ(records_.size(), 3U);
  EXPECT_EQ(records_[1].kind, RecordKind::kCall);
  EXPECT_EQ(records_[2].kind, RecordKind::kCall);
}

// A request whose id was used again does not wait, and does not take the place of others.
TEST_F(CallDecoderTest, BytesOfARequestWhoseIdWasUsedAgainDoNotCount) {
  const std::string request =
      absl::Substitute(R"({"id":1,"method":"m","params":"$0"})", std::string(400 * 1024, 'x'));
  constexpr size_t kTimes = 8;
  for (size_t i = 0; i < kTimes; ++i) {
    Decode(Request(request, 10 + i));
  }
  EXPECT_EQ(records_.size(), kTimes - 1);

  Decode(Response(R"({"id":1,"result":0})", 30));
  ASSERT_EQ(records_.size(), kTimes);
  EXPECT_EQ(records_.back().kind, RecordKind::kCall);
}

TEST_F(CallDecoderTest, ContentThatIsCompressedIsInflatedFirst) {
  Message response = Response(std::string(kGzipResponse), 20);
  response.opcode = Opcode::kBinary;

  Decode(Request(R"({"id":1,"method":"m"})", 10));
  Decode(std::move(response));

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kCall);
  EXPECT_EQ(records_[0].output, R"({"id":1,"result":"Hello"})");
  EXPECT_EQ(records_[0].output_size, 25U);
}

TEST_F(CallDecoderTest, ContentIsInflatedUpToTheLimit) {
  // The larger one of the two limits counts.
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 5);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 7);
  Message msg = Response(std::string(kGzipResponse), 20);
  msg.opcode = Opcode::kBinary;

  Decode(std::move(msg));

  ASSERT_EQ(records_.size(), 1U);
  EXPECT_EQ(records_[0].kind, RecordKind::kFrame);
  EXPECT_EQ(records_[0].msg.payload, R"({"id":1)");
  EXPECT_EQ(records_[0].msg.payload_size, 25U);
  EXPECT_TRUE(records_[0].msg.compressed);
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
