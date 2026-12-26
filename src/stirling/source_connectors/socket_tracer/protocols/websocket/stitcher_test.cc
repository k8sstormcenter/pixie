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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/stitcher.h"

#include <deque>
#include <string>
#include <utility>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_test_utils.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

Frame MakeFrame(Opcode opcode, bool fin, std::string payload, uint64_t timestamp_ns,
                uint8_t rsv = 0) {
  Frame frame;
  frame.timestamp_ns = timestamp_ns;
  frame.fin = fin;
  frame.rsv = rsv;
  frame.opcode = opcode;
  frame.payload_length = payload.size();
  frame.payload = std::move(payload);
  return frame;
}

// The first object of a frame whose payload comes in pieces.
Frame MakeFirstPiece(Opcode opcode, bool fin, std::string payload, uint64_t payload_length,
                     uint64_t timestamp_ns, uint8_t rsv = 0) {
  Frame frame = MakeFrame(opcode, fin, std::move(payload), timestamp_ns, rsv);
  frame.payload_length = payload_length;
  frame.last = false;
  return frame;
}

// An object that follows the given one with more of the payload of the same frame.
Frame MakeNextPiece(const Frame& prev, std::string payload, bool last) {
  Frame frame = prev;
  frame.timestamp_ns = prev.timestamp_ns + 1;
  frame.payload = std::move(payload);
  frame.first = false;
  frame.last = last;
  // Bytes that were lost before the frame are lost before its first object.
  frame.after_gap = false;
  return frame;
}

class WebSocketStitcherTest : public ::testing::Test {
 protected:
  RecordsWithErrorCount<Record> Stitch() {
    return StitchFrames<Record>(&req_frames_, &resp_frames_, &state_);
  }

  std::deque<Frame> req_frames_;
  std::deque<Frame> resp_frames_;
  StateWrapper state_;
};

TEST_F(WebSocketStitcherTest, OneRecordPerMessageInEachDirection) {
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "hi", 1));
  resp_frames_.push_back(MakeFrame(Opcode::kBinary, true, "yo", 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.error_count, 0);
  EXPECT_EQ(result.records[0].msg.type, message_type_t::kRequest);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kText);
  EXPECT_EQ(result.records[0].msg.payload, "hi");
  EXPECT_EQ(result.records[0].msg.timestamp_ns, 1U);
  EXPECT_EQ(result.records[0].msg.end_timestamp_ns, 1U);
  EXPECT_EQ(result.records[0].msg.fragments, 1U);
  EXPECT_EQ(result.records[1].msg.type, message_type_t::kResponse);
  EXPECT_EQ(result.records[1].msg.opcode, Opcode::kBinary);
  EXPECT_EQ(result.records[1].msg.payload, "yo");
  EXPECT_TRUE(req_frames_.empty());
  EXPECT_TRUE(resp_frames_.empty());
}

TEST_F(WebSocketStitcherTest, FragmentsAreReassembled) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "lo", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kText);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
  EXPECT_EQ(result.records[0].msg.payload_size, 5U);
  EXPECT_EQ(result.records[0].msg.timestamp_ns, 1U);
  EXPECT_EQ(result.records[0].msg.end_timestamp_ns, 3U);
  EXPECT_EQ(result.records[0].msg.fragments, 2U);
  EXPECT_FALSE(result.records[0].msg.compressed);
  EXPECT_TRUE(req_frames_.empty());
}

TEST_F(WebSocketStitcherTest, CompressedPayloadIsRemoved) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "\xf2\x48", 1, 0x4));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "\xcd", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_TRUE(result.records[0].msg.compressed);
  EXPECT_EQ(result.records[0].msg.payload, "<removed: compressed>");
  EXPECT_TRUE(result.records[0].msg.removed);
  EXPECT_EQ(result.records[0].msg.payload_size, 3U);
}

TEST_F(WebSocketStitcherTest, TruncatedFrameKeepsItsPayloadSize) {
  Frame frame = MakeFrame(Opcode::kBinary, true, "abc", 1);
  frame.payload_length = 1000;
  resp_frames_.push_back(std::move(frame));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "abc");
  EXPECT_EQ(result.records[0].msg.payload_size, 1000U);
}

TEST_F(WebSocketStitcherTest, ReassembledPayloadIsCappedAtLimit) {
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 4);
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, false, "lo", 2));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "!!", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "Hell");
  EXPECT_EQ(result.records[0].msg.payload_size, 7U);
  EXPECT_EQ(result.records[0].msg.fragments, 3U);
}

TEST_F(WebSocketStitcherTest, ControlFrameBetweenFragments) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  req_frames_.push_back(MakeFrame(Opcode::kPing, true, "p", 2));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "lo", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kPing);
  EXPECT_EQ(result.records[0].msg.payload, "p");
  EXPECT_EQ(result.records[1].msg.opcode, Opcode::kText);
  EXPECT_EQ(result.records[1].msg.payload, "Hello");
  EXPECT_TRUE(req_frames_.empty());
}

