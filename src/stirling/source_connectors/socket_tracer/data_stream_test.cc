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

#include "src/stirling/source_connectors/socket_tracer/data_stream.h"

#include <algorithm>
#include <random>
#include <utility>
#include <vector>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/metrics.h"
#include "src/stirling/source_connectors/socket_tracer/testing/event_generator.h"
#include "src/stirling/testing/common.h"

namespace px {
namespace stirling {

namespace http = protocols::http;
namespace mysql = protocols::mysql;

using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::SizeIs;

using testing::kHTTPIncompleteResp;
using testing::kHTTPReq0;
using testing::kHTTPReq1;
using testing::kHTTPReq2;
using testing::kHTTPResp0;

class DataStreamTest : public ::testing::Test {
 protected:
  DataStreamTest() : event_gen_(&mock_clock_) {}

  void TearDown() override {
    TestOnlyResetMetricsRegistry();
    SocketTracerMetrics::TestOnlyResetProtocolMetrics(kProtocolHTTP, kSSLNone);
    SocketTracerMetrics::TestOnlyResetProtocolMetrics(kProtocolHTTP, kSSLUnspecified);
    SocketTracerMetrics::TestOnlyResetProtocolMetrics(kProtocolWebSocket, kSSLNone);
  }

  std::chrono::steady_clock::time_point now() {
    return testing::NanosToTimePoint(mock_clock_.now());
  }

  // An event that stands for bytes of a server that were not captured.
  std::unique_ptr<SocketDataEvent> UncapturedRecvEvent() {
    std::unique_ptr<SocketDataEvent> event =
        event_gen_.InitRecvEvent<kProtocolHTTP>(std::string(21, '\0'));
    event->filler = true;
    return event;
  }

  testing::MockClock mock_clock_;
  testing::EventGenerator event_gen_;
};

TEST_F(DataStreamTest, LostEvent) {
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> req3 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> req4 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> req5 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  protocols::http::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolHTTP);

  // Start off with no lost events.
  stream.AddData(std::move(req0));
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  auto frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_THAT(frames[0], SizeIs(1));

  // Now add some lost events - should get skipped over.
  PX_UNUSED(req1);  // Lost event.
  stream.AddData(std::move(req2));
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_THAT(frames[0], SizeIs(2));

  // Some more requests, and another lost request (this time undetectable).
  stream.AddData(std::move(req3));
  PX_UNUSED(req4);
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_THAT(frames[0], SizeIs(3));

  // Now the lost event should be detected.
  stream.AddData(std::move(req5));
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_THAT(frames[0], SizeIs(4));

  EXPECT_EQ(
      req1->msg.size() + req4->msg.size(),
      SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLNone).data_loss_bytes.Value());
  EXPECT_EQ(0, SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLUnspecified)
                   .data_loss_bytes.Value());
}

TEST_F(DataStreamTest, ProtocolLearnsOfLostBytes) {
  namespace websocket = protocols::websocket;
  // A masked text frame.
  const std::string frame("\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58", 11);
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(frame);
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(frame);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(frame);
  std::unique_ptr<SocketDataEvent> req3 = event_gen_.InitSendEvent<kProtocolHTTP>(frame);
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);

  stream.AddData(std::move(req0));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kRequest,
                                                                        &state);
  PX_UNUSED(req1);  // Lost event.
  stream.AddData(std::move(req2));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kRequest,
                                                                        &state);
  stream.AddData(std::move(req3));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kRequest,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(3));
  EXPECT_FALSE(frames[0].after_gap);
  EXPECT_TRUE(frames[1].after_gap);
  EXPECT_FALSE(frames[2].after_gap);
}

TEST_F(DataStreamTest, ProtocolLearnsOfBytesThatWereNotCaptured) {
  namespace websocket = protocols::websocket;
  // Binary frames of a server. Of the 20 bytes of payload of the second one, the last 15 were
  // not captured.
  const std::string whole("\x82\x05Hello", 7);
  const std::string head("\x82\x14Hello", 7);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(whole);
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(head);
  std::unique_ptr<SocketDataEvent> filler =
      event_gen_.InitRecvEvent<kProtocolHTTP>(std::string(15, '\0'));
  filler->filler = true;
  std::unique_ptr<SocketDataEvent> resp2 = event_gen_.InitRecvEvent<kProtocolHTTP>(whole);
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(resp0));
  stream.AddData(std::move(resp1));
  stream.AddData(std::move(filler));
  stream.AddData(std::move(resp2));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(3));
  EXPECT_FALSE(frames[0].incomplete);
  EXPECT_TRUE(frames[1].incomplete);
  EXPECT_EQ(frames[1].payload_length, 20U);
  EXPECT_FALSE(frames[2].incomplete);
}

TEST_F(DataStreamTest, FramesAmongBytesThatWereNotCapturedAreLost) {
  namespace websocket = protocols::websocket;
  // Binary frames of a server, of which the ones in the middle were not captured.
  const std::string whole("\x82\x05Hello", 7);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(whole);
  std::unique_ptr<SocketDataEvent> filler =
      event_gen_.InitRecvEvent<kProtocolHTTP>(std::string(21, '\0'));
  filler->filler = true;
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(whole);
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(resp0));
  stream.AddData(std::move(filler));
  stream.AddData(std::move(resp1));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  EXPECT_FALSE(frames[0].after_gap);
  EXPECT_EQ(frames[1].payload, "Hello");
  EXPECT_TRUE(frames[1].after_gap);
  EXPECT_FALSE(frames[1].incomplete);
}

