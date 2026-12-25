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

#include "src/stirling/source_connectors/socket_tracer/conn_tracker.h"

#include <chrono>
#include <string_view>
#include <tuple>

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sys/socket.h>

#include <absl/strings/str_cat.h>
#include <magic_enum/magic_enum.hpp>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/conn_stats.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http/types.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/mysql/test_utils.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/redis/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/redis/types.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/testing/event_generator.h"
#include "src/stirling/testing/common.h"
#include "src/stirling/utils/monitor.h"

namespace px {
namespace stirling {

// Automatically converts ToString() to stream operator for gtest.
using ::px::operator<<;

namespace http = protocols::http;
namespace mysql = protocols::mysql;
namespace websocket = protocols::websocket;
namespace redis = protocols::redis;

using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::SizeIs;
using std::string_view_literals::operator""sv;

using testing::kHTTPReq0;
using testing::kHTTPReq1;
using testing::kHTTPReq2;
using testing::kHTTPResp0;
using testing::kHTTPResp1;
using testing::kHTTPResp2;
using testing::kHTTPUpgradeReq;
using testing::kHTTPUpgradeResp;

class ConnTrackerTest : public ::testing::Test {
 protected:
  ConnTrackerTest() : event_gen_(&mock_clock_) {}

  std::chrono::steady_clock::time_point now() {
    return testing::NanosToTimePoint(mock_clock_.now());
  }

  testing::MockClock mock_clock_;
  testing::EventGenerator event_gen_;
};

TEST_F(ConnTrackerTest, timestamp_test) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> event0 = event_gen_.InitSendEvent<kProtocolHTTP>("event0");
  std::unique_ptr<SocketDataEvent> event1 = event_gen_.InitRecvEvent<kProtocolHTTP>("event1");
  std::unique_ptr<SocketDataEvent> event2 = event_gen_.InitSendEvent<kProtocolHTTP>("event2");
  std::unique_ptr<SocketDataEvent> event3 = event_gen_.InitRecvEvent<kProtocolHTTP>("event3");
  std::unique_ptr<SocketDataEvent> event4 = event_gen_.InitSendEvent<kProtocolHTTP>("event4");
  std::unique_ptr<SocketDataEvent> event5 = event_gen_.InitRecvEvent<kProtocolHTTP>("event5");
  struct socket_control_event_t close_event = event_gen_.InitClose();

  ConnTracker tracker;
  tracker.InitProtocolState<http::StateWrapper>();
  EXPECT_EQ(0, tracker.last_bpf_timestamp_ns());
  tracker.AddControlEvent(conn);
  EXPECT_EQ(1, tracker.last_bpf_timestamp_ns());
  tracker.AddDataEvent(std::move(event0));
  EXPECT_EQ(2, tracker.last_bpf_timestamp_ns());
  tracker.AddDataEvent(std::move(event1));
  EXPECT_EQ(3, tracker.last_bpf_timestamp_ns());
  tracker.AddDataEvent(std::move(event5));
  EXPECT_EQ(7, tracker.last_bpf_timestamp_ns());
  tracker.AddDataEvent(std::move(event2));
  EXPECT_EQ(7, tracker.last_bpf_timestamp_ns());
  tracker.AddDataEvent(std::move(event3));
  EXPECT_EQ(7, tracker.last_bpf_timestamp_ns());
  tracker.AddDataEvent(std::move(event4));
  EXPECT_EQ(7, tracker.last_bpf_timestamp_ns());
  tracker.AddControlEvent(close_event);
  EXPECT_EQ(8, tracker.last_bpf_timestamp_ns());
}

TEST_F(ConnTrackerTest, ReqRespMatchingSimple) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp1);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2);
  std::unique_ptr<SocketDataEvent> resp2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp2);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  ConnTracker tracker;
  tracker.InitProtocolState<http::StateWrapper>();
  tracker.AddControlEvent(conn);
  tracker.AddDataEvent(std::move(req0));
  tracker.AddDataEvent(std::move(resp0));
  tracker.AddDataEvent(std::move(req1));
  tracker.AddDataEvent(std::move(resp1));
  tracker.AddDataEvent(std::move(req2));
  tracker.AddDataEvent(std::move(resp2));
  tracker.AddControlEvent(close_event);

  std::vector<http::Record> records = tracker.ProcessToRecords<http::ProtocolTraits>();

  ASSERT_EQ(3, records.size());

  EXPECT_EQ(records[0].req.req_path, "/index.html");
  EXPECT_EQ(records[0].resp.body, "pixie");

  EXPECT_EQ(records[1].req.req_path, "/foo.html");
  EXPECT_EQ(records[1].resp.body, "foo");

  EXPECT_EQ(records[2].req.req_path, "/bar.html");
  EXPECT_EQ(records[2].resp.body, "bar");
}

TEST_F(ConnTrackerTest, ReqRespMatchingPipelinedIsNotSupported) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp1);
  std::unique_ptr<SocketDataEvent> resp2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp2);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  ConnTracker tracker;
  tracker.InitProtocolState<http::StateWrapper>();
  tracker.AddControlEvent(conn);
  tracker.AddDataEvent(std::move(req0));
  tracker.AddDataEvent(std::move(req1));
  tracker.AddDataEvent(std::move(req2));
  tracker.AddDataEvent(std::move(resp0));
  tracker.AddDataEvent(std::move(resp1));
  tracker.AddDataEvent(std::move(resp2));
  tracker.AddControlEvent(close_event);

  std::vector<http::Record> records = tracker.ProcessToRecords<http::ProtocolTraits>();

  ASSERT_EQ(1, records.size());

  // This just shows that that the result is wrong when pipelining is active.
  EXPECT_EQ(records[0].req.req_path, "/bar.html");
  EXPECT_EQ(records[0].resp.body, "pixie");

  // A correct result would have been:
  //  EXPECT_EQ(records[0].req.req_path, "/bar.html");
  //  EXPECT_EQ(records[0].resp.body, "pixie");
  //
  //  EXPECT_EQ(records[1].req.req_path, "/foo.html");
  //  EXPECT_EQ(records[1].resp.body, "foo");
  //
  //  EXPECT_EQ(records[2].req.req_path, "/bar.html");
  //  EXPECT_EQ(records[2].resp.body, "bar");
}

TEST_F(ConnTrackerTest, ReqRespMatchingSerializedMissingRequest) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp1);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2);
  std::unique_ptr<SocketDataEvent> resp2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp2);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  ConnTracker tracker;
  tracker.InitProtocolState<http::StateWrapper>();
  tracker.AddControlEvent(conn);
  tracker.AddDataEvent(std::move(req0));
  tracker.AddDataEvent(std::move(resp0));
  PX_UNUSED(req1);  // Missing event.
  tracker.AddDataEvent(std::move(resp1));
  tracker.AddDataEvent(std::move(req2));
  tracker.AddDataEvent(std::move(resp2));
  tracker.AddControlEvent(close_event);

  std::vector<http::Record> records = tracker.ProcessToRecords<http::ProtocolTraits>();

  ASSERT_EQ(2, records.size());

  EXPECT_EQ(records[0].req.req_path, "/index.html");
  EXPECT_EQ(records[0].resp.body, "pixie");

  EXPECT_EQ(records[1].req.req_path, "/bar.html");
  EXPECT_EQ(records[1].resp.body, "bar");
}

TEST_F(ConnTrackerTest, ReqRespMatchingSerializedMissingResponse) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp1);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq2);
  std::unique_ptr<SocketDataEvent> resp2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp2);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  ConnTracker tracker;
  tracker.InitProtocolState<http::StateWrapper>();
  tracker.AddControlEvent(conn);
  tracker.AddDataEvent(std::move(req0));
  tracker.AddDataEvent(std::move(resp0));
  tracker.AddDataEvent(std::move(req1));
  PX_UNUSED(req2);  // Missing event.
  tracker.AddDataEvent(std::move(req2));
  tracker.AddDataEvent(std::move(resp2));
  tracker.AddControlEvent(close_event);

  std::vector<http::Record> records = tracker.ProcessToRecords<http::ProtocolTraits>();

  ASSERT_EQ(2, records.size());

  EXPECT_EQ(records[0].req.req_path, "/index.html");
  EXPECT_EQ(records[0].resp.body, "pixie");

  EXPECT_EQ(records[1].req.req_path, "/bar.html");
  EXPECT_EQ(records[1].resp.body, "bar");
}

TEST_F(ConnTrackerTest, TrackerDisable) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp1);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>("hello");
  std::unique_ptr<SocketDataEvent> resp2 =
      event_gen_.InitRecvEvent<kProtocolHTTP>("hello to you too");
  std::unique_ptr<SocketDataEvent> req3 = event_gen_.InitSendEvent<kProtocolHTTP>("good-bye");
  std::unique_ptr<SocketDataEvent> resp3 =
      event_gen_.InitRecvEvent<kProtocolHTTP>("good-bye to you too");
  struct socket_control_event_t close_event = event_gen_.InitClose();

  ConnTracker tracker;
  tracker.InitProtocolState<http::StateWrapper>();
  std::vector<http::Record> records;

  tracker.AddControlEvent(conn);
  tracker.AddDataEvent(std::move(req0));
  tracker.AddDataEvent(std::move(resp0));
  tracker.AddDataEvent(std::move(req1));
  tracker.AddDataEvent(std::move(resp1));

  records = tracker.ProcessToRecords<http::ProtocolTraits>();

  ASSERT_EQ(2, records.size());
  ASSERT_FALSE(tracker.IsZombie());

  // Say this connection is not interesting to follow anymore.
  tracker.Disable();

  // More events arrive.
  tracker.AddDataEvent(std::move(req2));
  tracker.AddDataEvent(std::move(resp2));

  records = tracker.ProcessToRecords<http::ProtocolTraits>();

  ASSERT_EQ(0, records.size());
  ASSERT_FALSE(tracker.IsZombie());

  tracker.AddDataEvent(std::move(req3));
  tracker.AddDataEvent(std::move(resp3));
  tracker.AddControlEvent(close_event);

  records = tracker.ProcessToRecords<http::ProtocolTraits>();

  ASSERT_EQ(0, records.size());
  ASSERT_TRUE(tracker.IsZombie());
}