TEST_F(WebSocketStitcherTest, IncompleteMessageWaitsForItsLastFragment) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  req_frames_.push_back(MakeFrame(Opcode::kPing, true, "p", 2));

  RecordsWithErrorCount<Record> first = Stitch();

  ASSERT_EQ(first.records.size(), 1U);
  EXPECT_EQ(first.records[0].msg.opcode, Opcode::kPing);
  EXPECT_TRUE(req_frames_.empty());
  ASSERT_TRUE(state_.send.partial.has_value());
  EXPECT_EQ(state_.send.partial->msg.payload, "Hel");

  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "lo", 3));
  RecordsWithErrorCount<Record> second = Stitch();

  ASSERT_EQ(second.records.size(), 1U);
  EXPECT_EQ(second.records[0].msg.payload, "Hello");
  EXPECT_TRUE(req_frames_.empty());
}

TEST_F(WebSocketStitcherTest, ContinuationWithoutStartIsAnError) {
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "lo", 1));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "next", 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "next");
  EXPECT_EQ(result.error_count, 1);
  EXPECT_TRUE(req_frames_.empty());
}

TEST_F(WebSocketStitcherTest, LostBytesDoNotExplainAnErrorAfterTheNextMessage) {
  Frame after_gap = MakeFrame(Opcode::kText, true, "whole", 1);
  after_gap.after_gap = true;
  req_frames_.push_back(std::move(after_gap));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "lo", 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "whole");
  EXPECT_EQ(result.error_count, 1);
}

TEST_F(WebSocketStitcherTest, NewMessageBeforeLastFragmentIsAnError) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "lost", 1));
  req_frames_.push_back(MakeFrame(Opcode::kBinary, true, "next", 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kBinary);
  EXPECT_EQ(result.records[0].msg.payload, "next");
  EXPECT_EQ(result.error_count, 1);
  EXPECT_TRUE(req_frames_.empty());
}

TEST_F(WebSocketStitcherTest, DecodedMessagesOfBothDirectionsAreInTheOrderInWhichTheyBegan) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "b", 2));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "d", 4));
  resp_frames_.push_back(MakeFrame(Opcode::kText, true, "a", 1));
  resp_frames_.push_back(MakeFrame(Opcode::kText, true, "c", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 4U);
  EXPECT_EQ(result.records[0].msg.payload, "a");
  EXPECT_EQ(result.records[1].msg.payload, "b");
  EXPECT_EQ(result.records[2].msg.payload, "c");
  EXPECT_EQ(result.records[3].msg.payload, "d");
}

TEST_F(WebSocketStitcherTest, MessageAfterLostBytesSaysSo) {
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "before", 1));
  Frame after = MakeFrame(Opcode::kText, true, "after", 2);
  after.after_gap = true;
  req_frames_.push_back(after);
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "next", 3));
  resp_frames_.push_back(MakeFrame(Opcode::kText, true, "other side", 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 4U);
  EXPECT_FALSE(result.records[0].msg.after_gap);
  EXPECT_EQ(result.records[1].msg.payload, "after");
  EXPECT_TRUE(result.records[1].msg.after_gap);
  EXPECT_FALSE(result.records[2].msg.after_gap);
  EXPECT_FALSE(result.records[3].msg.after_gap);
}

TEST_F(WebSocketStitcherTest, MessageThatLostBytesCutShortSaysSo) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  Frame after = MakeFrame(Opcode::kText, true, "next", 2);
  after.after_gap = true;
  req_frames_.push_back(after);

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_TRUE(result.records[0].msg.removed);
  EXPECT_TRUE(result.records[0].msg.after_gap);
  EXPECT_EQ(result.records[1].msg.payload, "next");
  EXPECT_TRUE(result.records[1].msg.after_gap);
}

TEST_F(WebSocketStitcherTest, LostBytesAreToldByTheNextMessageThatCarriesData) {
  Frame ping = MakeFrame(Opcode::kPing, true, "p", 1);
  ping.after_gap = true;
  req_frames_.push_back(ping);
  req_frames_.push_back(MakeFrame(Opcode::kBinary, true, "data", 2));
  req_frames_.push_back(MakeFrame(Opcode::kBinary, true, "more", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 3U);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kPing);
  EXPECT_FALSE(result.records[0].msg.after_gap);
  EXPECT_TRUE(result.records[1].msg.after_gap);
  EXPECT_FALSE(result.records[2].msg.after_gap);
}

TEST_F(WebSocketStitcherTest, LostBytesAreToldEvenIfTheNextMessageComesLater) {
  // The rest of a message whose first frame was lost: it is not shown.
  Frame rest = MakeFrame(Opcode::kContinuation, true, "rest", 1);
  rest.after_gap = true;
  req_frames_.push_back(rest);
  ASSERT_TRUE(Stitch().records.empty());

  req_frames_.push_back(MakeFrame(Opcode::kBinary, true, "data", 2));
  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_TRUE(result.records[0].msg.after_gap);
}

// What decodes the messages has to know that it does not get all of them.
TEST_F(WebSocketStitcherTest, MessageAfterOneThatIsNotShownSaysSo) {
  // A message without an end, and a frame without a message.
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "not shown", 1));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "one", 2));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "two", 3));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "not shown", 4));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "three", 5));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "four", 6));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 4U);
  EXPECT_EQ(result.error_count, 2);
  EXPECT_TRUE(result.records[0].msg.after_gap);
  EXPECT_FALSE(result.records[1].msg.after_gap);
  EXPECT_TRUE(result.records[2].msg.after_gap);
  EXPECT_FALSE(result.records[3].msg.after_gap);
}