TEST_F(DataStreamTest, BytesAfterTheOnesThatWereNotCapturedAreNotTakenForThem) {
  namespace websocket = protocols::websocket;
  // A binary frame of a server, bytes that were not captured, and a frame that begins with a zero:
  // it continues a message with "Hello". The frame after it ends the message.
  const std::string whole("\x82\x05Hello", 7);
  const std::string continuation("\x00\x05Hello\x80\x00", 9);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(whole);
  std::unique_ptr<SocketDataEvent> filler =
      event_gen_.InitRecvEvent<kProtocolHTTP>(std::string(21, '\0'));
  filler->filler = true;
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(continuation);
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(resp0));
  stream.AddData(std::move(filler));
  stream.AddData(std::move(resp1));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(3));
  EXPECT_EQ(frames[1].opcode, websocket::Opcode::kContinuation);
  EXPECT_FALSE(frames[1].fin);
  EXPECT_EQ(frames[1].payload, "Hello");
  EXPECT_TRUE(frames[1].after_gap);
  EXPECT_FALSE(frames[1].incomplete);
  EXPECT_TRUE(frames[2].fin);
}

TEST_F(DataStreamTest, FramesAroundALateFrameAreNotAfterAGap) {
  namespace websocket = protocols::websocket;
  std::unique_ptr<SocketDataEvent> first = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x03One");
  std::unique_ptr<SocketDataEvent> late = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x03Two");
  std::unique_ptr<SocketDataEvent> early = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82");
  std::unique_ptr<SocketDataEvent> last = event_gen_.InitRecvEvent<kProtocolHTTP>("\x05Three");
  websocket::StateWrapper state{};

  // The header behind the gap is not there in full, so that nothing of it is parsed yet.
  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(first));
  stream.AddData(std::move(early));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);
  stream.AddData(std::move(late));
  stream.AddData(std::move(last));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(3));
  EXPECT_EQ(frames[0].payload, "One");
  EXPECT_EQ(frames[1].payload, "Two");
  EXPECT_EQ(frames[2].payload, "Three");
  for (const websocket::Frame& frame : frames) {
    EXPECT_FALSE(frame.after_gap);
    EXPECT_FALSE(frame.incomplete);
  }
}

TEST_F(DataStreamTest, AFrameWhoseEndIsLateIsWhole) {
  namespace websocket = protocols::websocket;
  std::unique_ptr<SocketDataEvent> begin = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x06One");
  std::unique_ptr<SocketDataEvent> end = event_gen_.InitRecvEvent<kProtocolHTTP>("Two");
  std::unique_ptr<SocketDataEvent> early = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82");
  std::unique_ptr<SocketDataEvent> last = event_gen_.InitRecvEvent<kProtocolHTTP>("\x05Three");
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(begin));
  stream.AddData(std::move(early));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);
  stream.AddData(std::move(end));
  stream.AddData(std::move(last));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  // A frame is parsed as it arrives, here in two parts.
  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(3));
  EXPECT_EQ(frames[0].payload, "One");
  EXPECT_FALSE(frames[0].last);
  EXPECT_EQ(frames[1].payload, "Two");
  EXPECT_FALSE(frames[1].first);
  EXPECT_TRUE(frames[1].last);
  EXPECT_EQ(frames[2].payload, "Three");
  for (const websocket::Frame& frame : frames) {
    EXPECT_FALSE(frame.after_gap);
    EXPECT_FALSE(frame.incomplete);
  }
}

TEST_F(DataStreamTest, AFrameBehindAGapThatStaysIsAfterAGap) {
  namespace websocket = protocols::websocket;
  std::unique_ptr<SocketDataEvent> first = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x03One");
  event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x03Two");  // Lost.
  std::unique_ptr<SocketDataEvent> early = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82");
  std::unique_ptr<SocketDataEvent> last = event_gen_.InitRecvEvent<kProtocolHTTP>("\x05Three");
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(first));
  stream.AddData(std::move(early));
  for (int i = 0; i < 3; ++i) {
    stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                          &state);
  }
  stream.AddData(std::move(last));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  EXPECT_EQ(frames[0].payload, "One");
  EXPECT_FALSE(frames[0].after_gap);
  EXPECT_EQ(frames[1].payload, "Three");
  EXPECT_TRUE(frames[1].after_gap);
}

TEST_F(DataStreamTest, APayloadWhoseHeaderIsLateIsAFrame) {
  namespace websocket = protocols::websocket;
  std::unique_ptr<SocketDataEvent> first = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x03One");
  std::unique_ptr<SocketDataEvent> late = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x03");
  std::unique_ptr<SocketDataEvent> early = event_gen_.InitRecvEvent<kProtocolHTTP>("Two");
  std::unique_ptr<SocketDataEvent> last = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05Three");
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(first));
  stream.AddData(std::move(early));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);
  stream.AddData(std::move(late));
  stream.AddData(std::move(last));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(3));
  EXPECT_EQ(frames[0].payload, "One");
  EXPECT_EQ(frames[1].payload, "Two");
  EXPECT_EQ(frames[2].payload, "Three");
  for (const websocket::Frame& frame : frames) {
    EXPECT_FALSE(frame.after_gap);
    EXPECT_FALSE(frame.incomplete);
  }
}