TEST_F(ConnTrackerTest, TrackerHTTP101Disable) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
  std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
  std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq);
  std::unique_ptr<SocketDataEvent> resp1 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPUpgradeResp);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
  std::unique_ptr<SocketDataEvent> resp2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp1);
  std::unique_ptr<SocketDataEvent> req3 = event_gen_.InitSendEvent<kProtocolHTTP>("good-bye");
  std::unique_ptr<SocketDataEvent> resp3 =
      event_gen_.InitRecvEvent<kProtocolHTTP>("good-bye to you too");
  struct socket_control_event_t close_event = event_gen_.InitClose();

  ConnTracker tracker;
  tracker.InitProtocolState<http::StateWrapper>();
  std::vector<http::Record> records;

  tracker.AddControlEvent(conn);
  tracker.AddDataEvent(std::move(req0));
  tracker.AddDataEvent(std::move(resp0));
  tracker.AddDataEvent(std::move(req1));
  tracker.AddDataEvent(std::move(resp1));

  records = tracker.ProcessToRecords<http::ProtocolTraits>();
  tracker.IterationPostTick();

  ASSERT_EQ(2, records.size());
  ASSERT_FALSE(tracker.IsZombie());

  // More events arrive after the connection Upgrade.
  tracker.AddDataEvent(std::move(req2));
  tracker.AddDataEvent(std::move(resp2));

  // Since we previously received connection Upgrade, this tracker should be disabled.
  // All future calls to ProcessToRecords() should produce no results.

  // This is a bad test beyond this point,
  // because a disabled tracker would never call ProcessToRecords again in Stirling.
  // Currently, this causes a warning to fire that states ProcessToRecords should not be
  // run on a stream at EOS.
  // However, the test still passes, so we'll leave the test for now.

  records = tracker.ProcessToRecords<http::ProtocolTraits>();
  tracker.IterationPostTick();

  ASSERT_EQ(0, records.size());
  ASSERT_FALSE(tracker.IsZombie());

  tracker.AddDataEvent(std::move(req3));
  tracker.AddDataEvent(std::move(resp3));
  tracker.AddControlEvent(close_event);

  // The tracker should, however, still process the close event.

  records = tracker.ProcessToRecords<http::ProtocolTraits>();
  tracker.IterationPostTick();

  ASSERT_EQ(0, records.size());
  ASSERT_TRUE(tracker.IsZombie());
}

TEST_F(ConnTrackerTest, TrackerHTTP101UpgradesToWebSocket) {
  constexpr std::string_view kServerText = "\x81\x02hi"sv;
  constexpr std::string_view kClientMaskedText = "\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58"sv;
  constexpr std::string_view kClientPing = "\x89\x00"sv;

  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq);
  std::unique_ptr<SocketDataEvent> resp0 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(absl::StrCat(kHTTPUpgradeResp, kServerText));
  std::unique_ptr<SocketDataEvent> req1 =
      event_gen_.InitSendEvent<kProtocolHTTP>(kClientMaskedText);
  std::unique_ptr<SocketDataEvent> req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kClientPing);

  ConnTracker tracker;
  tracker.InitProtocolState<http::StateWrapper>();
  tracker.AddControlEvent(conn);
  tracker.AddDataEvent(std::move(req0));
  tracker.AddDataEvent(std::move(resp0));
  tracker.AddDataEvent(std::move(req1));

  std::vector<http::Record> http_records = tracker.ProcessToRecords<http::ProtocolTraits>();
  ASSERT_THAT(http_records, SizeIs(1));
  EXPECT_EQ(http_records[0].resp.resp_status, 101);

  EXPECT_TRUE(tracker.MaybeUpgradeToWebSocket());
  tracker.IterationPostTick();
  EXPECT_EQ(tracker.protocol(), kProtocolWebSocket);
  EXPECT_NE(tracker.state(), ConnTracker::State::kDisabled);

  std::vector<websocket::Record> ws_records = tracker.ProcessToRecords<websocket::ProtocolTraits>();
  tracker.IterationPostTick();
  ASSERT_THAT(ws_records, SizeIs(2));
  EXPECT_EQ(ws_records[0].msg.type, message_type_t::kRequest);
  EXPECT_EQ(ws_records[0].msg.payload, "Hello");
  EXPECT_EQ(ws_records[1].msg.type, message_type_t::kResponse);
  EXPECT_EQ(ws_records[1].msg.payload, "hi");

  tracker.AddDataEvent(std::move(req2));
  ws_records = tracker.ProcessToRecords<websocket::ProtocolTraits>();
  tracker.IterationPostTick();
  ASSERT_THAT(ws_records, SizeIs(1));
  EXPECT_EQ(ws_records[0].msg.opcode, websocket::Opcode::kPing);
  EXPECT_NE(tracker.state(), ConnTracker::State::kDisabled);
}