TEST_F(WebSocketStitcherTest, MessagesThatAreNotDecodedAreInTheOrderOfTheirDirections) {
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "b", 2));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "d", 4));
  resp_frames_.push_back(MakeFrame(Opcode::kText, true, "a", 1));
  resp_frames_.push_back(MakeFrame(Opcode::kText, true, "c", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 4U);
  EXPECT_EQ(result.records[0].msg.payload, "b");
  EXPECT_EQ(result.records[1].msg.payload, "d");
  EXPECT_EQ(result.records[2].msg.payload, "a");
  EXPECT_EQ(result.records[3].msg.payload, "c");
}

TEST_F(WebSocketStitcherTest, MessageWithAGapInItIsIncomplete) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  Frame after_gap = MakeFrame(Opcode::kContinuation, true, "lo", 2);
  after_gap.after_gap = true;
  req_frames_.push_back(std::move(after_gap));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "next", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  // The frame after the gap can be of a message that began among the lost bytes.
  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].msg.timestamp_ns, 1U);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kText);
  EXPECT_EQ(result.records[0].msg.payload, "<removed: incomplete>");
  EXPECT_TRUE(result.records[0].msg.removed);
  EXPECT_EQ(result.records[0].msg.payload_size, 3U);
  EXPECT_EQ(result.records[0].msg.fragments, 1U);
  EXPECT_EQ(result.records[1].msg.payload, "next");
  EXPECT_FALSE(result.records[1].msg.removed);
  EXPECT_EQ(result.error_count, 0);
  EXPECT_FALSE(state_.send.partial.has_value());
}

TEST_F(WebSocketStitcherTest, RestOfAMessageWhoseStartWasLostIsDropped) {
  Frame after_gap = MakeFrame(Opcode::kContinuation, false, "x", 1);
  after_gap.after_gap = true;
  req_frames_.push_back(std::move(after_gap));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "y", 2));
  // The lost message ended with the frame before this one.
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "z", 3));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "next", 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "next");
  EXPECT_EQ(result.error_count, 1);
}

TEST_F(WebSocketStitcherTest, MessageWithBytesThatWereNotCapturedIsRemoved) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  Frame incomplete = MakeFrame(Opcode::kContinuation, false, std::string(2, '\0'), 2);
  incomplete.incomplete = true;
  req_frames_.push_back(std::move(incomplete));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "!", 3));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "next", 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].msg.payload, "<removed: incomplete>");
  EXPECT_EQ(result.records[0].msg.payload_size, 6U);
  EXPECT_EQ(result.records[0].msg.fragments, 3U);
  EXPECT_EQ(result.records[1].msg.payload, "next");
  EXPECT_EQ(result.error_count, 0);
}

TEST_F(WebSocketStitcherTest, FramesThatAreNothingButUncapturedBytesAreDropped) {
  // Zeros read as a frame that continues a message, and has no payload.
  Frame zeros = MakeFrame(Opcode::kContinuation, false, "", 1);
  zeros.incomplete = true;
  Frame ping = MakeFrame(Opcode::kPing, true, std::string(4, '\0'), 2);
  ping.incomplete = true;
  req_frames_.push_back(zeros);
  req_frames_.push_back(zeros);
  req_frames_.push_back(std::move(ping));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "next", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "next");
  EXPECT_EQ(result.error_count, 0);
}

TEST_F(WebSocketStitcherTest, ControlFrameThatComesInPiecesIsOneMessage) {
  Frame first = MakeFirstPiece(Opcode::kPing, true, "are", 13, 7);
  Frame second = MakeNextPiece(first, " you", false);
  Frame third = MakeNextPiece(second, " there", true);
  req_frames_.push_back(first);
  req_frames_.push_back(second);

  // The frame is no message before all of it arrived.
  RecordsWithErrorCount<Record> result = Stitch();
  EXPECT_TRUE(result.records.empty());

  req_frames_.push_back(third);
  result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.error_count, 0);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kPing);
  EXPECT_EQ(result.records[0].msg.payload, "are you there");
  EXPECT_EQ(result.records[0].msg.payload_size, 13U);
  EXPECT_EQ(result.records[0].msg.fragments, 1U);
  EXPECT_EQ(result.records[0].msg.timestamp_ns, 7U);
  EXPECT_EQ(result.records[0].msg.end_timestamp_ns, 9U);
  EXPECT_FALSE(result.records[0].msg.removed);
}

TEST_F(WebSocketStitcherTest, ControlFrameInPiecesBetweenTheFramesOfAMessage) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  Frame first = MakeFirstPiece(Opcode::kPing, true, "p", 4, 2);
  req_frames_.push_back(first);
  req_frames_.push_back(MakeNextPiece(first, "ing", true));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "lo", 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.error_count, 0);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kPing);
  EXPECT_EQ(result.records[0].msg.payload, "ping");
  EXPECT_EQ(result.records[1].msg.payload, "Hello");
  EXPECT_EQ(result.records[1].msg.fragments, 2U);
}

TEST_F(WebSocketStitcherTest, ControlFramesOfTheTwoDirectionsDoNotMix) {
  Frame ping = MakeFirstPiece(Opcode::kPing, true, "pi", 4, 1);
  Frame pong = MakeFirstPiece(Opcode::kPong, true, "po", 4, 2);
  req_frames_.push_back(ping);
  resp_frames_.push_back(pong);
  EXPECT_TRUE(Stitch().records.empty());

  resp_frames_.push_back(MakeNextPiece(pong, "ng", true));
  req_frames_.push_back(MakeNextPiece(ping, "ng", true));
  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].msg.type, message_type_t::kRequest);
  EXPECT_EQ(result.records[0].msg.payload, "ping");
  EXPECT_EQ(result.records[1].msg.type, message_type_t::kResponse);
  EXPECT_EQ(result.records[1].msg.payload, "pong");
}