TEST_F(DataStreamTest, AFrameThatFollowsAPayloadWithoutAHeaderIsFound) {
  namespace websocket = protocols::websocket;
  std::unique_ptr<SocketDataEvent> first = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x03One");
  event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x03");  // Lost.
  std::unique_ptr<SocketDataEvent> payload = event_gen_.InitRecvEvent<kProtocolHTTP>("Two");
  std::unique_ptr<SocketDataEvent> last = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05Three");
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(first));
  stream.AddData(std::move(payload));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);
  stream.AddData(std::move(last));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  EXPECT_EQ(frames[0].payload, "One");
  EXPECT_EQ(frames[1].payload, "Three");
  EXPECT_TRUE(frames[1].after_gap);
}

TEST_F(DataStreamTest, LateBytesDoNotHideAFrameFromASearch) {
  namespace websocket = protocols::websocket;
  // Two events are missing at first, so that the bytes behind the second gap follow others that are
  // no frame.
  std::unique_ptr<SocketDataEvent> first = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x03One");
  event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x06");  // Lost.
  std::unique_ptr<SocketDataEvent> begin = event_gen_.InitRecvEvent<kProtocolHTTP>("Two");
  std::unique_ptr<SocketDataEvent> late = event_gen_.InitRecvEvent<kProtocolHTTP>("g");
  std::unique_ptr<SocketDataEvent> end = event_gen_.InitRecvEvent<kProtocolHTTP>(":b");
  std::unique_ptr<SocketDataEvent> last = event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05Three");
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(first));
  stream.AddData(std::move(begin));
  stream.AddData(std::move(end));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);
  stream.AddData(std::move(late));
  stream.AddData(std::move(last));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  EXPECT_EQ(frames[0].payload, "One");
  EXPECT_EQ(frames[1].payload, "Three");
  EXPECT_TRUE(frames[1].after_gap);
}

TEST_F(DataStreamTest, ZerosThatWereCapturedAreFrames) {
  namespace websocket = protocols::websocket;
  // A frame of a server that continues a message without a byte of payload, and a binary frame.
  const std::string empty("\x00\x00", 2);
  const std::string whole("\x82\x05Hello", 7);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(empty);
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(whole);
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(resp0));
  stream.AddData(std::move(resp1));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  EXPECT_EQ(frames[0].opcode, websocket::Opcode::kContinuation);
  EXPECT_TRUE(frames[0].payload.empty());
  EXPECT_FALSE(frames[0].after_gap);
  EXPECT_EQ(frames[1].payload, "Hello");
  EXPECT_FALSE(frames[1].after_gap);
}

TEST_F(DataStreamTest, NoUncapturedBytesAreTakenForFramesHoweverManyTimesBytesWereNotCaptured) {
  namespace websocket = protocols::websocket;
  // Binary frames of a server, with bytes that were not captured after each of them, more times
  // than the stream remembers one by one.
  constexpr int kTimes = 200;
  constexpr size_t kRemembered = 64;
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  for (int i = 0; i < kTimes; ++i) {
    stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05Hello"));
    stream.AddData(UncapturedRecvEvent());
  }
  stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05World"));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  // The frames between the bytes that are not remembered one by one are lost. The frame after the
  // last of these bytes is found.
  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(kRemembered + 1));
  for (const websocket::Frame& frame : frames) {
    EXPECT_EQ(frame.opcode, websocket::Opcode::kBinary);
    EXPECT_EQ(frame.payload, &frame == &frames.back() ? "World" : "Hello");
    EXPECT_EQ(frame.after_gap, &frame != &frames.front());
  }
}

TEST_F(DataStreamTest, UncapturedBytesThatWereParsedAreForgotten) {
  namespace websocket = protocols::websocket;
  // As above, but the stream is parsed each time: no frame is lost.
  constexpr int kTimes = 200;
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  for (int i = 0; i < kTimes; ++i) {
    stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05Hello"));
    stream.AddData(UncapturedRecvEvent());
    stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                          &state);
  }

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(kTimes));
  for (const websocket::Frame& frame : frames) {
    EXPECT_EQ(frame.payload, "Hello");
  }
}

TEST_F(DataStreamTest, UncapturedBytesThatArriveLateAreNotTakenForFrames) {
  namespace websocket = protocols::websocket;
  // The event that says which bytes were not captured comes after events with later bytes, and
  // after as many others of its kind as the stream remembers one by one.
  constexpr int kTimes = 64;
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05Hello"));
  std::unique_ptr<SocketDataEvent> late = UncapturedRecvEvent();
  for (int i = 0; i < kTimes; ++i) {
    stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05Hello"));
    stream.AddData(UncapturedRecvEvent());
  }
  stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05World"));
  stream.AddData(std::move(late));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  EXPECT_EQ(frames[0].payload, "Hello");
  EXPECT_FALSE(frames[0].after_gap);
  EXPECT_EQ(frames[1].payload, "World");
  EXPECT_TRUE(frames[1].after_gap);
}

TEST_F(DataStreamTest, UncapturedBytesBeforeLostOnesAreNotThoseBehindThem) {
  namespace websocket = protocols::websocket;
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05Hello"));
  stream.AddData(UncapturedRecvEvent());
  // An event that does not arrive.
  PX_UNUSED(event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05Hello"));
  stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>("\x82\x05World"));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  EXPECT_EQ(frames[0].payload, "Hello");
  EXPECT_FALSE(frames[0].after_gap);
  EXPECT_EQ(frames[1].payload, "World");
  EXPECT_TRUE(frames[1].after_gap);
}