TEST_F(ConnTrackerTest, TrackerUpgradesToWebSocketIfTheHandshakeIsLate) {
  constexpr std::string_view kMaskedHello0 =
      "\x81\x87\x9b\x8c\x0a\x3d\xf3\xe9\x66\x51\xf4\xa1\x3a"sv;
  constexpr std::string_view kMaskedHello1 =
      "\x81\x87\x9d\x88\xd2\xcd\xf5\xed\xbe\xa1\xf2\xa5\xe3"sv;
  constexpr std::string_view kMaskedBinary = "\x82\x84\x73\x4a\x43\xbe\x72\x48\x2b\xd7"sv;
  constexpr std::string_view kMaskedClose = "\x88\x82\x39\x06\x5a\x72\x3a\xee"sv;

  // The bytes of a TLS handshake, which are not captured, come first.
  const std::string tls_handshake(1760, 'x');
  struct socket_control_event_t conn = event_gen_.InitConn();
  event_gen_.InitSendEvent<kProtocolHTTP>(tls_handshake);
  event_gen_.InitRecvEvent<kProtocolHTTP>(tls_handshake);
  auto req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq);
  auto resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPUpgradeResp);
  auto req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kMaskedHello0);
  auto resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>("\x81\x07hello-0"sv);
  auto req2 = event_gen_.InitSendEvent<kProtocolHTTP>(kMaskedHello1);
  auto resp2 = event_gen_.InitRecvEvent<kProtocolHTTP>("\x81\x07hello-1"sv);
  auto req3 = event_gen_.InitSendEvent<kProtocolHTTP>(kMaskedBinary);
  auto resp3 = event_gen_.InitRecvEvent<kProtocolHTTP>("\x81\x04\x01\x02hi"sv);
  auto req4 = event_gen_.InitSendEvent<kProtocolHTTP>(kMaskedClose);

  ConnTracker tracker;
  tracker.InitProtocolState<http::StateWrapper>();
  tracker.AddDataEvent(std::move(req3));
  tracker.AddDataEvent(std::move(resp3));
  tracker.AddControlEvent(conn);
  EXPECT_THAT(tracker.ProcessToRecords<http::ProtocolTraits>(), IsEmpty());
  EXPECT_FALSE(tracker.MaybeUpgradeToWebSocket());
  tracker.IterationPostTick();

  tracker.AddDataEvent(std::move(req0));
  tracker.AddDataEvent(std::move(resp0));
  tracker.AddDataEvent(std::move(req1));
  tracker.AddDataEvent(std::move(resp1));
  tracker.AddDataEvent(std::move(req2));
  tracker.AddDataEvent(std::move(resp2));
  tracker.AddDataEvent(std::move(req4));
  std::vector<http::Record> http_records = tracker.ProcessToRecords<http::ProtocolTraits>();
  ASSERT_THAT(http_records, SizeIs(1));
  EXPECT_EQ(http_records[0].resp.resp_status, 101);
  ASSERT_TRUE(tracker.MaybeUpgradeToWebSocket());
  tracker.IterationPostTick();

  std::vector<std::string> sent;
  std::vector<std::string> received;
  for (const auto& record : tracker.ProcessToRecords<websocket::ProtocolTraits>()) {
    if (!websocket::IsControl(record.msg.opcode)) {
      auto& payloads = record.msg.type == message_type_t::kRequest ? sent : received;
      payloads.push_back(record.msg.payload);
    }
  }
  EXPECT_THAT(sent, ElementsAre("hello-0", "hello-1", "\x01\x02hi"));
  EXPECT_THAT(received, ElementsAre("hello-0", "hello-1", "\x01\x02hi"));
  TEST_F(ConnTrackerTest, TrackerWebSocketUpgradeKeepsMessagesAheadOfLostBytes) {
    constexpr std::string_view kServerText = "\x81\x02hi"sv;
    constexpr std::string_view kClientText = "\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58"sv;

    // All of it arrives in one iteration. The second message of each side is lost.
    struct socket_control_event_t conn = event_gen_.InitConn();
    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(conn);
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq));
    tracker.AddDataEvent(
        event_gen_.InitRecvEvent<kProtocolHTTP>(absl::StrCat(kHTTPUpgradeResp, kServerText)));
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kClientText));
    event_gen_.InitSendEvent<kProtocolHTTP>(kClientText);
    event_gen_.InitRecvEvent<kProtocolHTTP>(kServerText);
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kClientText));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kServerText));

    ASSERT_THAT(tracker.ProcessToRecords<http::ProtocolTraits>(), SizeIs(1));
    ASSERT_TRUE(tracker.MaybeUpgradeToWebSocket());
    tracker.IterationPostTick();

    std::vector<websocket::Record> records = tracker.ProcessToRecords<websocket::ProtocolTraits>();
    tracker.IterationPostTick();
    ASSERT_THAT(records, SizeIs(4));
    EXPECT_EQ(records[0].msg.payload, "Hello");
    EXPECT_FALSE(records[0].msg.after_gap);
    EXPECT_EQ(records[1].msg.payload, "Hello");
    EXPECT_TRUE(records[1].msg.after_gap);
    EXPECT_EQ(records[2].msg.payload, "hi");
    EXPECT_FALSE(records[2].msg.after_gap);
    EXPECT_EQ(records[3].msg.payload, "hi");
    EXPECT_TRUE(records[3].msg.after_gap);
    EXPECT_NE(tracker.state(), ConnTracker::State::kDisabled);
  }

  TEST_F(ConnTrackerTest, TrackerWebSocketUpgradeLearnsOfBytesLostRightAfterIt) {
    constexpr std::string_view kServerText = "\x81\x02hi"sv;

    struct socket_control_event_t conn = event_gen_.InitConn();
    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(conn);
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPUpgradeResp));
    event_gen_.InitRecvEvent<kProtocolHTTP>(kServerText);
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kServerText));

    ASSERT_THAT(tracker.ProcessToRecords<http::ProtocolTraits>(), SizeIs(1));
    ASSERT_TRUE(tracker.MaybeUpgradeToWebSocket());

    std::vector<websocket::Record> records = tracker.ProcessToRecords<websocket::ProtocolTraits>();
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "hi");
    EXPECT_TRUE(records[0].msg.after_gap);
  }

  TEST_F(ConnTrackerTest, TrackerGoesOnWithHTTPAfterARejectedUpgrade) {
    const auto request = [](std::string_view path) {
      return absl::StrCat("GET ", path, " HTTP/1.1\r\nHost: example.com\r\n\r\n");
    };
    constexpr std::string_view kRejection = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
    constexpr std::string_view kOK = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";

    struct socket_control_event_t conn = event_gen_.InitConn();
    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(conn);
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kRejection));
    // These requests arrive before it is known that the upgrade was rejected. One is lost.
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(request("/first")));
    std::unique_ptr<SocketDataEvent> first_response = event_gen_.InitRecvEvent<kProtocolHTTP>(kOK);
    event_gen_.InitSendEvent<kProtocolHTTP>(request("/lost"));
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(request("/second")));
    std::unique_ptr<SocketDataEvent> second_response = event_gen_.InitRecvEvent<kProtocolHTTP>(kOK);

    std::vector<http::Record> records = tracker.ProcessToRecords<http::ProtocolTraits>();
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].resp.resp_status, 400);
    EXPECT_FALSE(tracker.MaybeUpgradeToWebSocket());
    tracker.IterationPostTick();

    tracker.AddDataEvent(std::move(first_response));
    tracker.AddDataEvent(std::move(second_response));
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(request("/third")));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kOK));
    records = tracker.ProcessToRecords<http::ProtocolTraits>();
    ASSERT_THAT(records, SizeIs(3));
    EXPECT_EQ(records[0].req.req_path, "/first");
    EXPECT_EQ(records[1].req.req_path, "/second");
    EXPECT_EQ(records[2].req.req_path, "/third");
  }

  // What the client sent behind lost bytes is parsed as soon as the upgrade was refused, also if
  // nothing more arrives of the client.
  TEST_F(ConnTrackerTest, TrackerLooksAtRequestsAgainAfterARejectedUpgrade) {
    constexpr std::string_view kRequest = "GET /kept HTTP/1.1\r\nHost: example.com\r\n\r\n";
    constexpr std::string_view kRejection = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
    constexpr std::string_view kOK = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";

    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(event_gen_.InitConn());
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kRejection));
    event_gen_.InitSendEvent<kProtocolHTTP>(kRequest);  // Lost.
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kRequest));
    std::vector<http::Record> records = tracker.ProcessToRecords<http::ProtocolTraits>();
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].resp.resp_status, 400);

    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kOK));
    records = tracker.ProcessToRecords<http::ProtocolTraits>();
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].req.req_path, "/kept");
    EXPECT_EQ(records[0].resp.resp_status, 200);
  }

  // The response to an earlier request says nothing about the upgrade that the client asked for
  // after it: the first frames can arrive in the same iteration as the response that accepts it.
  TEST_F(ConnTrackerTest, TrackerWebSocketUpgradeOnAConnectionThatWasUsedBefore) {
    constexpr std::string_view kRequest = "GET /page HTTP/1.1\r\nHost: example.com\r\n\r\n";
    constexpr std::string_view kOK = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    constexpr std::string_view kClientText = "\x81\x02hi";

    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(event_gen_.InitConn());
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kRequest));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kOK));
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq));
    EXPECT_THAT(tracker.ProcessToRecords<http::ProtocolTraits>(), SizeIs(1));
    EXPECT_FALSE(tracker.MaybeUpgradeToWebSocket());

    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPUpgradeResp));
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kClientText));
    EXPECT_THAT(tracker.ProcessToRecords<http::ProtocolTraits>(), SizeIs(1));
    ASSERT_TRUE(tracker.MaybeUpgradeToWebSocket());

    const std::vector<websocket::Record> records =
        tracker.ProcessToRecords<websocket::ProtocolTraits>();
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "hi");
  }

  // The tracer gives up on a connection if much of it cannot be parsed. That does not count what
  // could not be parsed before the upgrade.
  TEST_F(ConnTrackerTest, TrackerWebSocketUpgradeForgetsWhatWasNotHTTP) {
    constexpr std::string_view kNotAResponse = "the rest of a body";
    constexpr std::string_view kRequest = "GET /page HTTP/1.1\r\nHost: example.com\r\n\r\n";
    constexpr std::string_view kOK = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    constexpr std::string_view kServerText = "\x81\x02hi";
    // With the two responses, one more than it takes to judge the connection.
    constexpr int kInvalid = 4;

    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(event_gen_.InitConn());
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kRequest));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kOK));
    EXPECT_THAT(tracker.ProcessToRecords<http::ProtocolTraits>(), SizeIs(1));
    tracker.IterationPostTick();
    for (int i = 0; i < kInvalid; ++i) {
      tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kNotAResponse));
      tracker.ProcessToRecords<http::ProtocolTraits>();
      tracker.IterationPostTick();
    }
    EXPECT_EQ(tracker.recv_data().stat_invalid_frames(), kInvalid);

    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPUpgradeResp));
    tracker.ProcessToRecords<http::ProtocolTraits>();
    EXPECT_GT(tracker.recv_data().ParseFailureRate(), 0.5);
    ASSERT_TRUE(tracker.MaybeUpgradeToWebSocket());
    EXPECT_EQ(tracker.recv_data().stat_invalid_frames(), 0);
    EXPECT_EQ(tracker.recv_data().stat_valid_frames(), 0);
    EXPECT_EQ(tracker.GetStat(ConnTracker::StatKey::kValidRecords), 0);
    tracker.IterationPostTick();
    ASSERT_NE(tracker.state(), ConnTracker::State::kDisabled);

    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kServerText));
    const std::vector<websocket::Record> records =
        tracker.ProcessToRecords<websocket::ProtocolTraits>();
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "hi");
  }

  TEST_F(ConnTrackerTest, TrackerWebSocketUpgradeKeepsSubprotocol) {
    constexpr std::string_view kExecReq =
        "GET /exec/ns/pod/ctr?command=hostname&output=1 HTTP/1.1\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Protocol: v5.channel.k8s.io\r\n"
        "\r\n";
    constexpr std::string_view kExecResp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Protocol: v5.channel.k8s.io\r\n"
        "\r\n";
    constexpr std::string_view kStdout = "\x82\x05\x01pod\n"sv;

    struct socket_control_event_t conn = event_gen_.InitConn();
    std::unique_ptr<SocketDataEvent> req0 = event_gen_.InitSendEvent<kProtocolHTTP>(kExecReq);
    std::unique_ptr<SocketDataEvent> resp0 =
        event_gen_.InitRecvEvent<kProtocolHTTP>(absl::StrCat(kExecResp, kStdout));

    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(conn);
    tracker.AddDataEvent(std::move(req0));
    tracker.AddDataEvent(std::move(resp0));
    tracker.ProcessToRecords<http::ProtocolTraits>();
    ASSERT_TRUE(tracker.MaybeUpgradeToWebSocket());
    tracker.IterationPostTick();

    auto* state = tracker.protocol_state<websocket::StateWrapper>();
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->global.subprotocol, "v5.channel.k8s.io");
    EXPECT_EQ(state->global.path, "/exec/ns/pod/ctr?command=hostname&output=1");

    std::vector<websocket::Record> ws_records =
        tracker.ProcessToRecords<websocket::ProtocolTraits>();
    ASSERT_THAT(ws_records, SizeIs(1));
    EXPECT_EQ(ws_records[0].kind, websocket::RecordKind::kExec);
    EXPECT_EQ(ws_records[0].msg.payload, "hostname");
  }

  class WebSocketDeflateConnTrackerTest : public ConnTrackerTest {
   protected:
    static constexpr std::string_view kReq =
        "GET /chat HTTP/1.1\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits\r\n"
        "\r\n";
    static constexpr std::string_view kResp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Extensions: permessage-deflate\r\n"
        "\r\n";
    // Frames of the server with "Hello" as the first and as the second compressed message
    // (RFC 7692, sections 7.2.3.1 and 7.2.3.2). The second one refers to the first.
    static constexpr std::string_view kHello = "\xc1\x07\xf2\x48\xcd\xc9\xc9\x07\x00"sv;
    static constexpr std::string_view kHelloAgain = "\xc1\x05\xf2\x00\x11\x00\x00"sv;

    void Upgrade() {
      tracker_.set_current_time(time_);
      tracker_.InitProtocolState<http::StateWrapper>();
      tracker_.AddControlEvent(event_gen_.InitConn());
      tracker_.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kReq));
      tracker_.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kResp));
      tracker_.ProcessToRecords<http::ProtocolTraits>();
      ASSERT_TRUE(tracker_.MaybeUpgradeToWebSocket());
      tracker_.IterationPostTick();
    }

    std::vector<websocket::Record> Receive(std::string_view data) {
      tracker_.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(data));
      std::vector<websocket::Record> records =
          tracker_.ProcessToRecords<websocket::ProtocolTraits>();
      tracker_.IterationPostTick();
      return records;
    }

    // Lets time pass, and has the tracker do what it does with a connection at the end of an
    // iteration in which nothing arrived (SocketTraceConnector::TransferStream()).
    void Pass(std::chrono::seconds duration) {
      constexpr size_t kFrameSizeLimitBytes = 1024 * 1024;
      constexpr size_t kBufferSizeLimitBytes = 1024 * 1024;
      constexpr std::chrono::seconds kFrameExpiry{60};
      constexpr std::chrono::seconds kBufferExpiry{10};

      time_ += duration;
      tracker_.set_current_time(time_);
      EXPECT_THAT(tracker_.ProcessToRecords<websocket::ProtocolTraits>(), IsEmpty());
      tracker_.Cleanup<websocket::ProtocolTraits>(kFrameSizeLimitBytes, kBufferSizeLimitBytes,
                                                  time_ - kFrameExpiry, time_ - kBufferExpiry);
      tracker_.IterationPostTick();
    }

    const websocket::State& global() {
      return tracker_.protocol_state<websocket::StateWrapper>()->global;
    }

    std::chrono::time_point<std::chrono::steady_clock> time_{std::chrono::hours(1)};
    ConnTracker tracker_;
  };

  TEST_F(WebSocketDeflateConnTrackerTest, UpgradeKeepsExtensions) {
    Upgrade();

    auto* state = tracker_.protocol_state<websocket::StateWrapper>();
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->global.extensions, "permessage-deflate");
  }

  TEST_F(WebSocketDeflateConnTrackerTest, CompressedMessagesAreInflatedOverSeveralIterations) {
    PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
    Upgrade();

    for (std::string_view frame : {kHello, kHelloAgain, kHelloAgain}) {
      std::vector<websocket::Record> records = Receive(frame);
      ASSERT_THAT(records, SizeIs(1));
      EXPECT_TRUE(records[0].msg.compressed);
      EXPECT_EQ(records[0].msg.payload, "Hello");
      EXPECT_EQ(records[0].msg.payload_size, 5U);
    }
  }

  TEST_F(WebSocketDeflateConnTrackerTest, CompressedMessagesAreRemovedByDefault) {
    Upgrade();

    std::vector<websocket::Record> records = Receive(kHello);
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_TRUE(records[0].msg.compressed);
    EXPECT_EQ(records[0].msg.payload, "<removed: compressed>");
  }

  TEST_F(WebSocketDeflateConnTrackerTest, NothingIsInflatedAfterLostBytes) {
    PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
    Upgrade();

    std::vector<websocket::Record> records = Receive(kHello);
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "Hello");

    // An event that does not arrive.
    PX_UNUSED(event_gen_.InitRecvEvent<kProtocolHTTP>(kHelloAgain));

    records = Receive(kHelloAgain);
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "<removed: compressed>");
    EXPECT_EQ(records[0].msg.payload_size, 5U);

    // Nor after that: the window of the server is unknown from here on.
    records = Receive(kHello);
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "<removed: compressed>");
  }

  TEST_F(WebSocketDeflateConnTrackerTest, WindowOfACompressedSideOutlastsAPause) {
    PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
    Upgrade();

    std::vector<websocket::Record> records = Receive(kHello);
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "Hello");

    // Longer than a connection may be idle before the tracker drops what it holds of it.
    Pass(ConnTracker::InactivityDuration() + std::chrono::seconds(1));
    EXPECT_NE(tracker_.state(), ConnTracker::State::kDisabled);
    EXPECT_EQ(global().extensions, "permessage-deflate");
    EXPECT_EQ(global().path, "/chat");

    // The second message refers to the first one.
    records = Receive(kHelloAgain);
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_TRUE(records[0].msg.compressed);
    EXPECT_EQ(records[0].msg.payload, "Hello");
    EXPECT_EQ(records[0].req_path, "/chat");
    EXPECT_FALSE(records[0].msg.after_gap);
  }

  TEST_F(WebSocketDeflateConnTrackerTest, CompressedFramesAreValidAfterManyPauses) {
    Upgrade();

    // Frames that are only valid on a connection that agreed on an extension.
    for (int i = 0; i < 10; ++i) {
      std::vector<websocket::Record> records = Receive(i == 0 ? kHello : kHelloAgain);
      ASSERT_THAT(records, SizeIs(1)) << i;
      EXPECT_EQ(records[0].msg.payload, "<removed: compressed>") << i;
      Pass(ConnTracker::InactivityDuration() + std::chrono::seconds(1));
      ASSERT_NE(tracker_.state(), ConnTracker::State::kDisabled) << i;
    }
    EXPECT_EQ(tracker_.recv_data().stat_invalid_frames(), 0);
  }

  TEST_F(WebSocketDeflateConnTrackerTest, MessageThatArrivesSlowlyIsWhole) {
    PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
    Upgrade();

    // Each pause is longer than a parser may make no progress before its stream looks for a frame
    // further on, and the pauses together are longer than a stream keeps bytes that its parser is
    // stuck on.
    EXPECT_THAT(Receive(kHello.substr(0, 2)), IsEmpty());
    Pass(std::chrono::seconds(6));
    EXPECT_THAT(Receive(kHello.substr(2, 3)), IsEmpty());
    Pass(std::chrono::seconds(6));
    EXPECT_THAT(Receive(kHello.substr(5, 3)), IsEmpty());
    Pass(std::chrono::seconds(6));
    std::vector<websocket::Record> records = Receive(kHello.substr(8));

    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "Hello");
    EXPECT_EQ(records[0].msg.fragments, 1U);
    EXPECT_FALSE(records[0].msg.after_gap);
    EXPECT_EQ(tracker_.recv_data().stat_invalid_frames(), 0);

    records = Receive(kHelloAgain);
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "Hello");
  }

  TEST_F(WebSocketDeflateConnTrackerTest, HeaderThatArrivesSlowlyIsNoGap) {
    PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
    Upgrade();

    // Not as long as a stream keeps the bytes that its parser is stuck on.
    EXPECT_THAT(Receive(kHello.substr(0, 1)), IsEmpty());
    Pass(std::chrono::seconds(6));
    std::vector<websocket::Record> records = Receive(kHello.substr(1));

    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].msg.payload, "Hello");
    EXPECT_FALSE(records[0].msg.after_gap);
    EXPECT_EQ(tracker_.recv_data().stat_invalid_frames(), 0);
  }

  TEST_F(WebSocketDeflateConnTrackerTest, HeaderThatIsDroppedCostsItsFrameAndNoMore) {
    PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
    Upgrade();

    std::vector<websocket::Record> records = Receive(kHello);
    ASSERT_THAT(records, SizeIs(1));

    // The stream drops the beginning of a header on which its parser made no progress for longer
    // than it keeps such bytes.
    EXPECT_THAT(Receive(kHelloAgain.substr(0, 1)), IsEmpty());
    Pass(std::chrono::seconds(6));
    Pass(std::chrono::seconds(6));
    EXPECT_THAT(Receive(kHelloAgain.substr(1)), IsEmpty());

    // What the two sides agreed on is still known, so that the next frame is a valid one. The
    // window of the server is not known any more.
    EXPECT_EQ(global().extensions, "permessage-deflate");
    EXPECT_EQ(global().path, "/chat");
    records = Receive(kHelloAgain);
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_TRUE(records[0].msg.compressed);
    EXPECT_EQ(records[0].msg.payload, "<removed: compressed>");
    EXPECT_TRUE(records[0].msg.after_gap);
    EXPECT_NE(tracker_.state(), ConnTracker::State::kDisabled);
  }

  // A WebSocket connection is the only one that outlasts a pause.
  TEST_F(ConnTrackerTest, NothingIsHeldOfAnHTTPConnectionThatIsIdle) {
    std::chrono::time_point<std::chrono::steady_clock> time{std::chrono::hours(1)};
    ConnTracker tracker;
    tracker.set_current_time(time);
    tracker.AddControlEvent(event_gen_.InitConn());
    tracker.AddDataEvent(
        event_gen_.InitSendEvent<kProtocolHTTP>(absl::StrCat(kHTTPUpgradeReq, "GET /par")));
    tracker.ProcessToRecords<http::ProtocolTraits>();

    time += ConnTracker::InactivityDuration();
    tracker.set_current_time(time);
    tracker.IterationPostTick();
    EXPECT_EQ(tracker.send_data().data_buffer().size(), 8U);
    ASSERT_NE(tracker.protocol_state<http::StateWrapper>(), nullptr);
    EXPECT_TRUE(tracker.protocol_state<http::StateWrapper>()->global.websocket_upgrade_requested);

    tracker.set_current_time(time + std::chrono::seconds(1));
    tracker.IterationPostTick();
    EXPECT_TRUE(tracker.send_data().data_buffer().empty());
    EXPECT_EQ(tracker.protocol_state<http::StateWrapper>(), nullptr);
    EXPECT_NE(tracker.state(), ConnTracker::State::kDisabled);
  }

  // If the parser is stuck on the bytes of one side, they are dropped, and with them what is known
  // about the connection.
  TEST_F(ConnTrackerTest, StateOfAnHTTPConnectionIsResetIfASideIsStuck) {
    constexpr size_t kSizeLimitBytes = 1024 * 1024;
    constexpr std::chrono::seconds kExpiry{10};
    const struct {
      std::string_view name;
      std::string_view sent;
      std::string_view received;
      bool reset;
    } kCases[] = {
        {"none", "", "", false},
        {"the client", "GET /par", "", true},
        {"the server", "", "HTTP/1.1 4", true},
    };
    for (const auto& c : kCases) {
      SCOPED_TRACE(c.name);
      std::chrono::time_point<std::chrono::steady_clock> time{std::chrono::hours(1)};
      testing::EventGenerator event_gen(&mock_clock_);
      ConnTracker tracker;
      tracker.set_current_time(time);
      tracker.AddControlEvent(event_gen.InitConn());
      tracker.AddDataEvent(
          event_gen.InitSendEvent<kProtocolHTTP>(absl::StrCat(kHTTPUpgradeReq, c.sent)));
      if (!c.received.empty()) {
        tracker.AddDataEvent(event_gen.InitRecvEvent<kProtocolHTTP>(c.received));
      }
      tracker.ProcessToRecords<http::ProtocolTraits>();

      time += 2 * kExpiry;
      tracker.set_current_time(time);
      tracker.ProcessToRecords<http::ProtocolTraits>();
      auto* state = tracker.protocol_state<http::StateWrapper>();
      ASSERT_NE(state, nullptr);
      EXPECT_TRUE(state->global.websocket_upgrade_requested);

      tracker.Cleanup<http::ProtocolTraits>(kSizeLimitBytes, kSizeLimitBytes, time - kExpiry,
                                            time - kExpiry);
      EXPECT_EQ(state->global.websocket_upgrade_requested, !c.reset);
      EXPECT_TRUE(tracker.send_data().data_buffer().empty());
      EXPECT_TRUE(tracker.recv_data().data_buffer().empty());
    }
  }

  TEST_F(ConnTrackerTest, TrackerWebSocketSubprotocolOutlastsAPause) {
    constexpr std::string_view kExecReq =
        "GET /exec/ns/pod/ctr?command=hostname&output=1 HTTP/1.1\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Protocol: v5.channel.k8s.io\r\n"
        "\r\n";
    constexpr std::string_view kExecResp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Protocol: v5.channel.k8s.io\r\n"
        "\r\n";
    constexpr std::string_view kStdout = "\x82\x05\x01pod\n"sv;
    std::chrono::time_point<std::chrono::steady_clock> time{std::chrono::hours(1)};

    ConnTracker tracker;
    tracker.set_current_time(time);
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(event_gen_.InitConn());
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kExecReq));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(absl::StrCat(kExecResp, kStdout)));
    tracker.ProcessToRecords<http::ProtocolTraits>();
    ASSERT_TRUE(tracker.MaybeUpgradeToWebSocket());
    tracker.IterationPostTick();

    std::vector<websocket::Record> records = tracker.ProcessToRecords<websocket::ProtocolTraits>();
    tracker.IterationPostTick();
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].kind, websocket::RecordKind::kExec);

    // A shell that is left alone for longer than a connection may be idle before the tracker
    // drops what it holds of it.
    time += ConnTracker::InactivityDuration() + std::chrono::seconds(1);
    tracker.set_current_time(time);
    tracker.IterationPostTick();

    auto* state = tracker.protocol_state<websocket::StateWrapper>();
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->global.subprotocol, "v5.channel.k8s.io");
    EXPECT_EQ(state->global.path, "/exec/ns/pod/ctr?command=hostname&output=1");

    // What the server sends next is output of the session, and no message of its own.
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kStdout));
    tracker.AddControlEvent(event_gen_.InitClose());
    records.clear();
    for (int i = 0; i < 3; ++i) {
      for (websocket::Record& record : tracker.ProcessToRecords<websocket::ProtocolTraits>()) {
        records.push_back(std::move(record));
      }
    }
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].kind, websocket::RecordKind::kExit);
    EXPECT_EQ(records[0].subprotocol, "v5.channel.k8s.io");
    EXPECT_THAT(records[0].output, HasSubstr("pod\n"));
  }

  TEST_F(ConnTrackerTest, TrackerWebSocketSessionClosedWithoutStatusIsFlushed) {
    constexpr std::string_view kExecReq =
        "GET /exec/ns/pod/ctr?command=hostname&output=1 HTTP/1.1\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Protocol: v5.channel.k8s.io\r\n"
        "\r\n";
    constexpr std::string_view kExecResp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Protocol: v5.channel.k8s.io\r\n"
        "\r\n";
    constexpr std::string_view kStdout = "\x82\x05\x01pod\n"sv;

    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(event_gen_.InitConn());
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kExecReq));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(absl::StrCat(kExecResp, kStdout)));
    tracker.AddControlEvent(event_gen_.InitClose());
    tracker.ProcessToRecords<http::ProtocolTraits>();
    ASSERT_TRUE(tracker.MaybeUpgradeToWebSocket());
    tracker.IterationPostTick();

    std::vector<websocket::Record> first = tracker.ProcessToRecords<websocket::ProtocolTraits>();
    ASSERT_THAT(first, SizeIs(1));
    EXPECT_EQ(first[0].kind, websocket::RecordKind::kExec);

    std::vector<websocket::Record> second = tracker.ProcessToRecords<websocket::ProtocolTraits>();
    ASSERT_THAT(second, SizeIs(1));
    EXPECT_EQ(second[0].kind, websocket::RecordKind::kExit);
    EXPECT_EQ(second[0].msg.payload, "");
    EXPECT_EQ(second[0].output, "pod\n");

    EXPECT_THAT(tracker.ProcessToRecords<websocket::ProtocolTraits>(), IsEmpty());
  }

  TEST_F(ConnTrackerTest, TrackerWebSocketCloseAfterUpgradeIsRecorded) {
    struct socket_control_event_t conn = event_gen_.InitConn();
    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(conn);
    tracker.AddDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq));
    tracker.AddDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPUpgradeResp));
    tracker.ProcessToRecords<http::ProtocolTraits>();
    ASSERT_TRUE(tracker.MaybeUpgradeToWebSocket());
    EXPECT_FALSE(tracker.protocol_state<websocket::StateWrapper>()->global.conn_closed);

    tracker.AddControlEvent(event_gen_.InitClose());

    EXPECT_TRUE(tracker.protocol_state<websocket::StateWrapper>()->global.conn_closed);
  }

  TEST_F(ConnTrackerTest, TrackerHTTPUpgradeRejectedStaysHTTP) {
    constexpr std::string_view kRejectResp =
        "HTTP/1.1 403 Forbidden\r\n"
        "Content-Length: 0\r\n"
        "\r\n";

    struct socket_control_event_t conn = event_gen_.InitConn();
    std::unique_ptr<SocketDataEvent> req0 =
        event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPUpgradeReq);
    std::unique_ptr<SocketDataEvent> resp0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kRejectResp);
    std::unique_ptr<SocketDataEvent> req1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq1);
    std::unique_ptr<SocketDataEvent> resp1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp1);

    ConnTracker tracker;
    tracker.InitProtocolState<http::StateWrapper>();
    tracker.AddControlEvent(conn);
    tracker.AddDataEvent(std::move(req0));
    tracker.AddDataEvent(std::move(resp0));

    std::vector<http::Record> records = tracker.ProcessToRecords<http::ProtocolTraits>();
    EXPECT_FALSE(tracker.MaybeUpgradeToWebSocket());
    tracker.IterationPostTick();
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(records[0].resp.resp_status, 403);

    tracker.AddDataEvent(std::move(req1));
    tracker.AddDataEvent(std::move(resp1));
    records = tracker.ProcessToRecords<http::ProtocolTraits>();
    tracker.IterationPostTick();
    ASSERT_THAT(records, SizeIs(1));
    EXPECT_EQ(tracker.protocol(), kProtocolHTTP);
    EXPECT_NE(tracker.state(), ConnTracker::State::kDisabled);
  }

  TEST_F(ConnTrackerTest, DataEventsChangesCounter) {
    auto frame0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPReq0);
    auto frame1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPResp0);

    ConnTracker tracker;

    EXPECT_EQ(0, tracker.GetStat(ConnTracker::StatKey::kBytesRecv));
    EXPECT_EQ(0, tracker.GetStat(ConnTracker::StatKey::kBytesSent));

    tracker.AddDataEvent(std::move(frame0));
    tracker.AddDataEvent(std::move(frame1));

    EXPECT_EQ(kHTTPReq0.size(), tracker.GetStat(ConnTracker::StatKey::kBytesRecv));
    EXPECT_EQ(kHTTPResp0.size(), tracker.GetStat(ConnTracker::StatKey::kBytesSent));
  }

  TEST_F(ConnTrackerTest, MemUsage) {
    testing::MockClock mock_clock;
    testing::EventGenerator event_gen_(&mock_clock);
    struct socket_control_event_t conn = event_gen_.InitConn(kRoleServer);
    auto frame0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPReq0);
    auto frame1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPResp0);

    ConnTracker tracker;
    tracker.InitFrames<http::stream_id_t, http::Message>();

    // Initial memory use is not 0, because the DataStreamBuffer has a small initial capacity.
    size_t mem_usage = tracker.MemUsage<http::ProtocolTraits>();
    EXPECT_GT(mem_usage, 0);
    EXPECT_LT(mem_usage, 50);

    // After adding events, the size should reflect that.
    tracker.AddControlEvent(std::move(conn));
    tracker.AddDataEvent(std::move(frame0));
    mem_usage = tracker.MemUsage<http::ProtocolTraits>();
    EXPECT_GE(mem_usage, kHTTPReq0.size());

    // ProcessToRecords should move the data to the parsed messages,
    // but since the response has not arrived yet, most of the memory should still be used.
    tracker.ProcessToRecords<http::ProtocolTraits>();
    mem_usage = tracker.MemUsage<http::ProtocolTraits>();
    EXPECT_GE(mem_usage, kHTTPReq0.size());

    // Second event should increase the size further.
    tracker.AddDataEvent(std::move(frame1));
    mem_usage = tracker.MemUsage<http::ProtocolTraits>();
    EXPECT_GE(mem_usage, kHTTPReq0.size() + kHTTPResp0.size());

    // This iteration of ProcessToRecords should output a record and the size should go back to
    // zero.
    tracker.ProcessToRecords<http::ProtocolTraits>();
    // Set expiry_timestamp to 0 to prevent Cleanup from expiring data based on timestamp.
    std::chrono::time_point<std::chrono::steady_clock> expiry_timestamp;
    tracker.Cleanup<http::ProtocolTraits>(1024 * 1024, 1024 * 1024, expiry_timestamp,
                                          expiry_timestamp);
    mem_usage = tracker.MemUsage<http::ProtocolTraits>();
    EXPECT_GT(mem_usage, 0);
    EXPECT_LT(mem_usage, 50);
  }

  TEST_F(ConnTrackerTest, BufferClearedAfterExpiration) {
    // Use incomplete data to make it stuck.
    auto data0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(0, 10));
    auto data1 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);

    ConnTracker tracker;

    // Set limit and expiry very large to make them non-factors.
    int frame_size_limit_bytes = 10000;
    int buffer_size_limit_bytes = 10000;
    auto frame_expiry_timestamp = now() - std::chrono::seconds(10000);
    auto buffer_expiry_timestamp = now() - std::chrono::seconds(10000);

    tracker.AddDataEvent(std::move(data0));
    tracker.ProcessToRecords<http::ProtocolTraits>();
    tracker.Cleanup<http::ProtocolTraits>(frame_size_limit_bytes, buffer_size_limit_bytes,
                                          frame_expiry_timestamp, buffer_expiry_timestamp);
    EXPECT_FALSE(tracker.req_data()->data_buffer().empty());

    // After buffer expires upon timeout, all data in the buffer is purged.
    buffer_expiry_timestamp = now();
    tracker.ProcessToRecords<http::ProtocolTraits>();
    tracker.Cleanup<http::ProtocolTraits>(frame_size_limit_bytes, buffer_size_limit_bytes,
                                          frame_expiry_timestamp, buffer_expiry_timestamp);
    EXPECT_TRUE(tracker.req_data()->data_buffer().empty());

    // Set the buffer_expiry_timestamp to a long time ago, so next event is kept.
    buffer_expiry_timestamp = now() - std::chrono::seconds(10000);
    tracker.AddDataEvent(std::move(data1));
    tracker.ProcessToRecords<http::ProtocolTraits>();
    tracker.Cleanup<http::ProtocolTraits>(frame_size_limit_bytes, buffer_size_limit_bytes,
                                          frame_expiry_timestamp, buffer_expiry_timestamp);
    EXPECT_EQ((tracker.req_data()->Frames<http::stream_id_t, http::Message>()[0].size()), 1);
  }

  TEST_F(ConnTrackerTest, BufferTruncatedBeyondSizeLimit) {
    auto data0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0.substr(0, 20));

    ConnTracker tracker;

    int frame_size_limit_bytes = 10000;
    int buffer_size_limit_bytes = 10;
    auto frame_expiry_timestamp = now() - std::chrono::seconds(10000);
    auto buffer_expiry_timestamp = now() - std::chrono::seconds(10000);

    tracker.AddDataEvent(std::move(data0));
    tracker.ProcessToRecords<http::ProtocolTraits>();
    tracker.Cleanup<http::ProtocolTraits>(frame_size_limit_bytes, buffer_size_limit_bytes,
                                          frame_expiry_timestamp, buffer_expiry_timestamp);
    EXPECT_EQ(tracker.req_data()->data_buffer().size(), buffer_size_limit_bytes);
    EXPECT_THAT((tracker.req_frames<http::stream_id_t, http::Message>()[0]), IsEmpty());
  }

  TEST_F(ConnTrackerTest, MessagesErasedAfterExpiration) {
    auto frame0 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
    auto frame1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);
    auto frame2 = event_gen_.InitSendEvent<kProtocolHTTP>(kHTTPReq0);
    auto frame3 = event_gen_.InitRecvEvent<kProtocolHTTP>(kHTTPResp0);

    ConnTracker tracker;

    int frame_size_limit_bytes = 10000;
    int buffer_size_limit_bytes = 10000;
    auto frame_expiry_timestamp = now() - std::chrono::seconds(10000);
    auto buffer_expiry_timestamp = now() - std::chrono::seconds(10000);

    tracker.AddDataEvent(std::move(frame0));
    tracker.ProcessToRecords<http::ProtocolTraits>();
    tracker.Cleanup<http::ProtocolTraits>(frame_size_limit_bytes, buffer_size_limit_bytes,
                                          frame_expiry_timestamp, buffer_expiry_timestamp);
    EXPECT_THAT((tracker.req_frames<http::stream_id_t, http::Message>()[0]), SizeIs(1));

    frame_expiry_timestamp = now();
    tracker.ProcessToRecords<http::ProtocolTraits>();
    tracker.Cleanup<http::ProtocolTraits>(frame_size_limit_bytes, buffer_size_limit_bytes,
                                          frame_expiry_timestamp, buffer_expiry_timestamp);
    EXPECT_THAT((tracker.req_frames<http::stream_id_t, http::Message>()[0]), IsEmpty());
  }

  // Tests that tracker state is kDisabled if the remote address is in the cluster's CIDR range.
  TEST_F(ConnTrackerTest, DisabledForIntraClusterRemoteEndpoint) {
    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    struct socket_control_event_t conn = event_gen_.InitConn();

    // Set an address that falls in the intra-cluster address range.
    testing::SetIPv4RemoteAddr(&conn, "1.2.3.4");

    CIDRBlock cidr;
    ASSERT_OK(ParseCIDRBlock("1.2.3.4/14", &cidr));

    ConnTracker tracker;
    tracker.AddControlEvent(conn);
    tracker.SetProtocol(kProtocolHTTP, "testing");
    tracker.SetRole(kRoleClient, "testing");
    tracker.IterationPreTick(now(), {cidr}, /*proc_parser*/ nullptr, /*connections*/ nullptr);
    EXPECT_EQ(tracker.state(), ConnTracker::State::kDisabled);
    EXPECT_EQ(std::string(tracker.disable_reason()),
              std::string("No client-side tracing: Remote endpoint is inside the cluster."));
    EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords(), IsEmpty());
  }

  // Tests that client connections to the Kubernetes API server Service IP (exempted via
  // control_plane_cidrs) and to node IPs outside pod CIDRs are traced, while ordinary in-cluster
  // Service and Pod connections remain disabled.
  TEST_F(ConnTrackerTest, ControlPlaneAndNodeClientTracing) {
    CIDRBlock pod_cidr;
    CIDRBlock service_cidr;
    CIDRBlock cp_svc_cidr;
    CIDRBlock cp_ep_cidr;
    ASSERT_OK(ParseCIDRBlock("10.42.0.0/16", &pod_cidr));
    ASSERT_OK(ParseCIDRBlock("10.43.0.0/16", &service_cidr));
    ASSERT_OK(ParseCIDRBlock("10.43.0.1/32", &cp_svc_cidr));
    ASSERT_OK(ParseCIDRBlock("172.16.0.10/32", &cp_ep_cidr));

    const std::vector<CIDRBlock> cluster_cidrs = {pod_cidr, service_cidr};
    const std::vector<CIDRBlock> control_plane_cidrs = {cp_svc_cidr, cp_ep_cidr};

    auto check_client_state = [&](std::string_view ip, uint16_t port,
                                  ConnTracker::State expected_state) {
      struct socket_control_event_t conn = event_gen_.InitConn(kRoleClient);
      testing::SetIPv4RemoteAddr(&conn, ip, port);
      ConnTracker tracker;
      tracker.AddControlEvent(conn);
      tracker.SetProtocol(kProtocolHTTP, "testing");
      tracker.SetRole(kRoleClient, "testing");
      tracker.IterationPreTick(now(), cluster_cidrs, /*proc_parser*/ nullptr,
                               /*connections*/ nullptr, control_plane_cidrs);
      EXPECT_EQ(tracker.state(), expected_state) << ip << ":" << port;
    };

    // Control-plane Service IP inside ServiceCIDR is exempted and traced.
    check_client_state("10.43.0.1", 443, ConnTracker::State::kTransferring);
    // Node IP endpoints (kubelet and apiserver) outside PodCIDRs are traced.
    check_client_state("172.16.0.2", 10250, ConnTracker::State::kTransferring);
    check_client_state("172.16.0.2", 6443, ConnTracker::State::kTransferring);
    // Ordinary Service and Pod IPs remain disabled for client-side tracing.
    check_client_state("10.43.0.55", 80, ConnTracker::State::kDisabled);
    check_client_state("10.42.1.9", 8080, ConnTracker::State::kDisabled);
  }

  // Tests that tracker state is kDisabled if the remote address is localhost.
  TEST_F(ConnTrackerTest, DisabledForLocalhostRemoteEndpoint) {
    struct socket_control_event_t conn = event_gen_.InitConn();
    conn.open.raddr.in6.sin6_addr = IN6ADDR_LOOPBACK_INIT;
    conn.open.raddr.in6.sin6_family = AF_INET6;

    CIDRBlock cidr;
    ASSERT_OK(ParseCIDRBlock("1.2.3.4/14", &cidr));

    ConnTracker tracker;
    tracker.AddControlEvent(conn);
    tracker.SetProtocol(kProtocolHTTP, "testing");
    tracker.SetRole(kRoleClient, "testing");
    tracker.IterationPreTick(now(), {cidr}, /*proc_parser*/ nullptr, /*connections*/ nullptr);
    EXPECT_EQ(tracker.state(), ConnTracker::State::kDisabled);
    EXPECT_EQ(std::string(tracker.disable_reason()),
              std::string("No client-side tracing: Remote endpoint is inside the cluster."));
  }

  // Tests that the client side of an intra-cluster connection is traced when
  // --stirling_conn_trace_client_side_in_cluster is set.
  TEST_F(ConnTrackerTest, TracedForIntraClusterRemoteEndpointWhenClientSideInClusterEnabled) {
    PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_client_side_in_cluster, true);
    struct socket_control_event_t conn = event_gen_.InitConn();
    testing::SetIPv4RemoteAddr(&conn, "1.2.3.4");

    CIDRBlock cidr;
    ASSERT_OK(ParseCIDRBlock("1.2.3.4/14", &cidr));

    ConnTracker tracker;
    tracker.AddControlEvent(conn);
    tracker.SetProtocol(kProtocolHTTP, "testing");
    tracker.SetRole(kRoleClient, "testing");
    tracker.IterationPreTick(now(), {cidr}, /*proc_parser*/ nullptr, /*connections*/ nullptr);
    EXPECT_EQ(tracker.state(), ConnTracker::State::kTransferring);
    EXPECT_EQ(std::string(tracker.disable_reason()), std::string(""));
  }

  // Same for a loopback remote endpoint (treated as in-cluster by default).
  TEST_F(ConnTrackerTest, TracedForLocalhostRemoteEndpointWhenClientSideInClusterEnabled) {
    PX_SET_FOR_SCOPE(FLAGS_stirling_conn_trace_client_side_in_cluster, true);
    struct socket_control_event_t conn = event_gen_.InitConn();
    conn.open.raddr.in6.sin6_addr = IN6ADDR_LOOPBACK_INIT;
    conn.open.raddr.in6.sin6_family = AF_INET6;

    CIDRBlock cidr;
    ASSERT_OK(ParseCIDRBlock("1.2.3.4/14", &cidr));

    ConnTracker tracker;
    tracker.AddControlEvent(conn);
    tracker.SetProtocol(kProtocolHTTP, "testing");
    tracker.SetRole(kRoleClient, "testing");
    tracker.IterationPreTick(now(), {cidr}, /*proc_parser*/ nullptr, /*connections*/ nullptr);
    EXPECT_EQ(tracker.state(), ConnTracker::State::kTransferring);
  }

  // Tests that ConnTracker state is not updated when no cluster CIDR is specified.
  TEST_F(ConnTrackerTest, TrackerCollectingForClientSideTracingWithNoCIDR) {
    struct socket_control_event_t conn = event_gen_.InitConn();
    testing::SetIPv4RemoteAddr(&conn, "1.2.3.4");

    ConnTracker tracker;
    tracker.AddControlEvent(conn);
    tracker.SetProtocol(kProtocolHTTP, "testing");
    tracker.SetRole(kRoleClient, "testing");
    tracker.IterationPreTick(now(), /*cluster_cidrs*/ {}, /*proc_parser*/ nullptr,
                             /*connections*/ nullptr);
    EXPECT_EQ(tracker.state(), ConnTracker::State::kCollecting);
  }

  // Tests that tracker state is kDisabled if the remote address is Unix domain socket.
  TEST_F(ConnTrackerTest, DisabledForUnixDomainSockets) {
    struct socket_control_event_t conn = event_gen_.InitConn();
    conn.open.raddr.in6.sin6_family = AF_UNIX;

    CIDRBlock cidr;
    ASSERT_OK(ParseCIDRBlock("1.2.3.4/14", &cidr));

    ConnTracker tracker;
    tracker.AddControlEvent(conn);
    tracker.IterationPreTick(now(), {cidr}, /*proc_parser*/ nullptr, /*connections*/ nullptr);
    EXPECT_EQ(tracker.state(), ConnTracker::State::kDisabled);
    EXPECT_EQ(std::string(tracker.disable_reason()), "Unhandled socket address family");
  }

  // Tests that tracker state is kDisabled if the remote address is kOther (non-IP).
  TEST_F(ConnTrackerTest, DisabledForOtherSockAddrFamily) {
    struct socket_control_event_t conn = event_gen_.InitConn();
    // Any non-IP family works for testing purposes.
    conn.open.raddr.in6.sin6_family = AF_NETLINK;

    CIDRBlock cidr;
    ASSERT_OK(ParseCIDRBlock("1.2.3.4/14", &cidr));

    ConnTracker tracker;
    tracker.AddControlEvent(conn);
    tracker.IterationPreTick(now(), {cidr}, /*proc_parser*/ nullptr, /*connections*/ nullptr);
    EXPECT_EQ(tracker.state(), ConnTracker::State::kDisabled);
    EXPECT_EQ(std::string(tracker.disable_reason()), "Unhandled socket address family");
  }

  // Tests that tracker is disabled after mapping the addresses from IPv4 to IPv6.
  // NOTE: This test has a lot of overlap with other tests. Consider removing it.
  TEST_F(ConnTrackerTest, DisabledAfterMapping) {
    {
      struct socket_control_event_t conn = event_gen_.InitConn();
      testing::SetIPv6RemoteAddr(&conn, "::ffff:1.2.3.4");

      CIDRBlock cidr;
      ASSERT_OK(ParseCIDRBlock("1.2.3.4/14", &cidr));

      ConnTracker tracker;
      tracker.AddControlEvent(conn);
      tracker.SetProtocol(kProtocolHTTP, "testing");
      tracker.SetRole(kRoleClient, "testing");
      tracker.IterationPreTick(now(), {cidr}, /*proc_parser*/ nullptr, /*connections*/ nullptr);
      EXPECT_EQ(ConnTracker::State::kDisabled, tracker.state());
      EXPECT_EQ(std::string(tracker.disable_reason()),
                std::string("No client-side tracing: Remote endpoint is inside the cluster."));
    }
    {
      struct socket_control_event_t conn = event_gen_.InitConn();
      testing::SetIPv4RemoteAddr(&conn, "1.2.3.4");

      CIDRBlock cidr;
      ASSERT_OK(ParseCIDRBlock("::ffff:1.2.3.4/120", &cidr));

      ConnTracker tracker;
      tracker.AddControlEvent(conn);
      tracker.SetProtocol(kProtocolHTTP, "testing");
      tracker.SetRole(kRoleClient, "testing");
      tracker.IterationPreTick(now(), {cidr}, /*proc_parser*/ nullptr, /*connections*/ nullptr);
      EXPECT_EQ(ConnTracker::State::kDisabled, tracker.state());
      EXPECT_EQ(std::string(tracker.disable_reason()),
                std::string("No client-side tracing: Remote endpoint is inside the cluster."));
    }
  }

  // Tests that tracker state is kDisabled if the remote address is kOther (non-IP).
  TEST_F(ConnTrackerTest, DisabledForNonTrackedUPID) {
    struct socket_control_event_t conn = event_gen_.InitConn();

    CIDRBlock cidr;
    ASSERT_OK(ParseCIDRBlock("1.2.3.4/14", &cidr));

    PX_SET_FOR_SCOPE(FLAGS_stirling_untracked_upid_threshold_seconds, 1);

    ConnTracker tracker;
    tracker.AddControlEvent(conn);
    tracker.SetProtocol(kProtocolHTTP, "testing");
    tracker.SetRole(kRoleClient, "testing");
    tracker.IterationPreTick(now() + std::chrono::seconds(30), {cidr}, /*proc_parser*/ nullptr,
                             /*connections*/ nullptr);
    EXPECT_EQ(tracker.state(), ConnTracker::State::kDisabled);
    EXPECT_EQ(std::string(tracker.disable_reason()), std::string("Not a tracked process."));
  }

  TEST_F(ConnTrackerTest, DisabledDueToParsingFailureRate) {
    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    using mysql::testutils::GenErr;
    using mysql::testutils::GenRawPacket;

    auto req_frame0 = event_gen_.InitSendEvent<kProtocolMySQL>(
        GenRawPacket(0, "\x44 0x44 is not a valid MySQL command"));
    auto resp_frame0 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame1 = event_gen_.InitSendEvent<kProtocolMySQL>(
        GenRawPacket(0, "\x55 0x55 is not a valid MySQL command"));
    auto resp_frame1 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame2 = event_gen_.InitSendEvent<kProtocolMySQL>(
        GenRawPacket(0, "\x66 0x66 is not a valid MySQL command"));
    auto resp_frame2 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame3 = event_gen_.InitSendEvent<kProtocolMySQL>(
        GenRawPacket(0, "\x77 0x77 is not a valid MySQL command"));
    auto resp_frame3 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame4 = event_gen_.InitSendEvent<kProtocolMySQL>(
        GenRawPacket(0, "\x88 0x88 is not a valid MySQL command"));
    auto resp_frame4 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame5 = event_gen_.InitSendEvent<kProtocolMySQL>(
        GenRawPacket(0, "\x99 0x99 is not a valid MySQL command"));
    auto resp_frame5 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame6 = event_gen_.InitSendEvent<kProtocolMySQL>(
        GenRawPacket(0, "\xaa 0xaa is not a valid MySQL command"));
    auto resp_frame6 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));

    ConnTracker tracker;
    std::vector<mysql::Record> records;

    tracker.AddDataEvent(std::move(req_frame0));
    tracker.AddDataEvent(std::move(resp_frame0));

    records = tracker.ProcessToRecords<mysql::ProtocolTraits>();
    tracker.IterationPostTick();

    EXPECT_EQ(tracker.state(), ConnTracker::State::kCollecting);
    EXPECT_EQ(records.size(), 0);

    tracker.AddDataEvent(std::move(req_frame1));
    tracker.AddDataEvent(std::move(resp_frame1));
    records = tracker.ProcessToRecords<mysql::ProtocolTraits>();
    tracker.IterationPostTick();

    EXPECT_EQ(tracker.state(), ConnTracker::State::kCollecting);
    EXPECT_EQ(records.size(), 0);

    tracker.AddDataEvent(std::move(req_frame2));
    tracker.AddDataEvent(std::move(resp_frame2));
    records = tracker.ProcessToRecords<mysql::ProtocolTraits>();
    tracker.IterationPostTick();

    EXPECT_EQ(tracker.state(), ConnTracker::State::kCollecting);
    EXPECT_EQ(records.size(), 0);

    tracker.AddDataEvent(std::move(req_frame3));
    tracker.AddDataEvent(std::move(resp_frame3));
    records = tracker.ProcessToRecords<mysql::ProtocolTraits>();
    tracker.IterationPostTick();

    EXPECT_EQ(tracker.state(), ConnTracker::State::kCollecting);
    EXPECT_EQ(records.size(), 0);

    tracker.AddDataEvent(std::move(req_frame4));
    tracker.AddDataEvent(std::move(resp_frame4));
    records = tracker.ProcessToRecords<mysql::ProtocolTraits>();
    tracker.IterationPostTick();

    EXPECT_EQ(tracker.state(), ConnTracker::State::kCollecting);
    EXPECT_EQ(records.size(), 0);

    // This request should push the error rate above the brink.
    tracker.AddDataEvent(std::move(req_frame5));
    tracker.AddDataEvent(std::move(resp_frame5));
    records = tracker.ProcessToRecords<mysql::ProtocolTraits>();
    tracker.IterationPostTick();

    EXPECT_EQ(tracker.state(), ConnTracker::State::kDisabled);
    EXPECT_EQ(std::string(tracker.disable_reason()),
              std::string("Connection does not appear parseable as protocol kProtocolMySQL"));
    EXPECT_EQ(records.size(), 0);

    std::vector<ProbeStatusRecord> status =
        StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    ASSERT_THAT(status, SizeIs(1));
    EXPECT_EQ(status[0].source_connector, "socket_tracer");
    EXPECT_EQ(status[0].tracepoint, "conn_tracker");
    EXPECT_EQ(status[0].status, px::statuspb::FAILED_PRECONDITION);
    EXPECT_EQ(status[0].error, "Connection does not appear parseable as protocol kProtocolMySQL");
    EXPECT_THAT(status[0].info, HasSubstr(R"("protocol":"kProtocolMySQL")"));
  }

  std::string RedisReplyNestedBeyondTheLimit() {
    std::string reply;
    for (int i = 0; i <= redis::kMaxNestingDepth; ++i) {
      absl::StrAppend(&reply, "*1\r\n");
    }
    absl::StrAppend(&reply, "+x\r\n");
    return reply;
  }

  TEST_F(ConnTrackerTest, AnOversizedMessageTripsTheBreaker) {
    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    auto req = event_gen_.InitRecvEvent(kProtocolRedis, kRoleServer, "*1\r\n$4\r\nPING\r\n");
    auto resp =
        event_gen_.InitSendEvent(kProtocolRedis, kRoleServer, RedisReplyNestedBeyondTheLimit());

    ConnTracker tracker;
    tracker.AddDataEvent(std::move(req));
    tracker.AddDataEvent(std::move(resp));
    tracker.ProcessToRecords<redis::ProtocolTraits>();

    EXPECT_EQ(tracker.state(), ConnTracker::State::kDisabled);
    EXPECT_EQ(std::string(tracker.disable_reason()), "breaker:message:nesting");
    ASSERT_TRUE(tracker.BreakerPending());

    tracker.AnnounceBreaker("ns1/pod1", "c1", "node1");
    EXPECT_FALSE(tracker.BreakerPending());

    std::vector<ProbeStatusRecord> status =
        StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    ASSERT_THAT(status, SizeIs(1));
    EXPECT_EQ(status[0].source_connector, "socket_tracer");
    EXPECT_EQ(status[0].tracepoint, "breaker");
    EXPECT_EQ(status[0].status, px::statuspb::RESOURCE_UNAVAILABLE);
    EXPECT_EQ(status[0].error, "breaker:message:nesting");
    EXPECT_THAT(status[0].info, HasSubstr(R"("state":"open")"));
    EXPECT_THAT(status[0].info, HasSubstr(R"("reason":"breaker:message:nesting")"));
    EXPECT_THAT(status[0].info, HasSubstr(R"("end_ns":0,)"));
    EXPECT_THAT(status[0].info, HasSubstr(R"("pod":"ns1/pod1")"));
    EXPECT_THAT(status[0].info, HasSubstr(R"("container":"c1")"));
    EXPECT_THAT(status[0].info, HasSubstr(R"("node":"node1")"));
    EXPECT_THAT(status[0].info, HasSubstr(R"("protocol":"kProtocolRedis")"));
  }

  TEST_F(ConnTrackerTest, AnOpenTripIsRepeatedAndClosedWithTheConnection) {
    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    {
      auto req = event_gen_.InitRecvEvent(kProtocolRedis, kRoleServer, "*1\r\n$4\r\nPING\r\n");
      auto resp =
          event_gen_.InitSendEvent(kProtocolRedis, kRoleServer, RedisReplyNestedBeyondTheLimit());
      ConnTracker tracker;
      tracker.AddDataEvent(std::move(req));
      tracker.AddDataEvent(std::move(resp));
      tracker.ProcessToRecords<redis::ProtocolTraits>();
      tracker.AnnounceBreaker("ns1/pod1", "c1", "node1");
      const int64_t opened = CurrentTimeNS();

      tracker.ReEmitBreakerIfDue(opened + 30'000'000'000LL);
      EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords(), SizeIs(1));

      tracker.ReEmitBreakerIfDue(opened + 61'000'000'000LL);
      std::vector<ProbeStatusRecord> again =
          StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
      ASSERT_THAT(again, SizeIs(1));
      EXPECT_THAT(again[0].info, HasSubstr(R"("state":"open")"));
    }
    std::vector<ProbeStatusRecord> closed =
        StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    ASSERT_THAT(closed, SizeIs(1));
    EXPECT_EQ(closed[0].tracepoint, "breaker");
    EXPECT_EQ(closed[0].status, px::statuspb::OK);
    EXPECT_THAT(closed[0].info, HasSubstr(R"("state":"close")"));
    EXPECT_THAT(closed[0].info, HasSubstr(R"("reason":"breaker:message:nesting")"));
    EXPECT_THAT(closed[0].info, Not(HasSubstr(R"("end_ns":0,)")));
  }

  TEST_F(ConnTrackerTest, DisabledDueToStitchingFailureRate) {
    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    using mysql::testutils::GenErr;
    using mysql::testutils::GenRawPacket;

    auto req_frame0 = event_gen_.InitSendEvent<kProtocolMySQL>(GenRawPacket(0, "\x03 A"));
    auto resp_frame0 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame1 = event_gen_.InitSendEvent<kProtocolMySQL>(GenRawPacket(0, "\x03 B"));
    auto resp_frame1 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame2 = event_gen_.InitSendEvent<kProtocolMySQL>(GenRawPacket(0, "\x03 C"));
    auto resp_frame2 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame3 = event_gen_.InitSendEvent<kProtocolMySQL>(GenRawPacket(0, "\x03 D"));
    auto resp_frame3 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame4 = event_gen_.InitSendEvent<kProtocolMySQL>(GenRawPacket(0, "\x03 E"));
    auto resp_frame4 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame5 = event_gen_.InitSendEvent<kProtocolMySQL>(GenRawPacket(0, "\x03 F"));
    auto resp_frame5 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));
    auto req_frame6 = event_gen_.InitSendEvent<kProtocolMySQL>(GenRawPacket(0, "\x03 G"));
    auto resp_frame6 = event_gen_.InitRecvEvent<kProtocolMySQL>(GenRawPacket(1, ""));

    ConnTracker tracker;
    std::vector<mysql::Record> records;

    tracker.AddDataEvent(std::move(req_frame0));
    tracker.AddDataEvent(std::move(resp_frame0));
    tracker.AddDataEvent(std::move(req_frame1));
    tracker.AddDataEvent(std::move(resp_frame1));
    tracker.AddDataEvent(std::move(req_frame2));
    tracker.AddDataEvent(std::move(resp_frame2));
    tracker.AddDataEvent(std::move(req_frame3));
    tracker.AddDataEvent(std::move(resp_frame3));
    tracker.AddDataEvent(std::move(req_frame4));
    tracker.AddDataEvent(std::move(resp_frame4));

    records = tracker.ProcessToRecords<mysql::ProtocolTraits>();
    tracker.IterationPostTick();

    EXPECT_EQ(tracker.state(), ConnTracker::State::kCollecting);
    EXPECT_EQ(records.size(), 0);

    // This request should push the error rate above the brink.
    tracker.AddDataEvent(std::move(req_frame5));
    tracker.AddDataEvent(std::move(resp_frame5));
    records = tracker.ProcessToRecords<mysql::ProtocolTraits>();
    tracker.IterationPostTick();

    EXPECT_EQ(tracker.state(), ConnTracker::State::kDisabled);
    EXPECT_EQ(std::string(tracker.disable_reason()),
              "Connection does not appear to produce valid records of protocol kProtocolMySQL");
    EXPECT_EQ(records.size(), 0);

    std::vector<ProbeStatusRecord> status =
        StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    ASSERT_THAT(status, SizeIs(1));
    EXPECT_EQ(status[0].tracepoint, "conn_tracker");
    EXPECT_EQ(status[0].error,
              "Connection does not appear to produce valid records of protocol kProtocolMySQL");
  }

  TEST_F(ConnTrackerTest, ConnStats) {
    ConnTracker tracker;

    constexpr struct conn_id_t kConnID0 = {
        .upid = {.pid = 12345, .start_time_ticks = 1000},
        .fd = 3,
        .tsid = 111110,
    };

    struct conn_stats_event_t conn_stats_event;
    conn_stats_event.timestamp_ns = 0;
    conn_stats_event.conn_id = kConnID0;
    conn_stats_event.role = kRoleClient;
    reinterpret_cast<struct sockaddr_in*>(&conn_stats_event.raddr)->sin_family = AF_INET;
    reinterpret_cast<struct sockaddr_in*>(&conn_stats_event.raddr)->sin_port = htons(80);
    reinterpret_cast<struct sockaddr_in*>(&conn_stats_event.raddr)->sin_addr.s_addr =
        0x01010101;  // 1.1.1.1
    conn_stats_event.conn_events = 0;
    conn_stats_event.rd_bytes = 0;
    conn_stats_event.wr_bytes = 0;

    conn_stats_event.timestamp_ns += 1;
    conn_stats_event.conn_events |= CONN_OPEN;
    conn_stats_event.rd_bytes += 10;
    conn_stats_event.wr_bytes += 20;
    tracker.AddConnStats(conn_stats_event);

    EXPECT_EQ(tracker.conn_stats().OpenSinceLastRead(), 1);
    EXPECT_EQ(tracker.conn_stats().CloseSinceLastRead(), 0);
    EXPECT_EQ(tracker.conn_stats().BytesRecvSinceLastRead(), 10);
    EXPECT_EQ(tracker.conn_stats().BytesSentSinceLastRead(), 20);

    conn_stats_event.timestamp_ns += 1;
    conn_stats_event.rd_bytes += 10;
    conn_stats_event.wr_bytes += 20;
    tracker.AddConnStats(conn_stats_event);

    conn_stats_event.timestamp_ns += 1;
    conn_stats_event.rd_bytes += 30;
    conn_stats_event.wr_bytes += 70;
    tracker.AddConnStats(conn_stats_event);

    EXPECT_EQ(tracker.conn_stats().OpenSinceLastRead(), 0);
    EXPECT_EQ(tracker.conn_stats().CloseSinceLastRead(), 0);
    EXPECT_EQ(tracker.conn_stats().BytesRecvSinceLastRead(), 40);
    EXPECT_EQ(tracker.conn_stats().BytesSentSinceLastRead(), 90);

    conn_stats_event.timestamp_ns += 1;
    conn_stats_event.conn_events |= CONN_CLOSE;
    conn_stats_event.wr_bytes += 50;
    tracker.AddConnStats(conn_stats_event);

    EXPECT_EQ(tracker.conn_stats().OpenSinceLastRead(), 0);
    EXPECT_EQ(tracker.conn_stats().CloseSinceLastRead(), 1);
    EXPECT_EQ(tracker.conn_stats().BytesRecvSinceLastRead(), 0);
    EXPECT_EQ(tracker.conn_stats().BytesSentSinceLastRead(), 50);

    for (auto p : magic_enum::enum_values<traffic_protocol_t>()) {
      for (auto r : {kRoleClient, kRoleServer}) {
        std::cout << absl::Substitute(
            "UpdateStateParam{$0, $1, ConnTracker::State::kCollecting},\n",
            magic_enum::enum_name(p), magic_enum::enum_name(r));
      }
    }
  }

  struct UpdateStateParam {
    traffic_protocol_t protocol;
    endpoint_role_t role;
    ConnTracker::State expected_state;
  };

  class ConnTrackerTestDouble : public ConnTracker {
   public:
    using ConnTracker::UpdateState;
  };

  class ConnTrackerUpdateStateTest : public ::testing::TestWithParam<UpdateStateParam> {};

  // Tests that ConnTracker::UpdateState() changes the state correctly.
  TEST_P(ConnTrackerUpdateStateTest, UpdateStateBecauseOfRole) {
    ConnTrackerTestDouble tracker;
    EXPECT_EQ(tracker.state(), ConnTracker::State::kCollecting);

    EXPECT_TRUE(tracker.SetRole(GetParam().role, "test"));

    EXPECT_TRUE(tracker.SetProtocol(GetParam().protocol, "test"));

    tracker.UpdateState(/*cluster_cidrs*/ {});
    EXPECT_EQ(tracker.state(), GetParam().expected_state);
  }

  INSTANTIATE_TEST_SUITE_P(
      AllProtocols, ConnTrackerUpdateStateTest,
      ::testing::Values(
          UpdateStateParam{kProtocolHTTP, kRoleClient, ConnTracker::State::kCollecting},
          UpdateStateParam{kProtocolHTTP, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolHTTP2, kRoleClient, ConnTracker::State::kCollecting},
          UpdateStateParam{kProtocolHTTP2, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolMySQL, kRoleClient, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolMySQL, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolCQL, kRoleClient, ConnTracker::State::kCollecting},
          UpdateStateParam{kProtocolCQL, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolPGSQL, kRoleClient, ConnTracker::State::kCollecting},
          UpdateStateParam{kProtocolPGSQL, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolDNS, kRoleClient, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolDNS, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolRedis, kRoleClient, ConnTracker::State::kCollecting},
          UpdateStateParam{kProtocolRedis, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolNATS, kRoleClient, ConnTracker::State::kCollecting},
          UpdateStateParam{kProtocolNATS, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolMongo, kRoleClient, ConnTracker::State::kCollecting},
          UpdateStateParam{kProtocolMongo, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolKafka, kRoleClient, ConnTracker::State::kCollecting},
          UpdateStateParam{kProtocolKafka, kRoleServer, ConnTracker::State::kTransferring},
          UpdateStateParam{kProtocolMux, kRoleClient, ConnTracker::State::kCollecting},
          UpdateStateParam{kProtocolMux, kRoleServer, ConnTracker::State::kTransferring}));

  TEST_F(ConnTrackerTest, HTTPConnCloseBeforeSetProtocol) {
    constexpr std::string_view kHTTP10Req =
        "GET /cgi-bin/status HTTP/1.0\r\n"
        "Host: localhost\r\n"
        "\r\n";
    constexpr std::string_view kHTTP10Resp =
        "HTTP/1.0 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n"
        "hello-short-lived\n";

    struct socket_control_event_t conn = event_gen_.InitConn(kRoleServer);
    std::unique_ptr<SocketDataEvent> req =
        event_gen_.InitRecvEvent<kProtocolHTTP, kRoleServer>(kHTTP10Req);
    std::unique_ptr<SocketDataEvent> resp =
        event_gen_.InitSendEvent<kProtocolHTTP, kRoleServer>(kHTTP10Resp);
    struct socket_control_event_t close_event = event_gen_.InitClose();

    ConnTracker tracker;
    tracker.AddControlEvent(conn);
    ASSERT_EQ(tracker.protocol(), kProtocolUnknown);

    // Deliver ConnClose before the first data event identifies the protocol as HTTP.
    tracker.AddControlEvent(close_event);
    ASSERT_EQ(tracker.protocol(), kProtocolUnknown);

    tracker.AddDataEvent(std::move(req));
    tracker.AddDataEvent(std::move(resp));
    EXPECT_EQ(tracker.protocol(), kProtocolHTTP);

    std::vector<http::Record> records = tracker.ProcessToRecords<http::ProtocolTraits>();
    ASSERT_EQ(1, records.size());
    EXPECT_EQ(records[0].req.req_path, "/cgi-bin/status");
    EXPECT_EQ(records[0].resp.resp_status, 200);
    EXPECT_EQ(records[0].resp.body, "hello-short-lived\n");
  }

}  // namespace stirling
}  // namespace px