TEST_F(WebSocketStitcherTest, RestOfAControlFrameWithoutItsBeginningIsDropped) {
  Frame first = MakeFirstPiece(Opcode::kPing, true, "pi", 4, 1);
  req_frames_.push_back(MakeNextPiece(first, "ng", true));
  req_frames_.push_back(MakeFrame(Opcode::kPong, true, "next", 5));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.error_count, 0);
  EXPECT_EQ(result.records[0].msg.payload, "next");
}

TEST_F(WebSocketStitcherTest, ControlFrameWhoseEndWasLostIsForgotten) {
  Frame first = MakeFirstPiece(Opcode::kPing, true, "pi", 4, 1);
  req_frames_.push_back(first);
  // The frame that follows the lost bytes begins anew.
  Frame next = MakeFirstPiece(Opcode::kPong, true, "po", 4, 5);
  next.after_gap = true;
  req_frames_.push_back(next);
  req_frames_.push_back(MakeNextPiece(next, "ng", true));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kPong);
  EXPECT_EQ(result.records[0].msg.payload, "pong");
  EXPECT_FALSE(state_.send.control.has_value());
}

TEST_F(WebSocketStitcherTest, ControlFrameDoesNotGoOnBehindLostBytes) {
  Frame first = MakeFirstPiece(Opcode::kPing, true, "pi", 4, 1);
  req_frames_.push_back(first);
  Frame next = MakeFrame(Opcode::kText, true, "text", 5);
  next.after_gap = true;
  req_frames_.push_back(next);
  req_frames_.push_back(MakeNextPiece(first, "ng", true));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kText);
  EXPECT_EQ(result.records[0].msg.payload, "text");
}

TEST_F(WebSocketStitcherTest, ControlFrameThatFollowsOneWhoseEndWasLostIsItsOwn) {
  Frame lost = MakeFirstPiece(Opcode::kPing, true, "pi", 4, 1);
  req_frames_.push_back(lost);
  req_frames_.push_back(MakeFrame(Opcode::kPong, true, "pong", 5));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.opcode, Opcode::kPong);
  EXPECT_EQ(result.records[0].msg.payload, "pong");
}

TEST_F(WebSocketStitcherTest, ControlFrameThatComesInPiecesIsNotShownIfBytesWereLost) {
  // Bytes of the frame were lost between its pieces.
  Frame first = MakeFirstPiece(Opcode::kPing, true, "ar", 13, 1);
  Frame rest = MakeNextPiece(first, "there", true);
  rest.incomplete = true;
  req_frames_.push_back(first);
  req_frames_.push_back(rest);
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "next", 5));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.error_count, 0);
  EXPECT_EQ(result.records[0].msg.payload, "next");
}

TEST_F(WebSocketStitcherTest, NoPieceOfAControlFrameIsShown) {
  Frame first = MakeFirstPiece(Opcode::kPong, true, "a", 20, 1);
  Frame second = MakeNextPiece(first, "b", false);
  second.incomplete = true;
  Frame third = MakeNextPiece(second, "c", true);
  third.incomplete = false;
  resp_frames_.push_back(first);
  resp_frames_.push_back(second);
  resp_frames_.push_back(third);

  RecordsWithErrorCount<Record> result = Stitch();

  EXPECT_TRUE(result.records.empty());
  EXPECT_EQ(result.error_count, 0);
}

TEST_F(WebSocketStitcherTest, PiecesOfAControlFrameLeaveTheMessageAroundThemAlone) {
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  Frame first = MakeFirstPiece(Opcode::kPing, true, "p", 4, 2);
  Frame rest = MakeNextPiece(first, "ng", true);
  rest.incomplete = true;
  req_frames_.push_back(first);
  req_frames_.push_back(rest);
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "lo", 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.error_count, 0);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
  EXPECT_FALSE(result.records[0].msg.removed);
  EXPECT_EQ(result.records[0].msg.fragments, 2U);
}

TEST_F(WebSocketStitcherTest, PieceThatTellsOfLostBytesMakesItsMessageIncomplete) {
  Frame first = MakeFirstPiece(Opcode::kBinary, true, "ab", 6, 1);
  Frame rest = MakeNextPiece(first, "ef", true);
  rest.incomplete = true;
  req_frames_.push_back(first);
  req_frames_.push_back(rest);
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "next", 5));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.error_count, 0);
  EXPECT_TRUE(result.records[0].msg.removed);
  EXPECT_EQ(result.records[0].msg.payload, "<removed: incomplete>");
  EXPECT_EQ(result.records[0].msg.payload_size, 6U);
  EXPECT_EQ(result.records[0].msg.fragments, 1U);
  EXPECT_FALSE(result.records[0].msg.after_gap);
  EXPECT_EQ(result.records[1].msg.payload, "next");
  EXPECT_FALSE(result.records[1].msg.after_gap);
}

TEST_F(WebSocketStitcherTest, GapBetweenMessagesIsNoError) {
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "one", 1));
  Frame after_gap = MakeFrame(Opcode::kText, true, "two", 2);
  after_gap.after_gap = true;
  req_frames_.push_back(std::move(after_gap));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[1].msg.payload, "two");
  EXPECT_EQ(result.error_count, 0);
}