TEST_F(DataStreamTest, WritesOfWhichNothingWasCapturedCountAsOneIfTheyFollowOneAnother) {
  namespace websocket = protocols::websocket;
  // More such writes than the stream remembers one by one. The frame after them is not taken for a
  // part of what was not captured.
  constexpr int kWrites = 100;
  const std::string whole("\x82\x05Hello", 7);
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  for (int i = 0; i < kWrites; ++i) {
    stream.AddData(UncapturedRecvEvent());
  }
  stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>(whole));
  stream.AddData(UncapturedRecvEvent());
  stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>(whole));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  for (const websocket::Frame& frame : frames) {
    EXPECT_EQ(frame.payload, "Hello");
    EXPECT_TRUE(frame.after_gap);
  }
}

TEST_F(DataStreamTest, UncapturedBytesAreFoundBehindAHeaderOfAnySize) {
  namespace websocket = protocols::websocket;
  // A binary frame of a server whose length of 5 is written in two bytes of their own, and of
  // whose payload the last byte was not captured.
  const std::string head("\x82\x7e\x00\x05Hell", 8);
  const std::string whole("\x82\x05Hello", 7);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(head);
  std::unique_ptr<SocketDataEvent> filler =
      event_gen_.InitRecvEvent<kProtocolHTTP>(std::string(1, '\0'));
  filler->filler = true;
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(whole);
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(resp0));
  stream.AddData(std::move(filler));
  stream.AddData(std::move(resp1));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  EXPECT_EQ(frames[0].payload_length, 5U);
  EXPECT_TRUE(frames[0].incomplete);
  EXPECT_FALSE(frames[1].incomplete);
}

TEST_F(DataStreamTest, FrameGoesOnAfterLostBytesThatItDoesNotKeep) {
  namespace websocket = protocols::websocket;
  // A binary frame with 3000 bytes of payload, of which a parser keeps the first 1024, and of
  // which 500 bytes after those were lost.
  const std::string frame = std::string("\x82\x7e\x0b\xb8", 4) + std::string(3000, 'x');
  const std::string whole("\x82\x05Hello", 7);
  std::unique_ptr<SocketDataEvent> resp0 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(frame.substr(0, 2000));
  std::unique_ptr<SocketDataEvent> resp1 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(frame.substr(2000, 500));
  std::unique_ptr<SocketDataEvent> resp2 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(frame.substr(2500) + whole);

  for (const bool at_once : {true, false}) {
    websocket::StateWrapper state{};
    DataStream stream;
    stream.set_protocol(kProtocolWebSocket);
    stream.AddData(std::make_unique<SocketDataEvent>(*resp0));
    if (!at_once) {
      stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(
          message_type_t::kResponse, &state);
    }
    PX_UNUSED(resp1);  // Lost event.
    stream.AddData(std::make_unique<SocketDataEvent>(*resp2));
    stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                          &state);

    const std::deque<websocket::Frame>& frames =
        stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
    ASSERT_THAT(frames, SizeIs(2));
    EXPECT_EQ(frames[0].payload_length, 3000U);
    EXPECT_EQ(frames[0].payload.size(), 1024U);
    EXPECT_FALSE(frames[0].incomplete);
    EXPECT_EQ(frames[1].payload, "Hello");
    EXPECT_FALSE(frames[1].after_gap);
    EXPECT_FALSE(frames[1].incomplete);
  }
}

TEST_F(DataStreamTest, FrameThatLostBytesThatItKeepsGoesOnAndSaysSo) {
  namespace websocket = protocols::websocket;
  // A binary frame with 300 bytes of payload, of which 50 bytes were lost.
  const std::string payload = std::string(100, 'a') + std::string(50, 'b') + std::string(150, 'c');
  const std::string frame = std::string("\x82\x7e\x01\x2c", 4) + payload;
  const std::string whole("\x82\x05Hello", 7);
  std::unique_ptr<SocketDataEvent> resp0 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(frame.substr(0, 104));
  std::unique_ptr<SocketDataEvent> resp1 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(frame.substr(104, 50));
  std::unique_ptr<SocketDataEvent> resp2 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(frame.substr(154) + whole);

  for (const bool at_once : {true, false}) {
    websocket::StateWrapper state{};
    DataStream stream;
    stream.set_protocol(kProtocolWebSocket);
    stream.AddData(std::make_unique<SocketDataEvent>(*resp0));
    if (!at_once) {
      stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(
          message_type_t::kResponse, &state);
    }
    PX_UNUSED(resp1);  // Lost event.
    stream.AddData(std::make_unique<SocketDataEvent>(*resp2));
    stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                          &state);

    const std::deque<websocket::Frame>& frames =
        stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
    ASSERT_THAT(frames, SizeIs(3));
    EXPECT_TRUE(frames[0].first);
    EXPECT_FALSE(frames[0].last);
    EXPECT_EQ(frames[0].payload_length, 300U);
    EXPECT_EQ(frames[0].payload, std::string(100, 'a'));
    EXPECT_FALSE(frames[0].incomplete);
    EXPECT_FALSE(frames[1].first);
    EXPECT_TRUE(frames[1].last);
    EXPECT_EQ(frames[1].payload, std::string(150, 'c'));
    EXPECT_TRUE(frames[1].incomplete);
    EXPECT_EQ(frames[2].payload, "Hello");
    EXPECT_FALSE(frames[2].after_gap);
    EXPECT_FALSE(frames[2].incomplete);
  }
}