TEST_F(WebSocketStitcherTest, FrameThatComesInPiecesIsOneFragment) {
  Frame first = MakeFirstPiece(Opcode::kText, false, "H", 3, 1);
  Frame second = MakeNextPiece(first, "e", false);
  req_frames_.push_back(first);
  req_frames_.push_back(second);
  EXPECT_TRUE(Stitch().records.empty());

  req_frames_.push_back(MakeNextPiece(second, "l", true));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "lo", 9));
  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
  EXPECT_EQ(result.records[0].msg.payload_size, 5U);
  EXPECT_EQ(result.records[0].msg.fragments, 2U);
  EXPECT_EQ(result.records[0].msg.timestamp_ns, 1U);
  EXPECT_EQ(result.records[0].msg.end_timestamp_ns, 9U);
  EXPECT_EQ(result.error_count, 0);
}

TEST_F(WebSocketStitcherTest, MessageEndsWithTheLastPieceOfItsLastFrame) {
  Frame first = MakeFirstPiece(Opcode::kText, true, "Hel", 5, 1);
  req_frames_.push_back(first);
  EXPECT_TRUE(Stitch().records.empty());
  ASSERT_TRUE(state_.send.partial.has_value());

  req_frames_.push_back(MakeNextPiece(first, "lo", true));
  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
  EXPECT_EQ(result.records[0].msg.fragments, 1U);
  EXPECT_FALSE(state_.send.partial.has_value());
}

TEST_F(WebSocketStitcherTest, PiecesOfAFrameWithoutAMessageAreDropped) {
  Frame first = MakeFirstPiece(Opcode::kContinuation, true, "x", 2, 1);
  req_frames_.push_back(first);
  req_frames_.push_back(MakeNextPiece(first, "y", true));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "next", 5));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "next");
  EXPECT_EQ(result.error_count, 1);
}

TEST_F(WebSocketStitcherTest, RawFramesCarrySubprotocol) {
  state_.global.subprotocol = "graphql-transport-ws";
  req_frames_.push_back(MakeFrame(Opcode::kText, true, R"({"type":"ping"})", 1));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].kind, RecordKind::kFrame);
  EXPECT_EQ(result.records[0].subprotocol, "graphql-transport-ws");
}

TEST_F(WebSocketStitcherTest, RawFramesCarryRequestPath) {
  state_.global.path = "/echo?room=1";
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "hi", 1));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].req_path, "/echo?room=1");
}

TEST_F(WebSocketStitcherTest, K8sExecSessionIsDecoded) {
  state_.global.subprotocol = "v5.channel.k8s.io";
  state_.global.path = "/api/v1/namespaces/ns/pods/pod/exec?command=hostname&stdout=true";
  resp_frames_.push_back(MakeFrame(Opcode::kBinary, true, "\x01pod\n", 1));
  resp_frames_.push_back(
      MakeFrame(Opcode::kBinary, true, "\x03{\"metadata\":{},\"status\":\"Success\"}", 2));
  resp_frames_.push_back(MakeFrame(Opcode::kClose, true, "\x03\xe8", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].kind, RecordKind::kExec);
  EXPECT_EQ(result.records[0].msg.payload, "hostname");
  EXPECT_EQ(result.records[1].kind, RecordKind::kExit);
  EXPECT_EQ(result.records[1].output, "pod\n");
  EXPECT_EQ(result.records[1].subprotocol, "v5.channel.k8s.io");
  EXPECT_EQ(result.records[1].req_path,
            "/api/v1/namespaces/ns/pods/pod/exec?command=hostname&stdout=true");
  EXPECT_TRUE(resp_frames_.empty());
}

TEST_F(WebSocketStitcherTest, K8sSessionClosedWithoutStatusIsFlushedOnce) {
  state_.global.subprotocol = "v5.channel.k8s.io";
  state_.global.path = "/api/v1/namespaces/ns/pods/pod/exec?command=hostname&stdout=true";
  state_.global.conn_closed = true;
  resp_frames_.push_back(MakeFrame(Opcode::kBinary, true, "\x01pod\n", 7));

  RecordsWithErrorCount<Record> first = Stitch();
  ASSERT_EQ(first.records.size(), 1U);
  EXPECT_EQ(first.records[0].kind, RecordKind::kExec);

  RecordsWithErrorCount<Record> second = Stitch();
  ASSERT_EQ(second.records.size(), 1U);
  EXPECT_EQ(second.records[0].kind, RecordKind::kExit);
  EXPECT_EQ(second.records[0].msg.payload, "");
  EXPECT_EQ(second.records[0].msg.timestamp_ns, 7U);
  EXPECT_EQ(second.records[0].output, "pod\n");
  EXPECT_EQ(second.records[0].subprotocol, "v5.channel.k8s.io");

  EXPECT_TRUE(Stitch().records.empty());
}

TEST_F(WebSocketStitcherTest, K8sSessionWithStatusIsNotFlushedAgain) {
  state_.global.subprotocol = "v5.channel.k8s.io";
  state_.global.path = "/api/v1/namespaces/ns/pods/pod/exec?command=hostname&stdout=true";
  state_.global.conn_closed = true;
  resp_frames_.push_back(MakeFrame(Opcode::kBinary, true, "\x01pod\n", 1));
  resp_frames_.push_back(
      MakeFrame(Opcode::kBinary, true, "\x03{\"metadata\":{},\"status\":\"Success\"}", 2));

  ASSERT_EQ(Stitch().records.size(), 2U);
  EXPECT_TRUE(Stitch().records.empty());
  EXPECT_TRUE(Stitch().records.empty());
}