TEST_F(DataStreamTest, LostBytesThatHoldAHeaderAreAGap) {
  namespace websocket = protocols::websocket;
  const std::string whole("\x82\x05Hello", 7);
  // The first of the two frames loses its end, and the second one its beginning.
  std::unique_ptr<SocketDataEvent> resp0 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(whole.substr(0, 5));
  std::unique_ptr<SocketDataEvent> resp1 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(whole.substr(5) + whole.substr(0, 1));
  std::unique_ptr<SocketDataEvent> resp2 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(whole.substr(1) + whole);
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(resp0));
  PX_UNUSED(resp1);  // Lost event.
  stream.AddData(std::move(resp2));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  // The beginning of the first frame says nothing of where the next frame is. The rest of the
  // second frame is passed. What is after it reads as a frame, which has to show.
  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  EXPECT_THAT(frames, SizeIs(1));
  EXPECT_FALSE(stream.data_buffer().empty());

  // It does once enough frames follow it. It is then still not shown itself: bytes just before
  // a frame can read as the header of one.
  for (int i = 0; i < 3; ++i) {
    stream.AddData(event_gen_.InitRecvEvent<kProtocolHTTP>(whole));
  }
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);
  EXPECT_TRUE(stream.data_buffer().empty());
  ASSERT_THAT(frames, SizeIs(1 + 3));
  EXPECT_TRUE(frames[0].first);
  EXPECT_FALSE(frames[0].last);
  EXPECT_EQ(frames[0].payload, "Hel");
  EXPECT_TRUE(frames[1].first);
  EXPECT_TRUE(frames[1].last);
  EXPECT_TRUE(frames[1].after_gap);
  EXPECT_EQ(frames[1].payload, "Hello");
}

TEST_F(DataStreamTest, UncapturedBytesThatAFrameDoesNotKeepDoNotCount) {
  namespace websocket = protocols::websocket;
  // A binary frame with 2000 bytes of payload, of which a parser keeps the first 1024, and of
  // which the last 900 were not captured.
  const std::string head = std::string("\x82\x7e\x07\xd0", 4) + std::string(1100, 'x');
  const std::string whole("\x82\x05Hello", 7);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(head);
  std::unique_ptr<SocketDataEvent> filler =
      event_gen_.InitRecvEvent<kProtocolHTTP>(std::string(900, '\0'));
  filler->filler = true;
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(whole);
  websocket::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolWebSocket);
  stream.AddData(std::move(resp0));
  stream.AddData(std::move(filler));
  stream.AddData(std::move(resp1));
  stream.ProcessBytesToFrames<websocket::stream_id_t, websocket::Frame>(message_type_t::kResponse,
                                                                        &state);

  const std::deque<websocket::Frame>& frames =
      stream.Frames<websocket::stream_id_t, websocket::Frame>()[0];
  ASSERT_THAT(frames, SizeIs(2));
  EXPECT_EQ(frames[0].payload_length, 2000U);
  EXPECT_EQ(frames[0].payload.size(), 1024U);
  EXPECT_FALSE(frames[0].incomplete);
  EXPECT_EQ(frames[1].payload, "Hello");
  EXPECT_FALSE(frames[1].incomplete);
}

TEST_F(DataStreamTest, StuckTemporarily) {
  std::unique_ptr<SocketDataEvent> req0a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(0, kHTTPReq0.length() - 10));
  std::unique_ptr<SocketDataEvent> req0b =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(kHTTPReq0.length() - 10, 10));
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2);
  protocols::http::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolHTTP);
  stream.AddData(std::move(req0a));

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  auto frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_THAT(frames[0], IsEmpty());

  // Remaining data arrives in time, so stuck count never gets high enough to flush events.
  stream.AddData(std::move(req0b));
  stream.AddData(std::move(req1));
  stream.AddData(std::move(req2));

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  const auto& requests = stream.Frames<http::stream_id_t, http::Message>()[0];
  ASSERT_THAT(requests, SizeIs(3));
  EXPECT_EQ(requests[0].req_path, "/index.html");
  EXPECT_EQ(requests[1].req_path, "/foo.html");
  EXPECT_EQ(requests[2].req_path, "/bar.html");

  EXPECT_EQ(
      0, SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLNone).data_loss_bytes.Value());
  EXPECT_EQ(0, SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLUnspecified)
                   .data_loss_bytes.Value());
}

TEST_F(DataStreamTest, StuckTooLong) {
  std::unique_ptr<SocketDataEvent> req0a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(0, kHTTPReq0.length() - 10));
  std::unique_ptr<SocketDataEvent> req0b =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(kHTTPReq0.length() - 10, 10));
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2);
  protocols::http::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolHTTP);
  stream.set_current_time(now());
  stream.AddData(std::move(req0a));

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  auto frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_THAT(frames[0], IsEmpty());

  stream.set_current_time(now() + std::chrono::seconds(FLAGS_buffer_expiration_duration_secs));

  // Remaining data does not arrive in time, so stuck recovery will kick in to remove req0a.
  // Then req0b will be noticed as invalid and cleared out as well.
  stream.AddData(std::move(req0b));
  stream.AddData(std::move(req1));
  stream.AddData(std::move(req2));

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  const auto& requests = stream.Frames<http::stream_id_t, http::Message>()[0];
  ASSERT_THAT(requests, SizeIs(2));
  EXPECT_EQ(requests[0].req_path, "/foo.html");
  EXPECT_EQ(requests[1].req_path, "/bar.html");

  EXPECT_EQ(
      kHTTPReq0.length(),
      SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLNone).data_loss_bytes.Value());
  EXPECT_EQ(0, SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLUnspecified)
                   .data_loss_bytes.Value());
}

TEST_F(DataStreamTest, PartialMessageRecovery) {
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> req1a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1.substr(0, kHTTPReq1.length() / 2));
  std::unique_ptr<SocketDataEvent> req1b = event_gen_.InitSendEvent<kProtocolHTTP>(
      kHTTPReq1.substr(kHTTPReq1.length() / 2, kHTTPReq1.length()));
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2);
  protocols::http::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolHTTP);
  stream.AddData(std::move(req0));
  stream.AddData(std::move(req1a));
  PX_UNUSED(req1b);  // Missing event.
  stream.AddData(std::move(req2));

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  const auto& requests = stream.Frames<http::stream_id_t, http::Message>()[0];
  ASSERT_THAT(requests, SizeIs(2));
  EXPECT_EQ(requests[0].req_path, "/index.html");
  EXPECT_EQ(requests[1].req_path, "/bar.html");

  EXPECT_EQ(
      kHTTPReq1.length(),
      SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLNone).data_loss_bytes.Value());
  EXPECT_EQ(0, SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLUnspecified)
                   .data_loss_bytes.Value());
}

TEST_F(DataStreamTest, HeadAndMiddleMissing) {
  std::unique_ptr<SocketDataEvent> req0b = event_gen_.InitSendEvent<kProtocolHTTP>(
      kHTTPReq0.substr(kHTTPReq0.length() / 2, kHTTPReq0.length()));
  std::unique_ptr<SocketDataEvent> req1a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1.substr(0, kHTTPReq1.length() / 2));
  std::unique_ptr<SocketDataEvent> req1b = event_gen_.InitSendEvent<kProtocolHTTP>(
      kHTTPReq1.substr(kHTTPReq1.length() / 2, kHTTPReq1.length()));
  std::unique_ptr<SocketDataEvent> req2a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2.substr(0, kHTTPReq2.length() / 2));
  std::unique_ptr<SocketDataEvent> req2b = event_gen_.InitSendEvent<kProtocolHTTP>(
      kHTTPReq2.substr(kHTTPReq2.length() / 2, kHTTPReq2.length()));
  protocols::http::StateWrapper state{};

  size_t req0b_size = req0b->msg.size();

  DataStream stream;
  stream.set_protocol(kProtocolHTTP);
  stream.AddData(std::move(req0b));
  stream.AddData(std::move(req1a));
  PX_UNUSED(req1b);  // Missing event.
  stream.AddData(std::move(req2a));
  stream.AddData(std::move(req2b));

  // The presence of a missing event should trigger the stream to make forward progress.

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  const auto& requests = stream.Frames<http::stream_id_t, http::Message>()[0];
  ASSERT_THAT(requests, SizeIs(1));
  EXPECT_EQ(requests[0].req_path, "/bar.html");

  EXPECT_EQ(
      req0b_size + kHTTPReq1.length(),
      SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLNone).data_loss_bytes.Value());
  EXPECT_EQ(0, SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLUnspecified)
                   .data_loss_bytes.Value());
}

TEST_F(DataStreamTest, LateArrivalPlusMissingEvents) {
  std::unique_ptr<SocketDataEvent> req0a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(0, kHTTPReq0.length() / 2));
  std::unique_ptr<SocketDataEvent> req0b = event_gen_.InitSendEvent<kProtocolHTTP>(
      kHTTPReq0.substr(kHTTPReq0.length() / 2, kHTTPReq0.length()));
  std::unique_ptr<SocketDataEvent> req1a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1.substr(0, kHTTPReq1.length() / 2));
  std::unique_ptr<SocketDataEvent> req1b = event_gen_.InitSendEvent<kProtocolHTTP>(
      kHTTPReq1.substr(kHTTPReq1.length() / 2, kHTTPReq1.length()));
  std::unique_ptr<SocketDataEvent> req2a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2.substr(0, kHTTPReq2.length() / 2));
  std::unique_ptr<SocketDataEvent> req2b = event_gen_.InitSendEvent<kProtocolHTTP>(
      kHTTPReq2.substr(kHTTPReq2.length() / 2, kHTTPReq2.length()));
  std::unique_ptr<SocketDataEvent> req3a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(0, kHTTPReq0.length() / 2));
  std::unique_ptr<SocketDataEvent> req3b = event_gen_.InitSendEvent<kProtocolHTTP>(
      kHTTPReq0.substr(kHTTPReq0.length() / 2, kHTTPReq0.length()));
  std::unique_ptr<SocketDataEvent> req4a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1.substr(0, kHTTPReq1.length() / 2));
  std::unique_ptr<SocketDataEvent> req4b = event_gen_.InitSendEvent<kProtocolHTTP>(
      kHTTPReq1.substr(kHTTPReq1.length() / 2, kHTTPReq1.length()));
  protocols::http::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolHTTP);
  stream.AddData(std::move(req0a));
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  auto frames = stream.Frames<http::stream_id_t, http::Message>();
  ASSERT_THAT(frames[0], IsEmpty());

  // Setting buffer_expiry_timestamp to now to simulate a large delay.
  int buffer_size_limit = 10000;
  auto buffer_expiry_timestamp = now();

  stream.CleanupEvents(buffer_size_limit, buffer_expiry_timestamp);
  auto empty = stream.Empty<http::stream_id_t, http::Message>();
  EXPECT_TRUE(empty);

  stream.AddData(std::move(req0b));
  stream.AddData(std::move(req1a));
  stream.AddData(std::move(req1b));
  PX_UNUSED(req2a);  // Missing event.
  PX_UNUSED(req2b);  // Missing event.
  stream.AddData(std::move(req3a));
  stream.AddData(std::move(req3b));
  stream.AddData(std::move(req4a));
  stream.AddData(std::move(req4b));

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  const auto& requests = stream.Frames<http::stream_id_t, http::Message>()[0];
  ASSERT_THAT(requests, SizeIs(3));
  EXPECT_EQ(requests[0].req_path, "/foo.html");
  EXPECT_EQ(requests[1].req_path, "/index.html");
  EXPECT_EQ(requests[2].req_path, "/foo.html");

  EXPECT_EQ(
      kHTTPReq0.length() + kHTTPReq2.length(),
      SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLNone).data_loss_bytes.Value());
  EXPECT_EQ(0, SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLUnspecified)
                   .data_loss_bytes.Value());
}