// "Hello" as the first and as the second compressed message of a direction (RFC 7692, sections
// 7.2.3.1 and 7.2.3.2). The second one cannot be inflated without the first.
constexpr std::string_view kHello("\xf2\x48\xcd\xc9\xc9\x07\x00", 7);
constexpr std::string_view kHelloAgain("\xf2\x00\x11\x00\x00", 5);
constexpr uint8_t kRsv1 = 0x4;
constexpr char kRemoved[] = "<removed: compressed>";

class WebSocketReconstructionTest : public WebSocketStitcherTest {
 protected:
  WebSocketReconstructionTest() { state_.global.extensions = "permessage-deflate"; }

  static Frame Compressed(std::string_view payload, uint64_t timestamp_ns) {
    return MakeFrame(Opcode::kText, true, std::string(payload), timestamp_ns, kRsv1);
  }
};

TEST_F(WebSocketReconstructionTest, RequestAndResponseBecomeOneRecord) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  state_.global.path = "/devtools/browser";
  req_frames_.push_back(MakeFrame(Opcode::kText, true, R"({"id":1,"method":"m"})", 1));
  resp_frames_.push_back(MakeFrame(Opcode::kText, true, R"({"method":"event"})", 2));
  resp_frames_.push_back(MakeFrame(Opcode::kText, false, R"({"id":1,)", 3));
  resp_frames_.push_back(MakeFrame(Opcode::kContinuation, true, R"("result":true})", 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].kind, RecordKind::kFrame);
  EXPECT_EQ(result.records[0].msg.payload, R"({"method":"event"})");
  EXPECT_EQ(result.records[1].kind, RecordKind::kCall);
  EXPECT_EQ(result.records[1].msg.type, message_type_t::kRequest);
  EXPECT_EQ(result.records[1].msg.timestamp_ns, 1U);
  EXPECT_EQ(result.records[1].msg.payload, R"({"id":1,"method":"m"})");
  EXPECT_EQ(result.records[1].output, R"({"id":1,"result":true})");
  EXPECT_EQ(result.records[1].output_size, 22U);
  EXPECT_EQ(result.records[1].req_path, "/devtools/browser");
}

TEST_F(WebSocketReconstructionTest, RequestThatWaitsIsRecordedAfterTheConnectionClosed) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  req_frames_.push_back(MakeFrame(Opcode::kText, true, R"({"id":1,"method":"m"})", 1));
  EXPECT_TRUE(Stitch().records.empty());

  state_.global.conn_closed = true;
  EXPECT_TRUE(Stitch().records.empty());
  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].kind, RecordKind::kFrame);
  EXPECT_EQ(result.records[0].msg.payload, R"({"id":1,"method":"m"})");
  EXPECT_TRUE(Stitch().records.empty());
}

TEST_F(WebSocketReconstructionTest, RequestAndResponseStayTwoRecordsByDefault) {
  req_frames_.push_back(MakeFrame(Opcode::kText, true, R"({"id":1,"method":"m"})", 1));
  resp_frames_.push_back(MakeFrame(Opcode::kText, true, R"({"id":1,"result":true})", 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].kind, RecordKind::kFrame);
  EXPECT_EQ(result.records[1].kind, RecordKind::kFrame);
}

TEST_F(WebSocketReconstructionTest, SpdyConnectionInTheMessagesIsDecoded) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  state_.global.subprotocol = "SPDY/3.1+portforward.k8s.io";
  state_.global.path = "/api/v1/namespaces/default/pods/web/portforward";
  req_frames_.push_back(
      MakeFrame(Opcode::kBinary, true, testing::SpdySynStream(1, testing::kErrorStreamHeaders), 1));
  req_frames_.push_back(
      MakeFrame(Opcode::kBinary, true, testing::SpdySynStream(3, testing::kDataStreamHeaders), 2));
  req_frames_.push_back(MakeFrame(Opcode::kBinary, true, testing::SpdyDataFrame(3, "ping"), 3));
  resp_frames_.push_back(MakeFrame(Opcode::kBinary, true,
                                   testing::SpdyDataFrame(3, "pong", testing::kSpdyFlagFin), 4));
  req_frames_.push_back(
      MakeFrame(Opcode::kBinary, true, testing::SpdyDataFrame(3, "", testing::kSpdyFlagFin), 5));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 3U);
  EXPECT_EQ(result.records[0].kind, RecordKind::kStream);
  EXPECT_EQ(result.records[0].msg.payload, "port: 80\nrequestid: 0\nstreamtype: error");
  EXPECT_EQ(result.records[1].kind, RecordKind::kStream);
  EXPECT_EQ(result.records[1].msg.payload, "port: 80\nrequestid: 0\nstreamtype: data");
  EXPECT_EQ(result.records[2].kind, RecordKind::kData);
  EXPECT_EQ(result.records[2].msg.timestamp_ns, 3U);
  EXPECT_EQ(result.records[2].msg.payload, "ping");
  EXPECT_EQ(result.records[2].output, "pong");
  EXPECT_EQ(result.records[2].subprotocol, "SPDY/3.1+portforward.k8s.io");
  EXPECT_EQ(result.records[2].req_path, "/api/v1/namespaces/default/pods/web/portforward");
  EXPECT_EQ(result.error_count, 0);
}

TEST_F(WebSocketReconstructionTest, SpdyConnectionIsNotDecodedByDefault) {
  state_.global.subprotocol = "SPDY/3.1+portforward.k8s.io";
  const std::string frame = testing::SpdyDataFrame(3, "ping");
  req_frames_.push_back(MakeFrame(Opcode::kBinary, true, frame, 1));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].kind, RecordKind::kFrame);
  EXPECT_EQ(result.records[0].msg.payload, frame);
}

TEST_F(WebSocketReconstructionTest, CompressedMessagesAreInflated) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  req_frames_.push_back(Compressed(kHello, 1));
  req_frames_.push_back(Compressed(kHelloAgain, 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  for (const Record& record : result.records) {
    EXPECT_TRUE(record.msg.compressed);
    EXPECT_EQ(record.msg.payload, "Hello");
    EXPECT_EQ(record.msg.payload_size, 5U);
    EXPECT_EQ(record.msg.fragments, 1U);
  }
  EXPECT_EQ(result.error_count, 0);
}

TEST_F(WebSocketReconstructionTest, WindowLastsFromOneCallToTheNext) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  req_frames_.push_back(Compressed(kHello, 1));
  ASSERT_EQ(Stitch().records.size(), 1U);

  req_frames_.push_back(Compressed(kHelloAgain, 2));
  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
}

TEST_F(WebSocketReconstructionTest, FragmentsOfACompressedMessageAreInflated) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  req_frames_.push_back(
      MakeFrame(Opcode::kText, false, std::string(kHello.substr(0, 3)), 1, kRsv1));
  RecordsWithErrorCount<Record> first = Stitch();
  EXPECT_TRUE(first.records.empty());

  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, std::string(kHello.substr(3)), 2));
  RecordsWithErrorCount<Record> second = Stitch();

  ASSERT_EQ(second.records.size(), 1U);
  EXPECT_EQ(second.records[0].msg.payload, "Hello");
  EXPECT_EQ(second.records[0].msg.payload_size, 5U);
  EXPECT_EQ(second.records[0].msg.fragments, 2U);
  EXPECT_EQ(second.records[0].msg.timestamp_ns, 1U);
}

TEST_F(WebSocketReconstructionTest, PiecesOfACompressedFrameAreInflated) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  Frame first = MakeFirstPiece(Opcode::kText, true, std::string(kHello.substr(0, 3)), kHello.size(),
                               1, kRsv1);
  req_frames_.push_back(first);
  EXPECT_TRUE(Stitch().records.empty());

  req_frames_.push_back(MakeNextPiece(first, std::string(kHello.substr(3)), true));
  req_frames_.push_back(Compressed(kHelloAgain, 5));
  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
  EXPECT_EQ(result.records[0].msg.payload_size, 5U);
  EXPECT_EQ(result.records[0].msg.fragments, 1U);
  EXPECT_EQ(result.records[1].msg.payload, "Hello");
}

TEST_F(WebSocketReconstructionTest, EachDirectionHasItsOwnWindow) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  req_frames_.push_back(Compressed(kHello, 1));
  resp_frames_.push_back(Compressed(kHello, 2));
  req_frames_.push_back(Compressed(kHelloAgain, 3));
  resp_frames_.push_back(Compressed(kHelloAgain, 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 4U);
  for (const Record& record : result.records) {
    EXPECT_EQ(record.msg.payload, "Hello");
  }
}

TEST_F(WebSocketReconstructionTest, MessagesThatAreNotCompressedPassInBetween) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  req_frames_.push_back(Compressed(kHello, 1));
  req_frames_.push_back(MakeFrame(Opcode::kText, true, "plain", 2));
  req_frames_.push_back(MakeFrame(Opcode::kPing, true, "p", 3));
  req_frames_.push_back(Compressed(kHelloAgain, 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 4U);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
  EXPECT_EQ(result.records[1].msg.payload, "plain");
  EXPECT_FALSE(result.records[1].msg.compressed);
  EXPECT_EQ(result.records[2].msg.payload, "p");
  EXPECT_EQ(result.records[3].msg.payload, "Hello");
}

TEST_F(WebSocketReconstructionTest, NothingIsInflatedUnlessMessagesAreReconstructed) {
  req_frames_.push_back(Compressed(kHello, 1));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, kRemoved);
  EXPECT_EQ(result.records[0].msg.payload_size, kHello.size());
  EXPECT_EQ(state_.send.inflater, nullptr);
}

TEST_F(WebSocketReconstructionTest, NothingIsInflatedWithoutTheExtension) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  state_.global.extensions = "";
  req_frames_.push_back(Compressed(kHello, 1));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, kRemoved);
}

TEST_F(WebSocketReconstructionTest, MessagesAfterAGapAreNotInflated) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  req_frames_.push_back(Compressed(kHello, 1));
  Frame after_gap = Compressed(kHello, 2);
  after_gap.after_gap = true;
  req_frames_.push_back(std::move(after_gap));
  req_frames_.push_back(Compressed(kHello, 3));
  resp_frames_.push_back(Compressed(kHello, 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 4U);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
  EXPECT_EQ(result.records[1].msg.payload, kRemoved);
  EXPECT_EQ(result.records[1].msg.payload_size, kHello.size());
  EXPECT_EQ(result.records[2].msg.payload, kRemoved);
  // The other direction lost nothing.
  EXPECT_EQ(result.records[3].msg.payload, "Hello");
  EXPECT_EQ(result.error_count, 0);
  EXPECT_EQ(state_.send.inflater, nullptr);
}