// This test checks that various stats updated on each call ProcessBytesToFrames()
// are updated correctly.
TEST_F(DataStreamTest, Stats) {
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> req2bad =
      event_gen_.InitSendEvent<kProtocolHTTP>("This is not a valid HTTP message");
  std::unique_ptr<SocketDataEvent> req3 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> req4 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> req5 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> req6bad =
      event_gen_.InitSendEvent<kProtocolHTTP>("Another malformed message");
  std::unique_ptr<SocketDataEvent> req7 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  protocols::http::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolHTTP);
  stream.AddData(std::move(req0));
  stream.AddData(std::move(req1));
  stream.AddData(std::move(req2bad));

  EXPECT_EQ(stream.stat_raw_data_gaps(), 0);
  EXPECT_EQ(stream.stat_invalid_frames(), 0);
  EXPECT_EQ(stream.stat_valid_frames(), 0);

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  auto frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_EQ(frames[0].size(), 2);
  EXPECT_EQ(stream.stat_raw_data_gaps(), 0);
  EXPECT_EQ(stream.stat_invalid_frames(), 1);
  EXPECT_EQ(stream.stat_valid_frames(), 2);

  stream.AddData(std::move(req3));
  PX_UNUSED(req4);  // Skip req4 as missing event.
  stream.AddData(std::move(req5));
  stream.AddData(std::move(req6bad));
  stream.AddData(std::move(req7));

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_EQ(frames[0].size(), 5);
  EXPECT_EQ(stream.stat_raw_data_gaps(), 1);
  EXPECT_EQ(stream.stat_invalid_frames(), 2);
  EXPECT_EQ(stream.stat_valid_frames(), 5);

  stream.SwitchProtocol(kProtocolWebSocket);
  EXPECT_EQ(stream.stat_raw_data_gaps(), 0);
  EXPECT_EQ(stream.stat_invalid_frames(), 0);
  EXPECT_EQ(stream.stat_valid_frames(), 0);
}

TEST_F(DataStreamTest, Stress) {
  constexpr int kIters = 100;

  std::default_random_engine rng(37777);

  // Pack a bunch of requests together.
  std::string data;
  for (int i = 0; i < 100; ++i) {
    data += kHTTPReq0;
  }

  protocols::http::StateWrapper state{};
  // Repeat this randomized test many times.
  for (int iter = 0; iter < kIters; ++iter) {
    DataStream stream;
    stream.set_protocol(kProtocolHTTP);

    // Chop the requests in random ways into a number of events.
    std::string_view d(data);
    std::vector<std::unique_ptr<SocketDataEvent>> events;
    std::uniform_int_distribution<size_t> event_dist(1, 2 * kHTTPReq0.size());
    while (!d.empty()) {
      size_t len = std::min(event_dist(rng), d.size());
      events.push_back(event_gen_.InitSendEvent<kProtocolHTTP>(d.substr(0, len)));
      d.remove_prefix(len);
    }

    // Add the events in shuffled order, and occasionally drop some events.
    std::shuffle(std::begin(events), std::end(events), rng);
    std::uniform_real_distribution<double> probability(0, 1.0);

    for (auto& event : events) {
      double p = probability(rng);
      if (p < 0.01) {
        // Occasionally drop an event (don't do anything inside this if statement).
      } else if (p < 0.02) {
        // Occasionally corrupt the data.
        std::shuffle(const_cast<char*>(event->msg.begin()), const_cast<char*>(event->msg.end()),
                     rng);
        stream.AddData(std::move(event));
      } else if (p < 0.03) {
        // Occasionally reset the stream.
        stream.Reset();
      } else {
        // Add data correctly.
        stream.AddData(std::move(event));
      }
    }

    // Process the events. Here we are looking for any DCHECKS that may fire.
    stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  }
}

TEST_F(DataStreamTest, CannotSwitchType) {
  protocols::http::StateWrapper http_state{};
  DataStream stream;
  stream.set_protocol(kProtocolHTTP);

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest,
                                                                &http_state);

#if DCHECK_IS_ON()
  protocols::mysql::StateWrapper mysql_state{};
  EXPECT_DEATH((stream.ProcessBytesToFrames<mysql::connection_id_t, mysql::Packet>(
                   message_type_t::kRequest, &mysql_state)),
               "ConnTracker cannot change the type it holds during runtime");