TEST_F(WebSocketReconstructionTest, MessageWithBytesThatWereNotCapturedIsNotInflated) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  Frame incomplete = Compressed(kHello, 1);
  incomplete.incomplete = true;
  req_frames_.push_back(std::move(incomplete));
  req_frames_.push_back(Compressed(kHello, 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].msg.payload, "<removed: incomplete>");
  EXPECT_EQ(result.records[0].msg.payload_size, kHello.size());
  EXPECT_TRUE(result.records[0].msg.compressed);
  // The window of the direction is unknown from here on.
  EXPECT_EQ(result.records[1].msg.payload, kRemoved);
}

TEST_F(WebSocketReconstructionTest, WithoutContextTakeoverEachMessageIsInflatedOnItsOwn) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  state_.global.extensions = "permessage-deflate; client_no_context_takeover";
  req_frames_.push_back(Compressed(kHello, 1));
  // Needs a window that it does not get.
  req_frames_.push_back(Compressed(kHelloAgain, 2));
  Frame after_gap = Compressed(kHello, 3);
  after_gap.after_gap = true;
  req_frames_.push_back(std::move(after_gap));
  req_frames_.push_back(Compressed(kHello, 4));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 4U);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
  EXPECT_EQ(result.records[1].msg.payload, kRemoved);
  EXPECT_EQ(result.records[2].msg.payload, "Hello");
  EXPECT_EQ(result.records[3].msg.payload, "Hello");
}

TEST_F(WebSocketReconstructionTest, ContextTakeoverIsPerDirection) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  state_.global.extensions = "permessage-deflate; client_no_context_takeover";
  resp_frames_.push_back(Compressed(kHello, 1));
  resp_frames_.push_back(Compressed(kHelloAgain, 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].msg.payload, "Hello");
  EXPECT_EQ(result.records[1].msg.payload, "Hello");
}

TEST_F(WebSocketReconstructionTest, FrameThatWasCutIsNotInflated) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  Frame cut = Compressed(kHello, 1);
  cut.payload_length = 100;
  req_frames_.push_back(std::move(cut));
  req_frames_.push_back(Compressed(kHello, 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].msg.payload, kRemoved);
  EXPECT_EQ(result.records[0].msg.payload_size, 100U);
  EXPECT_EQ(result.records[1].msg.payload, kRemoved);
}

TEST_F(WebSocketReconstructionTest, BytesThatAreNotDeflatedAreRemoved) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  req_frames_.push_back(Compressed("\xff\xff\xff", 1));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, kRemoved);
  EXPECT_EQ(result.records[0].msg.payload_size, 3U);
}

TEST_F(WebSocketReconstructionTest, MessageThatEndsInsideADeflateBlockIsRemoved) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  // A block of five bytes that are not compressed (RFC 1951, section 3.2.4), of which three are
  // there. All that is there can be inflated.
  const std::string payload("\x00\x05\x00\xfa\xffHel", 8);
  req_frames_.push_back(Compressed(payload, 1));
  req_frames_.push_back(Compressed(kHello, 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  EXPECT_EQ(result.records[0].msg.payload, kRemoved);
  EXPECT_EQ(result.records[0].msg.payload_size, payload.size());
  EXPECT_EQ(result.records[1].msg.payload, kRemoved);
}

TEST_F(WebSocketReconstructionTest, MessagesAfterAFrameWithoutAMessageAreNotInflated) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  // Whether the message that the frame belongs to was compressed is not known.
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "lo", 1));
  req_frames_.push_back(Compressed(kHello, 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, kRemoved);
  EXPECT_EQ(result.error_count, 1);
}

TEST_F(WebSocketReconstructionTest, MessagesAfterOneWithoutAnEndAreNotInflated) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  // What there is of the first message ends where a block of deflate does.
  const std::string first = std::string(kHello) + std::string("\x00\x00\xff\xff", 4);
  req_frames_.push_back(MakeFrame(Opcode::kText, false, first, 1, kRsv1));
  req_frames_.push_back(Compressed(kHelloAgain, 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, kRemoved);
  EXPECT_TRUE(result.records[0].msg.after_gap);
  EXPECT_EQ(result.error_count, 1);
}

TEST_F(WebSocketReconstructionTest, InflatedPayloadIsCappedAtLimit) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 3);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 3);
  req_frames_.push_back(Compressed(kHello, 1));
  req_frames_.push_back(Compressed(kHelloAgain, 2));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 2U);
  for (const Record& record : result.records) {
    EXPECT_EQ(record.msg.payload, "Hel");
    EXPECT_EQ(record.msg.payload_size, 5U);
  }
}

TEST_F(WebSocketReconstructionTest, ReassembledPayloadIsKeptUpToTheReconstructionLimit) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, 4);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, 6);
  req_frames_.push_back(MakeFrame(Opcode::kText, false, "Hel", 1));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, false, "lo", 2));
  req_frames_.push_back(MakeFrame(Opcode::kContinuation, true, "!!", 3));

  RecordsWithErrorCount<Record> result = Stitch();

  ASSERT_EQ(result.records.size(), 1U);
  EXPECT_EQ(result.records[0].msg.payload, "Hello!");
  EXPECT_EQ(result.records[0].msg.payload_size, 7U);
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