#else
  protocols::mysql::StateWrapper mysql_state{};
  EXPECT_THROW((stream.ProcessBytesToFrames<mysql::connection_id_t, mysql::Packet>(
                   message_type_t::kRequest, &mysql_state)),
               std::exception);
#endif
}

TEST_F(DataStreamTest, SpikeCapacityWithLargeDataChunk) {
  int spike_capacity_bytes = 1024;
  int retention_capacity_bytes = 16;
  auto buffer_expiry_timestamp = now() - std::chrono::seconds(10000);
  DataStream stream(spike_capacity_bytes);
  stream.set_protocol(kProtocolHTTP);

  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> resp2 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPIncompleteResp);

  stream.AddData(std::move(resp0));
  stream.AddData(std::move(resp1));
  stream.AddData(std::move(resp2));

  protocols::http::StateWrapper state{};
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kResponse, &state);
  stream.CleanupEvents(retention_capacity_bytes, buffer_expiry_timestamp);
  auto frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_THAT(frames[0], SizeIs(2));
  EXPECT_EQ(stream.data_buffer().size(), 16);

  // Run ProcessBytesToFrames again to propagate data loss stats.
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kResponse, &state);
  EXPECT_EQ(
      kHTTPIncompleteResp.length() - retention_capacity_bytes,
      SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLNone).data_loss_bytes.Value());
  EXPECT_EQ(0, SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLUnspecified)
                   .data_loss_bytes.Value());
}

TEST_F(DataStreamTest, SpikeCapacityWithLargeDataChunkAndSSLEnabled) {
  int spike_capacity_bytes = 1024;
  int retention_capacity_bytes = 16;
  auto buffer_expiry_timestamp = now() - std::chrono::seconds(10000);
  DataStream stream(spike_capacity_bytes);
  stream.set_ssl_source(kSSLUnspecified);
  stream.set_protocol(kProtocolHTTP);

  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> resp2 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPIncompleteResp);

  stream.AddData(std::move(resp0));
  stream.AddData(std::move(resp1));
  stream.AddData(std::move(resp2));

  protocols::http::StateWrapper state{};
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kResponse, &state);
  stream.CleanupEvents(retention_capacity_bytes, buffer_expiry_timestamp);
  auto frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_THAT(frames[0], SizeIs(2));
  EXPECT_EQ(stream.data_buffer().size(), 16);

  // Run ProcessBytesToFrames again to propagate data loss stats.
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kResponse, &state);
  EXPECT_EQ(kHTTPIncompleteResp.length() - retention_capacity_bytes,
            SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLUnspecified)
                .data_loss_bytes.Value());
  EXPECT_EQ(
      0, SocketTracerMetrics::GetProtocolMetrics(kProtocolHTTP, kSSLNone).data_loss_bytes.Value());
}

TEST_F(DataStreamTest, ResyncCausesDuplicateEventBug) {
  // Test to catch regression on a bug. The bug occured when a resync occurs in ParseFrames, leading
  // to an invalid state where the data stream buffer still had data that had already been
  // processed.
  std::unique_ptr<SocketDataEvent> req0a =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(0, kHTTPReq0.length() - 10));
  std::unique_ptr<SocketDataEvent> req0b =
      event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(kHTTPReq0.length() - 10, 10));
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2);
  std::unique_ptr<SocketDataEvent> req3 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2);
  protocols::http::StateWrapper state{};

  DataStream stream;
  stream.set_protocol(kProtocolHTTP);
  stream.set_current_time(now());
  stream.AddData(std::move(req0a));

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);
  auto frames = stream.Frames<http::stream_id_t, http::Message>();
  EXPECT_THAT(frames[0], IsEmpty());

  stream.set_current_time(now() + std::chrono::seconds(FLAGS_buffer_expiration_duration_secs));

  // Remaining data does not arrive in time, so stuck recovery will kick in to remove req0a.
  // Then req0b will be noticed as invalid and cleared out as well.
  stream.AddData(std::move(req0b));
  stream.AddData(std::move(req1));
  stream.AddData(std::move(req2));

  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);

  stream.AddData(std::move(req3));
  stream.ProcessBytesToFrames<http::stream_id_t, http::Message>(message_type_t::kRequest, &state);

  const auto& requests = stream.Frames<http::stream_id_t, http::Message>()[0];
  ASSERT_THAT(requests, SizeIs(3));
  EXPECT_EQ(requests[0].req_path, "/foo.html");
  EXPECT_EQ(requests[1].req_path, "/bar.html");
  EXPECT_EQ(requests[2].req_path, "/bar.html");
}

TEST_F(DataStreamTest, CleanupFramesErasesEmptyKeys) {
  DataStream stream;
  stream.set_protocol(kProtocolHTTP);
  stream.InitFrames<http::stream_id_t, http::Message>();
  auto& frames = stream.Frames<http::stream_id_t, http::Message>();

  http::Message expired_msg;
  expired_msg.timestamp_ns = 100;
  frames[1].push_back(expired_msg);

  http::Message fresh_msg;
  fresh_msg.timestamp_ns = 1000;
  frames[2].push_back(fresh_msg);

  auto expiry_timestamp = testing::NanosToTimePoint(500);
  stream.CleanupFrames<http::stream_id_t, http::Message>(100000, expiry_timestamp);

  EXPECT_FALSE(frames.contains(1));
  ASSERT_TRUE(frames.contains(2));
  EXPECT_THAT(frames.at(2), SizeIs(1));
}

}  // namespace stirling
}  // namespace px
