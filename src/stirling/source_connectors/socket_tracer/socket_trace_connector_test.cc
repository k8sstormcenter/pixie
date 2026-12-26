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

#include "src/stirling/source_connectors/socket_tracer/socket_trace_connector.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/functional/bind_front.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "src/shared/metadata/metadata.h"
#include "src/stirling/source_connectors/socket_tracer/bcc_bpf_intf/socket_trace.hpp"

#include "src/common/metrics/metrics.h"
#include "src/common/testing/temp_dir.h"
#include "src/common/testing/testing.h"
#include "src/stirling/core/connector_context.h"
#include "src/stirling/core/data_tables.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/cql/test_utils.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/packer.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/spdy_writer.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"
#include "src/stirling/source_connectors/socket_tracer/testing/event_generator.h"
#include "src/stirling/source_connectors/socket_tracer/testing/socket_trace_connector_friend.h"
#include "src/stirling/testing/common.h"
#include "src/stirling/utils/monitor.h"

namespace px {
namespace stirling {

namespace http = protocols::http;
namespace ws = protocols::websocket::testing;

using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::UnorderedElementsAre;

using ::px::stirling::testing::RecordBatchSizeIs;

using ::px::stirling::testing::kFD;
using ::px::stirling::testing::kPID;
using ::px::stirling::testing::kPIDStartTimeTicks;

using RecordBatch = types::ColumnWrapperRecordBatch;

//-----------------------------------------------------------------------------
// Test data
//-----------------------------------------------------------------------------

const std::string_view kReq0 =
    "GET /index.html HTTP/1.1\r\n"
    "Host: www.pixielabs.ai\r\n"
    "User-Agent: Mozilla/5.0 (X11; Linux x86_64)\r\n"
    "\r\n";

const std::string_view kReq1 =
    "GET /data.html HTTP/1.1\r\n"
    "Host: www.pixielabs.ai\r\n"
    "User-Agent: Mozilla/5.0 (X11; Linux x86_64)\r\n"
    "\r\n";

const std::string_view kReq2 =
    "GET /logs.html HTTP/1.1\r\n"
    "Host: www.pixielabs.ai\r\n"
    "User-Agent: Mozilla/5.0 (X11; Linux x86_64)\r\n"
    "\r\n";

const std::string_view kReq3 =
    "POST /logs.html HTTP/1.1\r\n"
    "Host: www.pixielabs.ai\r\n"
    "User-Agent: Mozilla/5.0 (X11; Linux x86_64)\r\n"
    "Content-Length: 21\r\n"
    "\r\n"
    "I have a message body";

const std::string_view kReq4 =
    "GET /test HTTP/1.1\r\nHost: 127.0.0.1:8080\r\nUser-Agent: curl/7.68.0\r\nAccept: */*\r\n\r\n";

const std::string_view kJSONResp =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: application/json; charset=utf-8\r\n"
    "Content-Length: 3\r\n"
    "\r\n"
    "foo";

const std::string_view kTextResp =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/plain; charset=utf-8\r\n"
    "Content-Length: 3\r\n"
    "\r\n"
    "bar";

const std::string_view kAppOctetResp =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: application/octet-stream\r\n"
    "Content-Length: 3\r\n"
    "\r\n"
    "\x01\x23\x45";

const std::string_view kResp0 =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: json\r\n"
    "Content-Length: 3\r\n"
    "\r\n"
    "foo";

const std::string_view kResp1 =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: json\r\n"
    "Content-Length: 3\r\n"
    "\r\n"
    "bar";

const std::string_view kResp2 =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: json\r\n"
    "Content-Length: 3\r\n"
    "\r\n"
    "doe";

const std::string_view kResp4Header =
    "HTTP/1.0 200 OK\r\n"
    "Server: BaseHTTP/0.6 Python/3.10.1\r\n"
    "Date: Wed, 12 Jan 2022 17:37:21 GMT\r\n"
    "Content-type: application/json\r\n"
    "\r\n";

const std::string_view kResp4Body = "hello world";

//-----------------------------------------------------------------------------
// Tests
//-----------------------------------------------------------------------------

class SocketTraceConnectorTest : public ::testing::Test {
 protected:
  static constexpr uint32_t kASID = 0;

  static constexpr int kHTTPTableNum = SocketTraceConnector::kHTTPTableNum;
  static constexpr int kCQLTableNum = SocketTraceConnector::kCQLTableNum;

  SocketTraceConnectorTest() : event_gen_(&mock_clock_) {}

  void SetUp() override {
    // Create and configure the connector.
    connector_ = SocketTraceConnectorFriend::Create("socket_trace_connector");
    connector_->set_data_tables(data_tables_.tables());
    source_ = dynamic_cast<SocketTraceConnectorFriend*>(connector_.get());
    ASSERT_NE(nullptr, source_);

    absl::flat_hash_set<md::UPID> upids = {md::UPID(kASID, kPID, kPIDStartTimeTicks)};
    ctx_ = std::make_unique<StandaloneContext>(upids);

    // Tell the source to use our injected clock for getting the current time.
    source_->test_only_set_now_fn(
        [this]() { return testing::NanosToTimePoint(mock_clock_.now()); });

    // Set the CIDR for HTTP2ServerTest, which would otherwise not output any data,
    // because it would think the server is in the cluster.
    PX_CHECK_OK(ctx_->SetClusterCIDR("1.2.3.4/32"));

    // Because some tests change the inactivity duration, make sure to reset it here for each test.
    ConnTracker::set_inactivity_duration(ConnTracker::kDefaultInactivityDuration);

    FLAGS_stirling_check_proc_for_conn_close = false;
    FLAGS_stirling_conn_stats_sampling_ratio = 1;
  }

  DataTables data_tables_{SocketTraceConnector::kTables};

  DataTable* http_table_ = data_tables_[kHTTPTableNum];
  DataTable* cql_table_ = data_tables_[kCQLTableNum];

  std::unique_ptr<SourceConnector> connector_;
  SocketTraceConnectorFriend* source_ = nullptr;
  std::unique_ptr<StandaloneContext> ctx_;
  testing::MockClock mock_clock_;
  testing::EventGenerator event_gen_;
};

auto ToStringVector(const types::SharedColumnWrapper& col) {
  std::vector<std::string> result;
  for (size_t i = 0; i < col->Size(); ++i) {
    result.push_back(col->Get<types::StringValue>(i));
  }
  return result;
}

template <typename TValueType>
auto ToIntVector(const types::SharedColumnWrapper& col) {
  std::vector<int64_t> result;
  for (size_t i = 0; i < col->Size(); ++i) {
    result.push_back(col->Get<TValueType>(i).val);
  }
  return result;
}

TEST_F(SocketTraceConnectorTest, Basic) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> event0_req = event_gen_.InitSendEvent<kProtocolHTTP>(kReq3);
  std::unique_ptr<SocketDataEvent> event0_resp_json =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kJSONResp);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(event0_req));
  source_->AcceptDataEvent(std::move(event0_resp_json));
  source_->AcceptControlEvent(close_event);

  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);

  ASSERT_THAT(records, RecordBatchSizeIs(1));
  EXPECT_THAT(ToStringVector(records[kHTTPReqBodyIdx]), ElementsAre("I have a message body"));
  EXPECT_THAT(ToStringVector(records[kHTTPRespBodyIdx]), ElementsAre("foo"));
}

auto ToUInt128Vector(const types::SharedColumnWrapper& col) {
  std::vector<absl::uint128> result;
  for (size_t i = 0; i < col->Size(); ++i) {
    result.push_back(col->Get<types::UInt128Value>(i).val);
  }
  return result;
}

TEST_F(SocketTraceConnectorTest, EveryTableButTheAggregateHasTheConnectionID) {
  for (const auto& table : SocketTraceConnector::kTables) {
    bool has_conn_id = false;
    for (const auto& element : table.elements()) {
      has_conn_id |= element.name() == "conn_id";
    }
    EXPECT_EQ(has_conn_id, table.name() != kConnStatsTable.name()) << table.name();
  }
}

TEST_F(SocketTraceConnectorTest, HTTPRecordsCarryTheConnectionID) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kReq0));
  source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kJSONResp));
  source_->AcceptControlEvent(event_gen_.InitClose());

  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  EXPECT_THAT(ToUInt128Vector(records[kHTTPTable.ColIndex("conn_id")]),
              ElementsAre(absl::MakeUint128(conn.conn_id.fd, conn.conn_id.tsid)));
}

class SocketTraceConnectorHandshakeTest : public SocketTraceConnectorTest {
 protected:
  void SetUp() override {
    FLAGS_stirling_enable_tls_tracing = true;
    SocketTraceConnectorTest::SetUp();
  }

  void TearDown() override { FLAGS_stirling_enable_tls_tracing = false; }

  DataTable* tls_table_ = data_tables_[SocketTraceConnector::kTLSTableNum];
};

TEST_F(SocketTraceConnectorHandshakeTest, OneConnectionYieldsItsHandshakeAndItsHTTPRecords) {
  const std::string random(32, '\x7b');
  const std::string client_hello = std::string("\x16\x03\x01\x00\x2f\x01\x00\x00\x2b\x03\x03", 11) +
                                   random + std::string("\x00\x00\x02\x13\x01\x01\x00\x00\x00", 9);
  const std::string server_hello = std::string("\x16\x03\x03\x00\x2c\x02\x00\x00\x28\x03\x03", 11) +
                                   random + std::string("\x00\x13\x01\x00\x00\x00", 6);
  const std::string_view client_hello_view(client_hello);

  testing::EventGenerator handshake_gen(&mock_clock_);
  handshake_gen.InitConn();
  struct socket_control_event_t conn = event_gen_.InitConn();
  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(
      handshake_gen.InitSendEvent<kProtocolTLS>(client_hello_view.substr(0, 5)));
  source_->AcceptDataEvent(handshake_gen.InitSendEvent<kProtocolTLS>(client_hello_view.substr(5)));
  source_->AcceptDataEvent(handshake_gen.InitRecvEvent<kProtocolTLS>(server_hello));
  source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kReq0));
  source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kJSONResp));
  source_->AcceptControlEvent(event_gen_.InitClose());

  connector_->TransferData(ctx_.get());

  const absl::uint128 conn_id = absl::MakeUint128(conn.conn_id.fd, conn.conn_id.tsid);
  {
    std::vector<TaggedRecordBatch> tablets = tls_table_->ConsumeRecords();
    ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
    EXPECT_THAT(ToUInt128Vector(records[kTLSTable.ColIndex("conn_id")]), ElementsAre(conn_id));
  }
  {
    std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
    ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
    EXPECT_THAT(ToUInt128Vector(records[kHTTPTable.ColIndex("conn_id")]), ElementsAre(conn_id));
  }
}

TEST_F(SocketTraceConnectorHandshakeTest, ServerConnectionWithoutContentYieldsItsHandshake) {
  const std::string random(32, '\x7b');
  const std::string client_hello = std::string("\x16\x03\x01\x00\x2f\x01\x00\x00\x2b\x03\x03", 11) +
                                   random + std::string("\x00\x00\x02\x13\x01\x01\x00\x00\x00", 9);
  const std::string server_hello = std::string("\x16\x03\x03\x00\x2c\x02\x00\x00\x28\x03\x03", 11) +
                                   random + std::string("\x00\x13\x01\x00\x00\x00", 6);

  struct socket_control_event_t conn = event_gen_.InitConn(kRoleServer);
  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolTLS, kRoleServer>(client_hello));
  source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolTLS, kRoleServer>(server_hello));

  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = tls_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  EXPECT_THAT(ToUInt128Vector(records[kTLSTable.ColIndex("conn_id")]),
              ElementsAre(absl::MakeUint128(conn.conn_id.fd, conn.conn_id.tsid)));
}

TEST_F(SocketTraceConnectorTest, ConnectionsTableHasOneRowPerChangedConnection) {
  struct conn_stats_event_t event = {};
  event.conn_id.upid.pid = kPID;
  event.conn_id.upid.start_time_ticks = kPIDStartTimeTicks;
  event.role = kRoleServer;
  event.raddr.in4.sin_family = AF_INET;
  event.raddr.in4.sin_port = htons(40000);
  event.raddr.in4.sin_addr.s_addr = 0x01010101;
  event.conn_events = CONN_OPEN;
  event.timestamp_ns = 1;

  event.conn_id.fd = 7;
  event.conn_id.tsid = 100;
  event.wr_bytes = 20;
  event.rd_bytes = 10;
  event.wire_tls_bytes = 30;
  source_->AcceptConnStatsEvent(event);

  event.conn_id.fd = 8;
  event.conn_id.tsid = 200;
  event.wr_bytes = 2;
  event.rd_bytes = 1;
  event.wire_tls_bytes = 0;
  event.wire_non_tls_bytes = 3;
  source_->AcceptConnStatsEvent(event);

  connector_->TransferData(ctx_.get());

  DataTable* connections_table = data_tables_[SocketTraceConnector::kConnectionsTableNum];
  std::vector<TaggedRecordBatch> tablets = connections_table->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  EXPECT_THAT(ToUInt128Vector(records[kConnectionsTable.ColIndex("conn_id")]),
              UnorderedElementsAre(absl::MakeUint128(7, 100), absl::MakeUint128(8, 200)));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kConnectionsTable.ColIndex("remote_port")]),
              ElementsAre(40000, 40000));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kConnectionsTable.ColIndex("bytes_sent")]),
              UnorderedElementsAre(20, 2));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kConnectionsTable.ColIndex("bytes_recv")]),
              UnorderedElementsAre(10, 1));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kConnectionsTable.ColIndex("wire_tls_bytes")]),
              UnorderedElementsAre(30, 0));
  EXPECT_THAT(
      ToIntVector<types::Int64Value>(records[kConnectionsTable.ColIndex("wire_non_tls_bytes")]),
      UnorderedElementsAre(0, 3));

  connector_->TransferData(ctx_.get());

  EXPECT_THAT(connections_table->ConsumeRecords(), IsEmpty());
}

TEST_F(SocketTraceConnectorTest, ConnectionsTableHasRowForProcessNotYetInContext) {
  struct conn_stats_event_t event = {};
  event.conn_id.upid.pid = kPID + 1;
  event.conn_id.upid.start_time_ticks = kPIDStartTimeTicks;
  event.conn_id.fd = 7;
  event.conn_id.tsid = 100;
  event.role = kRoleServer;
  event.raddr.in4.sin_family = AF_INET;
  event.raddr.in4.sin_port = htons(40000);
  event.raddr.in4.sin_addr.s_addr = 0x01010101;
  event.conn_events = CONN_OPEN;
  event.timestamp_ns = 1;
  event.wr_bytes = 20;
  event.rd_bytes = 10;
  source_->AcceptConnStatsEvent(event);

  connector_->TransferData(ctx_.get());

  DataTable* connections_table = data_tables_[SocketTraceConnector::kConnectionsTableNum];
  std::vector<TaggedRecordBatch> tablets = connections_table->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  EXPECT_THAT(ToUInt128Vector(records[kConnectionsTable.ColIndex("conn_id")]),
              ElementsAre(absl::MakeUint128(7, 100)));
}

// A process that opens, uses and closes a connection between two metadata scans (a curl in a shell
// loop) is in no UPID set while its connection has activity. Its connection must still reach
// conn_stats once its container is known from its exit (proc_exit reports the cgroup of the exiting
// task through AddProcessCgroup).
TEST_F(SocketTraceConnectorTest, ConnStatsRowForProcessKnownOnlyAfterItExited) {
  constexpr uint32_t kShortLivedPID = kPID + 2;
  const md::UPID short_lived(kASID, kShortLivedPID, kPIDStartTimeTicks);

  struct conn_stats_event_t event = {};
  event.conn_id.upid.pid = kShortLivedPID;
  event.conn_id.upid.start_time_ticks = kPIDStartTimeTicks;
  event.conn_id.fd = 5;
  event.conn_id.tsid = 300;
  event.role = kRoleClient;
  event.raddr.in4.sin_family = AF_INET;
  event.raddr.in4.sin_port = htons(80);
  event.raddr.in4.sin_addr.s_addr = 0x01010101;
  event.conn_events = CONN_OPEN;
  event.timestamp_ns = 1;
  event.wr_bytes = 86;
  event.rd_bytes = 853;
  source_->AcceptConnStatsEvent(event);
  event.conn_events = CONN_CLOSE;
  event.timestamp_ns = 2;
  source_->AcceptConnStatsEvent(event);

  DataTable* conn_stats_table = data_tables_[SocketTraceConnector::kConnStatsTableNum];

  // No metadata set knows the process yet.
  connector_->TransferData(ctx_.get());
  EXPECT_THAT(conn_stats_table->ConsumeRecords(), IsEmpty());

  // The process exits; proc_exit reports its cgroup, and the metadata knows its container.
  ctx_->AddProcessCgroup(short_lived, /*cgroup_id*/ 4242,
                         "/kubepods/besteffort/pod0f0f/cri-containerd-abcdef0123456789.scope");
  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = conn_stats_table->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  EXPECT_THAT(ToUInt128Vector(records[kConnStatsTable.ColIndex("upid")]),
              ElementsAre(short_lived.value()));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kConnStatsTable.ColIndex("trace_role")]),
              ElementsAre(kRoleClient));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kConnStatsTable.ColIndex("conn_open")]),
              ElementsAre(1));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kConnStatsTable.ColIndex("conn_close")]),
              ElementsAre(1));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kConnStatsTable.ColIndex("bytes_sent")]),
              ElementsAre(86));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kConnStatsTable.ColIndex("bytes_recv")]),
              ElementsAre(853));

  // Exported once.
  connector_->TransferData(ctx_.get());
  EXPECT_THAT(conn_stats_table->ConsumeRecords(), IsEmpty());
}

// Sends the open and the close of one client connection of the process (pid, start_time_ticks).
void SendShortLivedConnection(SocketTraceConnectorFriend* source, uint32_t pid,
                              uint64_t start_time_ticks, int32_t fd, uint64_t tsid) {
  struct conn_stats_event_t event = {};
  event.conn_id.upid.pid = pid;
  event.conn_id.upid.start_time_ticks = start_time_ticks;
  event.conn_id.fd = fd;
  event.conn_id.tsid = tsid;
  event.role = kRoleClient;
  event.raddr.in4.sin_family = AF_INET;
  event.raddr.in4.sin_port = htons(80);
  event.raddr.in4.sin_addr.s_addr = 0x01010101;
  event.conn_events = CONN_OPEN;
  event.timestamp_ns = 1;
  event.wr_bytes = 86;
  event.rd_bytes = 853;
  source->AcceptConnStatsEvent(event);
  event.conn_events = CONN_CLOSE;
  event.timestamp_ns = 2;
  source->AcceptConnStatsEvent(event);
}

// The held stats are counted, and the export after the exit is counted.
TEST_F(SocketTraceConnectorTest, ConnStatsHeldAndExportedAreCounted) {
  const md::UPID short_lived(kASID, kPID + 2, kPIDStartTimeTicks);
  SendShortLivedConnection(source_, kPID + 2, kPIDStartTimeTicks, 5, 300);

  connector_->TransferData(ctx_.get());
  EXPECT_EQ(source_->ConnStatsUnattributedHeld(), 1);
  EXPECT_EQ(source_->NumUnattributedConnStats(), 1);

  ctx_->AddProcessCgroup(short_lived, 4242, "/kubepods/besteffort/pod0f0f/cri-containerd-ab.scope");
  connector_->TransferData(ctx_.get());
  EXPECT_EQ(source_->ConnStatsUnattributedExported(), 1);
  EXPECT_EQ(source_->ConnStatsUnattributedDropped(), 0);
  EXPECT_EQ(source_->NumUnattributedConnStats(), 0);
}

// A process whose container never becomes known: its stats are held for the hold time, then
// dropped and counted. Nothing is exported, also not after the hold.
TEST_F(SocketTraceConnectorTest, ConnStatsOfAProcessNeverAttributedAreDroppedAndCounted) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_stats_unattributed_hold_s, 15);
  const md::UPID never_known(kASID, kPID + 3, kPIDStartTimeTicks);
  SendShortLivedConnection(source_, kPID + 3, kPIDStartTimeTicks, 5, 300);
  DataTable* conn_stats_table = data_tables_[SocketTraceConnector::kConnStatsTableNum];

  connector_->TransferData(ctx_.get());
  EXPECT_THAT(conn_stats_table->ConsumeRecords(), IsEmpty());
  EXPECT_EQ(source_->NumUnattributedConnStats(), 1);

  // Within the hold: still held.
  mock_clock_.advance(10ULL * 1000 * 1000 * 1000);
  connector_->TransferData(ctx_.get());
  EXPECT_THAT(conn_stats_table->ConsumeRecords(), IsEmpty());
  EXPECT_EQ(source_->NumUnattributedConnStats(), 1);

  // Past the hold: dropped and counted.
  mock_clock_.advance(6ULL * 1000 * 1000 * 1000);
  connector_->TransferData(ctx_.get());
  EXPECT_THAT(conn_stats_table->ConsumeRecords(), IsEmpty());
  EXPECT_EQ(source_->ConnStatsUnattributedDropped(), 1);
  EXPECT_EQ(source_->NumUnattributedConnStats(), 0);

  // A late exit report does not bring the dropped stats back.
  ctx_->AddProcessCgroup(never_known, 4242, "/kubepods/besteffort/pod0f0f/cri-containerd-ab.scope");
  connector_->TransferData(ctx_.get());
  EXPECT_THAT(conn_stats_table->ConsumeRecords(), IsEmpty());
}

// The PID of the dead process is reused by another process (another start time) whose exit is
// reported: the held stats belong to the first process and are never attributed to the second.
TEST_F(SocketTraceConnectorTest, ConnStatsHeldAreNotAttributedThroughAReusedPID) {
  constexpr uint32_t kReusedPID = kPID + 4;
  SendShortLivedConnection(source_, kReusedPID, kPIDStartTimeTicks, 5, 300);
  DataTable* conn_stats_table = data_tables_[SocketTraceConnector::kConnStatsTableNum];

  connector_->TransferData(ctx_.get());
  EXPECT_THAT(conn_stats_table->ConsumeRecords(), IsEmpty());

  ctx_->AddProcessCgroup(md::UPID(kASID, kReusedPID, kPIDStartTimeTicks + 1000), 4242,
                         "/kubepods/besteffort/pod0f0f/cri-containerd-ab.scope");
  connector_->TransferData(ctx_.get());
  EXPECT_THAT(conn_stats_table->ConsumeRecords(), IsEmpty());
  EXPECT_EQ(source_->NumUnattributedConnStats(), 1);
  EXPECT_EQ(source_->ConnStatsUnattributedExported(), 0);
}

// At most stirling_conn_stats_unattributed_max keys are held; past it the stats of another unknown
// process are dropped at once and counted.
TEST_F(SocketTraceConnectorTest, ConnStatsHoldIsBounded) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_conn_stats_unattributed_max, 1);
  SendShortLivedConnection(source_, kPID + 5, kPIDStartTimeTicks, 5, 300);
  SendShortLivedConnection(source_, kPID + 6, kPIDStartTimeTicks, 6, 301);

  connector_->TransferData(ctx_.get());
  EXPECT_EQ(source_->NumUnattributedConnStats(), 1);
  EXPECT_EQ(source_->ConnStatsUnattributedHeld(), 1);
  EXPECT_EQ(source_->ConnStatsUnattributedOverCap(), 1);
}

TEST_F(SocketTraceConnectorTest, HTTPCredentialsAreRedacted) {
  const std::string_view kCredReq =
      "POST /login?access_token=cs-canary-20 HTTP/1.1\r\n"
      "Host: auth\r\n"
      "Authorization: Bearer cs-canary-21\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: 27\r\n"
      "\r\n"
      "{\"password\":\"cs-canary-22\"}";
  const std::string_view kCredResp =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: application/json\r\n"
      "Set-Cookie: session=cs-canary-23; HttpOnly\r\n"
      "Content-Length: 31\r\n"
      "\r\n"
      "{\"access_token\":\"cs-canary-24\"}";

  source_->AcceptControlEvent(event_gen_.InitConn());
  source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kCredReq));
  source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kCredResp));
  source_->AcceptControlEvent(event_gen_.InitClose());

  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  ASSERT_THAT(records, RecordBatchSizeIs(1));
  for (int idx : {kHTTPReqHeadersIdx, kHTTPReqPathIdx, kHTTPReqBodyIdx, kHTTPRespHeadersIdx,
                  kHTTPRespBodyIdx}) {
    EXPECT_THAT(ToStringVector(records[idx]), ElementsAre(Not(HasSubstr("cs-canary"))));
  }
  EXPECT_THAT(ToStringVector(records[kHTTPReqHeadersIdx]),
              ElementsAre(HasSubstr("Bearer <cred:sha256=")));
}

class SocketTraceConnectorWebSocketTest : public SocketTraceConnectorTest {
 protected:
  RecordBatch TransferUpgradedServerFrames(
      std::string_view frames, std::string_view upgrade_resp = testing::kHTTPUpgradeResp) {
    source_->AcceptControlEvent(event_gen_.InitConn());
    source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(testing::kHTTPUpgradeReq));
    source_->AcceptDataEvent(
        event_gen_.InitRecvEvent<kProtocolHTTP>(absl::StrCat(upgrade_resp, frames)));
    connector_->TransferData(ctx_.get());
    connector_->TransferData(ctx_.get());
    std::vector<TaggedRecordBatch> tablets = websocket_table_->ConsumeRecords();
    if (tablets.empty()) {
      return {};
    }
    return tablets[0].records;
  }

  DataTable* websocket_table_ = data_tables_[SocketTraceConnector::kWebSocketTableNum];
};

TEST_F(SocketTraceConnectorWebSocketTest, UpgradedConnectionProducesWebSocketEvents) {
  using std::string_view_literals::operator""sv;
  constexpr std::string_view kServerText = "\x81\x02hi"sv;
  constexpr std::string_view kClientMaskedText = "\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58"sv;

  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req =
      event_gen_.InitSendEvent<kProtocolHTTP>(testing::kHTTPUpgradeReq);
  std::unique_ptr<SocketDataEvent> resp =
      event_gen_.InitRecvEvent<kProtocolHTTP>(absl::StrCat(testing::kHTTPUpgradeResp, kServerText));
  std::unique_ptr<SocketDataEvent> client_msg =
      event_gen_.InitSendEvent<kProtocolHTTP>(kClientMaskedText);

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(req));
  source_->AcceptDataEvent(std::move(resp));
  source_->AcceptDataEvent(std::move(client_msg));
  connector_->TransferData(ctx_.get());
  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> http_tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & http_records, http_tablets);
  ASSERT_THAT(http_records, RecordBatchSizeIs(1));

  std::vector<TaggedRecordBatch> tablets = websocket_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  ASSERT_THAT(records, RecordBatchSizeIs(2));
  EXPECT_THAT(ToStringVector(records[kWebSocketPayloadIdx]), ElementsAre("hi", "Hello"));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kWebSocketDirectionIdx]), ElementsAre(2, 1));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kWebSocketOpcodeIdx]), ElementsAre(1, 1));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kWebSocketPayloadSizeIdx]), ElementsAre(2, 5));
}

TEST_F(SocketTraceConnectorWebSocketTest, TextPayloadCredentialsAreRedacted) {
  RecordBatch records =
      TransferUpgradedServerFrames(absl::StrCat("\x81\x18", R"({"token":"cs-canary-25"})"));
  ASSERT_THAT(records, RecordBatchSizeIs(1));
  EXPECT_THAT(ToStringVector(records[kWebSocketPayloadIdx]),
              ElementsAre(AllOf(HasSubstr("<cred:sha256="), Not(HasSubstr("cs-canary")))));
}

TEST_F(SocketTraceConnectorWebSocketTest, BinaryPayloadCredentialsAreRedacted) {
  RecordBatch records =
      TransferUpgradedServerFrames(absl::StrCat("\x82\x18", R"({"token":"cs-canary-26"})"));
  ASSERT_THAT(records, RecordBatchSizeIs(1));
  EXPECT_THAT(ToStringVector(records[kWebSocketPayloadIdx]),
              ElementsAre(AllOf(HasSubstr("<cred:sha256="), Not(HasSubstr("cs-canary")))));
}

TEST_F(SocketTraceConnectorWebSocketTest, NonTextPayloadsAreEscaped) {
  using std::string_view_literals::operator""sv;
  constexpr std::string_view kServerStdout = "\x82\x04\x01hi\n"sv;
  constexpr std::string_view kServerClose = "\x88\x02\x03\xe8"sv;

  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req =
      event_gen_.InitSendEvent<kProtocolHTTP>(testing::kHTTPUpgradeReq);
  std::unique_ptr<SocketDataEvent> resp = event_gen_.InitRecvEvent<kProtocolHTTP>(
      absl::StrCat(testing::kHTTPUpgradeResp, kServerStdout, kServerClose));

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(req));
  source_->AcceptDataEvent(std::move(resp));
  connector_->TransferData(ctx_.get());
  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = websocket_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  ASSERT_THAT(records, RecordBatchSizeIs(2));
  EXPECT_THAT(ToStringVector(records[kWebSocketPayloadIdx]),
              ElementsAre("\\x01hi\\x0A", "\\x03\\xE8"));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kWebSocketPayloadSizeIdx]), ElementsAre(4, 2));
}

TEST_F(SocketTraceConnectorWebSocketTest, K8sExecSessionProducesCommandRows) {
  using std::string_view_literals::operator""sv;
  constexpr std::string_view kExecReq =
      "GET /exec/ns/pod/ctr?command=sh&input=1&output=1&tty=1 HTTP/1.1\r\n"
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
  constexpr std::string_view kPrompt = "\x82\x05\x01/ # "sv;
  constexpr std::string_view kStdinId = "\x82\x03\x00id"sv;
  constexpr std::string_view kEchoId = "\x82\x03\x01id"sv;
  constexpr std::string_view kStdinEnter = "\x82\x02\x00\r"sv;
  constexpr std::string_view kStdout = "\x82\x0e\x01\r\nuid=0\r\n/ # "sv;
  constexpr std::string_view kStatus =
      "\x82\x23\x03"
      R"({"metadata":{},"status":"Success"})"sv;

  struct socket_control_event_t conn = event_gen_.InitConn();
  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kExecReq));
  source_->AcceptDataEvent(
      event_gen_.InitRecvEvent<kProtocolHTTP>(absl::StrCat(kExecResp, kPrompt)));
  connector_->TransferData(ctx_.get());
  source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kStdinId));
  source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kEchoId));
  source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolHTTP>(kStdinEnter));
  source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kStdout));
  source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP>(kStatus));
  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = websocket_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  ASSERT_THAT(records, RecordBatchSizeIs(3));
  EXPECT_THAT(ToStringVector(records[kWebSocketKindIdx]), ElementsAre("exec", "input", "exit"));
  EXPECT_THAT(ToStringVector(records[kWebSocketSubprotocolIdx]),
              ElementsAre("v5.channel.k8s.io", "v5.channel.k8s.io", "v5.channel.k8s.io"));
  EXPECT_THAT(ToStringVector(records[kWebSocketPayloadIdx]),
              ElementsAre("sh", "id", R"({"metadata":{},"status":"Success"})"));
  EXPECT_THAT(ToStringVector(records[kWebSocketOutputIdx]), ElementsAre("", "uid=0\n", ""));
}

TEST_F(SocketTraceConnectorWebSocketTest, LargeBinaryPayloadIsTruncatedBeforeEscaping) {
  std::string frame = {'\x82', '\x7e', '\x0f', '\xa0'};
  frame.append(4000, '\x01');

  RecordBatch records = TransferUpgradedServerFrames(frame);

  ASSERT_THAT(records, RecordBatchSizeIs(1));
  std::string payload = records[kWebSocketPayloadIdx]->Get<types::StringValue>(0);
  EXPECT_TRUE(absl::StartsWith(payload, "\\x01\\x01"));
  EXPECT_TRUE(absl::EndsWith(payload, DataTable::kTruncatedMsg));
  EXPECT_LE(payload.size(), FLAGS_max_body_bytes + strlen(DataTable::kTruncatedMsg));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kWebSocketPayloadSizeIdx]), ElementsAre(4000));
}

TEST_F(SocketTraceConnectorWebSocketTest, CompressedPayloadIsRemoved) {
  using std::string_view_literals::operator""sv;
  constexpr std::string_view kCompressedText = "\xc1\x07\xf2\x48\xcd\xc9\xc9\x07\x00"sv;
  // A frame is compressed only on a connection that agreed on an extension (RFC 6455,
  // section 5.2).
  constexpr std::string_view kUpgradeRespWithDeflate =
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Extensions: permessage-deflate\r\n"
      "\r\n";

  RecordBatch records = TransferUpgradedServerFrames(kCompressedText, kUpgradeRespWithDeflate);

  ASSERT_THAT(records, RecordBatchSizeIs(1));
  EXPECT_THAT(ToStringVector(records[kWebSocketPayloadIdx]), ElementsAre("<removed: compressed>"));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kWebSocketPayloadSizeIdx]), ElementsAre(7));
}

TEST_F(SocketTraceConnectorWebSocketTest, CompressedFrameWithoutAnExtensionIsNotAFrame) {
  using std::string_view_literals::operator""sv;
  constexpr std::string_view kCompressedText = "\xc1\x07\xf2\x48\xcd\xc9\xc9\x07\x00"sv;

  RecordBatch records = TransferUpgradedServerFrames(kCompressedText);

  EXPECT_TRUE(records.empty());
}

// Sends secrets over connections whose messages are reconstructed. None may reach the table.
class SocketTraceConnectorWebSocketCredentialsTest : public SocketTraceConnectorWebSocketTest {
 protected:
  // What a secret begins with, however long it is.
  static constexpr std::string_view kCanary = "cs-canary";

  struct Row {
    std::string kind;
    std::string payload;
    std::string output;
  };

  // What the table holds of a connection, whose client the traced process is.
  std::vector<Row> Trace(const ws::Session& session) {
    testing::EventGenerator event_gen(&mock_clock_, kPID, ++fd_);
    const ws::Connection& conn = session.conn();
    std::string upgrade_resp =
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n";
    if (!conn.subprotocol.empty()) {
      absl::StrAppend(&upgrade_resp, "Sec-WebSocket-Protocol: ", conn.subprotocol, "\r\n");
    }
    if (!conn.extensions.empty()) {
      absl::StrAppend(&upgrade_resp, "Sec-WebSocket-Extensions: ", conn.extensions, "\r\n");
    }
    absl::StrAppend(&upgrade_resp, "\r\n");

    source_->AcceptControlEvent(event_gen.InitConn());
    source_->AcceptDataEvent(event_gen.InitSendEvent<kProtocolHTTP>(testing::kHTTPUpgradeReq));
    source_->AcceptDataEvent(event_gen.InitRecvEvent<kProtocolHTTP>(upgrade_resp));
    for (const ws::Sent& sent : session.sent()) {
      source_->AcceptDataEvent(sent.type == message_type_t::kRequest
                                   ? event_gen.InitSendEvent<kProtocolHTTP>(sent.wire)
                                   : event_gen.InitRecvEvent<kProtocolHTTP>(sent.wire));
    }
    source_->AcceptControlEvent(event_gen.InitClose());
    constexpr int kIterations = 3;
    for (int i = 0; i < kIterations; ++i) {
      connector_->TransferData(ctx_.get());
    }

    std::vector<Row> rows;
    for (const TaggedRecordBatch& tablet : websocket_table_->ConsumeRecords()) {
      const std::vector<std::string> kinds = ToStringVector(tablet.records[kWebSocketKindIdx]);
      const std::vector<std::string> payloads =
          ToStringVector(tablet.records[kWebSocketPayloadIdx]);
      const std::vector<std::string> outputs = ToStringVector(tablet.records[kWebSocketOutputIdx]);
      for (size_t i = 0; i < kinds.size(); ++i) {
        rows.push_back({kinds[i], payloads[i], outputs[i]});
      }
    }
    return rows;
  }

  int32_t fd_ = kFD;
};

TEST_F(SocketTraceConnectorWebSocketCredentialsTest, MessagesAndCallsInAnyEncoding) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);

  // The content as the application sends it: as it is, or compressed by the application, each
  // message by itself, or all the messages of a side in one stream.
  using Encode = std::string (*)(ws::Packer*, std::string_view);
  const Encode kPlain = [](ws::Packer*, std::string_view content) { return std::string(content); };
  const Encode kGzip = [](ws::Packer*, std::string_view content) { return ws::Gzip(content); };
  const Encode kZlib = [](ws::Packer*, std::string_view content) {
    return ws::Packer(ws::kZlibFormat).Pack(content, Z_FINISH);
  };
  const Encode kZlibStream = [](ws::Packer* side, std::string_view content) {
    return side->Pack(content, Z_SYNC_FLUSH);
  };
  struct Encoding {
    std::string_view name;
    uint8_t opcode;
    Encode encode;
    bool deflated;
  };
  const Encoding kEncodings[] = {
      {"text", ws::kOpText, kPlain, false},
      {"deflated text", ws::kOpText, kPlain, true},
      {"binary", ws::kOpBinary, kPlain, false},
      {"deflated binary", ws::kOpBinary, kPlain, true},
      {"gzip in binary", ws::kOpBinary, kGzip, false},
      {"zlib in binary", ws::kOpBinary, kZlib, false},
      {"zlib stream in binary", ws::kOpBinary, kZlibStream, false},
  };
  constexpr std::string_view kFields[] = {"access_token", "id_token", "refresh_token", "token",
                                          "api_key",      "apikey",   "client_secret", "password",
                                          "secret",       "Password", "ACCESS_TOKEN"};

  for (const Encoding& encoding : kEncodings) {
    for (std::string_view field : kFields) {
      for (const std::vector<size_t>& frame_sizes :
           {std::vector<size_t>{}, std::vector<size_t>{1, 0, 20}}) {
        SCOPED_TRACE(absl::StrCat(encoding.name, ", ", field, ", ", frame_sizes.size() + 1));
        const auto member = [&](std::string_view side) {
          return absl::Substitute(R"("user":"u","$0" : "$1-$2")", field, kCanary, side);
        };
        ws::Session session({"/", "", encoding.deflated ? "permessage-deflate" : ""});
        const ws::Shape shape{encoding.deflated, frame_sizes};
        ws::Packer client(ws::kZlibFormat);
        ws::Packer server(ws::kZlibFormat);
        const std::string request =
            absl::Substitute(R"({"id":7,"method":"login","params":{$0}})", member("request"));
        const std::string response =
            absl::Substitute(R"({"id":7,"result":{$0}})", member("response"));
        const std::string event = absl::Substitute(R"({"event":1,$0})", member("event"));
        session.Request(encoding.opcode, encoding.encode(&client, request), shape);
        session.Response(encoding.opcode, encoding.encode(&server, response), shape);
        session.Response(encoding.opcode, encoding.encode(&server, event), shape);

        const std::vector<Row> rows = Trace(session);

        // The messages were decoded, and nothing else of them is missing.
        ASSERT_EQ(rows.size(), 2U);
        EXPECT_EQ(rows[0].kind, "call");
        EXPECT_THAT(rows[0].payload, AllOf(HasSubstr(R"("method":"login")"), HasSubstr("<cred:")));
        EXPECT_THAT(rows[0].output, AllOf(HasSubstr(R"("result")"), HasSubstr("<cred:")));
        EXPECT_EQ(rows[1].kind, "frame");
        EXPECT_THAT(rows[1].payload, AllOf(HasSubstr(R"("event":1)"), HasSubstr("<cred:")));
        for (const Row& row : rows) {
          EXPECT_THAT(row.payload, AllOf(HasSubstr(R"("user":"u")"), Not(HasSubstr(kCanary))));
          EXPECT_THAT(row.output, Not(HasSubstr(kCanary)));
        }
      }
    }
  }
}

TEST_F(SocketTraceConnectorWebSocketCredentialsTest, SecretsThatTheLimitCuts) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);
  constexpr size_t kLimit = 128;
  PX_SET_FOR_SCOPE(FLAGS_websocket_payload_limit_bytes, kLimit);
  PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, kLimit);

  // Compressed content is only looked for in binary messages: a text message is UTF-8.
  const struct {
    uint8_t opcode;
    bool compressed;
  } kCases[] = {{ws::kOpText, false}, {ws::kOpBinary, false}, {ws::kOpBinary, true}};
  for (const auto& c : kCases) {
    for (size_t padding = 0; padding <= kLimit; ++padding) {
      SCOPED_TRACE(absl::StrCat("opcode ", c.opcode, ", gzip ", c.compressed, ", at ", padding));
      const std::string content = absl::Substitute(R"({"p":"$0","token":"$1-of-many-bytes"})",
                                                   std::string(padding, 'x'), kCanary);
      ws::Session session(ws::Connection{});
      session.Response(c.opcode, c.compressed ? ws::Gzip(content) : content);

      const std::vector<Row> rows = Trace(session);

      ASSERT_EQ(rows.size(), 1U);
      // Not even the first bytes of a secret may be left.
      EXPECT_THAT(rows[0].payload,
                  AllOf(HasSubstr(R"("p":")"), Not(HasSubstr(kCanary.substr(0, 3)))));
    }
  }
}

TEST_F(SocketTraceConnectorWebSocketCredentialsTest, HeadersOfStreams) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, true);

  const std::string secret(kCanary);
  // Each header with a value that stays, if there is one.
  const struct {
    ws::spdy::HeaderList headers;
    std::string_view stays;
  } kCases[] = {
      {{{"authorization", "Bearer " + secret}}, "authorization: Bearer <cred:"},
      {{{"proxy-authorization", "Basic " + secret}}, "proxy-authorization: Basic <cred:"},
      {{{"x-api-key", secret}}, "x-api-key: <cred:"},
      {{{"x-auth-token", secret}}, "x-auth-token: <cred:"},
      {{{"cookie", "session=" + secret + "; other=" + secret}}, "cookie: session=<cred:"},
      {{{"set-cookie", "session=" + secret + "; Path=/"}}, "; Path=/"},
      {{{":path", "/a?token=" + secret + "&b=c"}}, "&b=c"},
      {{{"location", "https://host/a?b=c&access_token=" + secret}}, "https://host/a?b=c&"},
      // More than one value, with a zero between them.
      {{{"set-cookie",
         absl::StrCat("a=", secret, "; Path=/", std::string(1, '\0'), "b=", secret, "; HttpOnly")}},
       "; HttpOnly"},
      {{{"x-api-key", absl::StrCat(secret, std::string(1, '\0'), secret)}}, "x-api-key: <cred:"},
      {{{"authorization",
         absl::StrCat("Bearer ", secret, std::string(1, '\0'), "Bearer ", secret)}},
       "authorization: Bearer <cred:"},
  };

  for (const auto& c : kCases) {
    // Either side can open a stream.
    for (const message_type_t side : {message_type_t::kRequest, message_type_t::kResponse}) {
      SCOPED_TRACE(absl::StrCat(c.headers[0].first, ", side ", static_cast<int>(side)));
      ws::spdy::HeaderList headers = c.headers;
      headers.emplace_back("port", "80");
      ws::Session session({"/", "SPDY/3.1+portforward.k8s.io", ""});
      ws::spdy::Writer writer;
      session.Send(side, ws::kOpBinary, writer.SynStream(1, headers));

      const std::vector<Row> rows = Trace(session);

      ASSERT_EQ(rows.size(), 1U);
      EXPECT_EQ(rows[0].kind, "stream");
      EXPECT_THAT(rows[0].payload,
                  AllOf(HasSubstr(c.stays), HasSubstr("port: 80"), Not(HasSubstr(kCanary))));
    }
  }
}

TEST_F(SocketTraceConnectorTest, HTTPDelayedRespBody) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> event0_req = event_gen_.InitSendEvent<kProtocolHTTP>(kReq4);
  std::unique_ptr<SocketDataEvent> event0_resp_header =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kResp4Header);
  std::unique_ptr<SocketDataEvent> event0_resp_body =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kResp4Body);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  connector_->TransferData(ctx_.get());

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(event0_req));
  source_->AcceptDataEvent(std::move(event0_resp_header));
  connector_->TransferData(ctx_.get());

  // Simulate a large delay between the resp header and body.
  mock_clock_.advance(2000000000);
  connector_->TransferData(ctx_.get());

  // Resp body.
  source_->AcceptDataEvent(std::move(event0_resp_body));
  connector_->TransferData(ctx_.get());

  // ConnClose.
  source_->AcceptControlEvent(close_event);
  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);

  EXPECT_THAT(records, RecordBatchSizeIs(1));
  EXPECT_THAT(ToStringVector(records[kHTTPReqBodyIdx]), ElementsAre(""));
  EXPECT_THAT(ToStringVector(records[kHTTPRespBodyIdx]), ElementsAre("hello world"));
}

TEST_F(SocketTraceConnectorTest, HTTPContentType) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> event0_req = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> event0_resp_json =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kJSONResp);
  std::unique_ptr<SocketDataEvent> event1_req = event_gen_.InitSendEvent<kProtocolHTTP>(kReq1);
  std::unique_ptr<SocketDataEvent> event1_resp_text =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kTextResp);
  std::unique_ptr<SocketDataEvent> event2_req = event_gen_.InitSendEvent<kProtocolHTTP>(kReq1);
  std::unique_ptr<SocketDataEvent> event2_resp_bin =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kAppOctetResp);
  std::unique_ptr<SocketDataEvent> event3_req = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> event3_resp_json =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kJSONResp);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  // Registers a new connection.
  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(event0_req));
  source_->AcceptDataEvent(std::move(event0_resp_json));
  source_->AcceptDataEvent(std::move(event1_req));
  source_->AcceptDataEvent(std::move(event1_resp_text));
  source_->AcceptDataEvent(std::move(event2_req));
  source_->AcceptDataEvent(std::move(event2_resp_bin));
  source_->AcceptDataEvent(std::move(event3_req));
  source_->AcceptDataEvent(std::move(event3_resp_json));
  source_->AcceptControlEvent(close_event);

  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);

  EXPECT_THAT(records, RecordBatchSizeIs(4))
      << "The filter is changed to require 'application/json' in Content-Type header, "
         "and event_json Content-Type matches, and is selected";
  EXPECT_THAT(ToStringVector(records[kHTTPRespBodyIdx]),
              ElementsAre("foo", "bar", "<removed: non-text content-type>", "foo"));
  EXPECT_THAT(ToIntVector<types::Time64NSValue>(records[kHTTPTimeIdx]),
              ElementsAre(source_->ConvertToRealTime(3), source_->ConvertToRealTime(5),
                          source_->ConvertToRealTime(7), source_->ConvertToRealTime(9)));
}

TEST_F(SocketTraceConnectorTest, Truncation) {
  const std::string_view kResp0 =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: json\r\n"
      "Content-Length: 26\r\n"
      "\r\n"
      "abcdefghijklmnopqrstuvwxyz";

  PX_SET_FOR_SCOPE(FLAGS_max_body_bytes, 5);

  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req_event0 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> resp_event0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(req_event0));
  source_->AcceptDataEvent(std::move(resp_event0));
  source_->AcceptControlEvent(close_event);

  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);

  EXPECT_THAT(records, RecordBatchSizeIs(1));
  EXPECT_THAT(ToStringVector(records[kHTTPRespBodyIdx]), ElementsAre("abcde... [TRUNCATED]"));
}

// Use CQL protocol to check sorting, because it supports parallel request-response streams.
TEST_F(SocketTraceConnectorTest, SortedByResponseTime) {
  using protocols::cass::ReqOp;
  using protocols::cass::RespOp;
  using protocols::cass::testutils::CreateCQLEmptyEvent;
  using protocols::cass::testutils::CreateCQLEvent;

  // A CQL request with CQL_VERSION=3.0.0.
  constexpr uint8_t kStartupReq1[] = {0x00, 0x01, 0x00, 0x0b, 0x43, 0x51, 0x4c, 0x5f,
                                      0x56, 0x45, 0x52, 0x53, 0x49, 0x4f, 0x4e, 0x00,
                                      0x05, 0x33, 0x2e, 0x30, 0x2e, 0x30};

  // A CQL request with CQL_VERSION=3.0.1
  // Note that last byte is different than request above.
  constexpr uint8_t kStartupReq2[] = {0x00, 0x01, 0x00, 0x0b, 0x43, 0x51, 0x4c, 0x5f,
                                      0x56, 0x45, 0x52, 0x53, 0x49, 0x4f, 0x4e, 0x00,
                                      0x05, 0x33, 0x2e, 0x30, 0x2e, 0x31};

  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req1 =
      event_gen_.InitSendEvent<kProtocolCQL>(CreateCQLEvent(ReqOp::kStartup, kStartupReq1, 1));
  std::unique_ptr<SocketDataEvent> req2 =
      event_gen_.InitSendEvent<kProtocolCQL>(CreateCQLEvent(ReqOp::kStartup, kStartupReq2, 2));
  std::unique_ptr<SocketDataEvent> resp2 =
      event_gen_.InitRecvEvent<kProtocolCQL>(CreateCQLEmptyEvent(RespOp::kReady, 2));
  std::unique_ptr<SocketDataEvent> resp1 =
      event_gen_.InitRecvEvent<kProtocolCQL>(CreateCQLEmptyEvent(RespOp::kReady, 1));
  struct socket_control_event_t close_event = event_gen_.InitClose();

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(req1));
  source_->AcceptDataEvent(std::move(req2));
  source_->AcceptDataEvent(std::move(resp2));
  source_->AcceptDataEvent(std::move(resp1));
  source_->AcceptControlEvent(close_event);

  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = cql_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  EXPECT_THAT(records, RecordBatchSizeIs(2));

  // Note that results are sorted by response time, not request time.
  EXPECT_THAT(ToStringVector(records[kCQLReqBody]),
              ElementsAre(R"({"CQL_VERSION":"3.0.1"})", R"({"CQL_VERSION":"3.0.0"})"));
}

TEST_F(SocketTraceConnectorTest, UPIDCheck) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> event0_req = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> event0_resp = event_gen_.InitRecvEvent<kProtocolHTTP>(kJSONResp);
  std::unique_ptr<SocketDataEvent> event1_req = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> event1_resp = event_gen_.InitRecvEvent<kProtocolHTTP>(kJSONResp);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  // Registers a new connection.
  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(std::move(event0_req)));
  source_->AcceptDataEvent(std::move(std::move(event0_resp)));
  source_->AcceptDataEvent(std::move(std::move(event1_req)));
  source_->AcceptDataEvent(std::move(std::move(event1_resp)));
  source_->AcceptControlEvent(close_event);

  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);

  ASSERT_THAT(records, RecordBatchSizeIs(2));

  for (int i = 0; i < 2; ++i) {
    auto val = records[kHTTPUPIDIdx]->Get<types::UInt128Value>(i);
    md::UPID upid(val.val);

    EXPECT_EQ(upid.pid(), kPID);
    EXPECT_EQ(upid.start_ts(), kPIDStartTimeTicks);
    EXPECT_EQ(upid.asid(), kASID);
  }
}

TEST_F(SocketTraceConnectorTest, AppendNonContiguousEvents) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> event0 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> event1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  std::unique_ptr<SocketDataEvent> event2 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq1);
  std::unique_ptr<SocketDataEvent> event3 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kResp1.substr(0, kResp1.length() / 2));
  std::unique_ptr<SocketDataEvent> event4 =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kResp1.substr(kResp1.length() / 2));
  std::unique_ptr<SocketDataEvent> event5 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq2);
  std::unique_ptr<SocketDataEvent> event6 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp2);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  std::vector<TaggedRecordBatch> tablets;

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(event0));
  source_->AcceptDataEvent(std::move(event2));
  source_->AcceptDataEvent(std::move(event5));
  source_->AcceptDataEvent(std::move(event1));
  source_->AcceptDataEvent(std::move(event4));
  source_->AcceptDataEvent(std::move(event6));
  connector_->TransferData(ctx_.get());
  connector_->TransferData(ctx_.get());

  tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);

  EXPECT_THAT(records, RecordBatchSizeIs(2));

  source_->AcceptDataEvent(std::move(event3));
  source_->AcceptControlEvent(close_event);
  connector_->TransferData(ctx_.get());

  tablets = http_table_->ConsumeRecords();
  ASSERT_TRUE(tablets.empty()) << "Late events won't get processed.";
}

TEST_F(SocketTraceConnectorTest, NoEvents) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> event0 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> event1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  std::vector<TaggedRecordBatch> tablets;

  // Check empty transfer.
  source_->AcceptControlEvent(conn);
  connector_->TransferData(ctx_.get());

  tablets = http_table_->ConsumeRecords();
  ASSERT_TRUE(tablets.empty());

  // Check empty transfer following a successful transfer.
  source_->AcceptDataEvent(std::move(event0));
  source_->AcceptDataEvent(std::move(event1));
  connector_->TransferData(ctx_.get());

  tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  EXPECT_THAT(records, RecordBatchSizeIs(1));

  // No new events, so expect no data.
  connector_->TransferData(ctx_.get());
  tablets = http_table_->ConsumeRecords();
  ASSERT_TRUE(tablets.empty());

  // Close event shouldn't cause any new data either.
  source_->AcceptControlEvent(close_event);
  connector_->TransferData(ctx_.get());
  tablets = http_table_->ConsumeRecords();
  ASSERT_TRUE(tablets.empty());
}

TEST_F(SocketTraceConnectorTest, RequestResponseMatching) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req_event0 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> resp_event0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  std::unique_ptr<SocketDataEvent> req_event1 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq1);
  std::unique_ptr<SocketDataEvent> resp_event1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp1);
  std::unique_ptr<SocketDataEvent> req_event2 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq2);
  std::unique_ptr<SocketDataEvent> resp_event2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp2);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(req_event0));
  source_->AcceptDataEvent(std::move(req_event1));
  source_->AcceptDataEvent(std::move(req_event2));
  source_->AcceptDataEvent(std::move(resp_event0));
  source_->AcceptDataEvent(std::move(resp_event1));
  source_->AcceptDataEvent(std::move(resp_event2));
  source_->AcceptControlEvent(close_event);
  connector_->TransferData(ctx_.get());

  std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  EXPECT_THAT(records, RecordBatchSizeIs(3));

  EXPECT_THAT(ToStringVector(records[kHTTPRespBodyIdx]), ElementsAre("foo", "bar", "doe"));
  EXPECT_THAT(ToStringVector(records[kHTTPReqMethodIdx]), ElementsAre("GET", "GET", "GET"));
  EXPECT_THAT(ToStringVector(records[kHTTPReqPathIdx]),
              ElementsAre("/index.html", "/data.html", "/logs.html"));
}

TEST_F(SocketTraceConnectorTest, MissingEventInStream) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req_event0 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> resp_event0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  std::unique_ptr<SocketDataEvent> req_event1 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq1);
  std::unique_ptr<SocketDataEvent> resp_event1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp1);
  std::unique_ptr<SocketDataEvent> req_event2 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq2);
  std::unique_ptr<SocketDataEvent> resp_event2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp2);
  std::unique_ptr<SocketDataEvent> req_event3 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> resp_event3 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  // No Close event (connection still active).

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(req_event0));
  source_->AcceptDataEvent(std::move(req_event1));
  source_->AcceptDataEvent(std::move(req_event2));
  source_->AcceptDataEvent(std::move(resp_event0));
  PX_UNUSED(resp_event1);  // Missing event.
  source_->AcceptDataEvent(std::move(resp_event2));
  connector_->TransferData(ctx_.get());

  {
    std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
    ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
    EXPECT_THAT(records, RecordBatchSizeIs(2));
    EXPECT_OK(source_->GetConnTracker(kPID, kFD));
  }

  // Processing of resp_event3 will result in one more record.
  source_->AcceptDataEvent(std::move(req_event3));
  source_->AcceptDataEvent(std::move(resp_event3));
  connector_->TransferData(ctx_.get());

  {
    std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
    ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
    EXPECT_THAT(records, RecordBatchSizeIs(1));
    EXPECT_OK(source_->GetConnTracker(kPID, kFD));
  }
}

TEST_F(SocketTraceConnectorTest, ConnectionCleanupInOrder) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req_event0 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> req_event1 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq1);
  std::unique_ptr<SocketDataEvent> req_event2 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq2);
  std::unique_ptr<SocketDataEvent> resp_event0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  std::unique_ptr<SocketDataEvent> resp_event1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp1);
  std::unique_ptr<SocketDataEvent> resp_event2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp2);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  EXPECT_NOT_OK(source_->GetConnTracker(kPID, kFD));

  source_->AcceptControlEvent(conn);

  EXPECT_OK(source_->GetConnTracker(kPID, kFD));
  connector_->TransferData(ctx_.get());
  EXPECT_OK(source_->GetConnTracker(kPID, kFD));

  source_->AcceptDataEvent(std::move(req_event0));
  source_->AcceptDataEvent(std::move(req_event2));
  source_->AcceptDataEvent(std::move(req_event1));
  source_->AcceptDataEvent(std::move(resp_event0));
  source_->AcceptDataEvent(std::move(resp_event1));
  source_->AcceptDataEvent(std::move(resp_event2));

  EXPECT_OK(source_->GetConnTracker(kPID, kFD));
  connector_->TransferData(ctx_.get());
  EXPECT_OK(source_->GetConnTracker(kPID, kFD));

  source_->AcceptControlEvent(close_event);
  // CloseConnEvent results in countdown = kDeathCountdownIters.

  // Death countdown period: keep calling Transfer Data to increment iterations.
  for (int32_t i = 0; i < ConnTracker::kDeathCountdownIters - 1; ++i) {
    EXPECT_OK(source_->GetConnTracker(kPID, kFD));
    connector_->TransferData(ctx_.get());
  }

  EXPECT_OK(source_->GetConnTracker(kPID, kFD));
  connector_->TransferData(ctx_.get());
  EXPECT_NOT_OK(source_->GetConnTracker(kPID, kFD));
}

TEST_F(SocketTraceConnectorTest, ConnectionCleanupOutOfOrder) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req_event0 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> req_event1 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq1);
  std::unique_ptr<SocketDataEvent> req_event2 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq2);
  std::unique_ptr<SocketDataEvent> resp_event0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  std::unique_ptr<SocketDataEvent> resp_event1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp1);
  std::unique_ptr<SocketDataEvent> resp_event2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp2);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  source_->AcceptDataEvent(std::move(req_event1));
  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(req_event0));
  source_->AcceptDataEvent(std::move(resp_event2));
  source_->AcceptDataEvent(std::move(resp_event0));

  connector_->TransferData(ctx_.get());
  EXPECT_OK(source_->GetConnTracker(kPID, kFD));

  source_->AcceptControlEvent(close_event);
  source_->AcceptDataEvent(std::move(resp_event1));
  source_->AcceptDataEvent(std::move(req_event2));

  // CloseConnEvent results in countdown = kDeathCountdownIters.

  // Death countdown period: keep calling Transfer Data to increment iterations.
  for (int32_t i = 0; i < ConnTracker::kDeathCountdownIters - 1; ++i) {
    connector_->TransferData(ctx_.get());
    EXPECT_OK(source_->GetConnTracker(kPID, kFD));
  }

  connector_->TransferData(ctx_.get());
  EXPECT_NOT_OK(source_->GetConnTracker(kPID, kFD));
}

TEST_F(SocketTraceConnectorTest, ConnectionCleanupMissingDataEvent) {
  struct socket_control_event_t conn = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> req_event0 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> req_event1 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq1);
  std::unique_ptr<SocketDataEvent> req_event2 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq2);
  std::unique_ptr<SocketDataEvent> req_event3 = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> resp_event0 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  std::unique_ptr<SocketDataEvent> resp_event1 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp1);
  std::unique_ptr<SocketDataEvent> resp_event2 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp2);
  std::unique_ptr<SocketDataEvent> resp_event3 = event_gen_.InitRecvEvent<kProtocolHTTP>(kResp2);
  struct socket_control_event_t close_event = event_gen_.InitClose();

  source_->AcceptControlEvent(conn);
  source_->AcceptDataEvent(std::move(req_event0));
  source_->AcceptDataEvent(std::move(req_event1));
  source_->AcceptDataEvent(std::move(req_event2));
  source_->AcceptDataEvent(std::move(resp_event0));
  PX_UNUSED(resp_event1);  // Missing event.
  source_->AcceptDataEvent(std::move(resp_event2));
  source_->AcceptControlEvent(close_event);

  // CloseConnEvent results in countdown = kDeathCountdownIters.

  // Death countdown period: keep calling Transfer Data to increment iterations.
  for (int32_t i = 0; i < ConnTracker::kDeathCountdownIters - 1; ++i) {
    connector_->TransferData(ctx_.get());
    EXPECT_OK(source_->GetConnTracker(kPID, kFD));
  }

  connector_->TransferData(ctx_.get());
  EXPECT_NOT_OK(source_->GetConnTracker(kPID, kFD));
}

TEST_F(SocketTraceConnectorTest, ConnectionCleanupOldGenerations) {
  struct socket_control_event_t conn0 = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> conn0_req_event = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> conn0_resp_event =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);
  struct socket_control_event_t conn0_close = event_gen_.InitClose();

  struct socket_control_event_t conn1 = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> conn1_req_event = event_gen_.InitSendEvent<kProtocolHTTP>(kReq1);
  std::unique_ptr<SocketDataEvent> conn1_resp_event =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kResp1);
  struct socket_control_event_t conn1_close = event_gen_.InitClose();

  struct socket_control_event_t conn2 = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> conn2_req_event = event_gen_.InitSendEvent<kProtocolHTTP>(kReq2);
  std::unique_ptr<SocketDataEvent> conn2_resp_event =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kResp2);
  struct socket_control_event_t conn2_close = event_gen_.InitClose();

  // Simulating scrambled order due to perf buffer, with a couple missing events.
  source_->AcceptDataEvent(std::move(conn0_req_event));
  source_->AcceptControlEvent(conn1);
  source_->AcceptControlEvent(conn2_close);
  source_->AcceptDataEvent(std::move(conn0_resp_event));
  source_->AcceptControlEvent(conn0);
  source_->AcceptDataEvent(std::move(conn2_req_event));
  source_->AcceptDataEvent(std::move(conn1_resp_event));
  source_->AcceptDataEvent(std::move(conn1_req_event));
  source_->AcceptControlEvent(conn2);
  source_->AcceptDataEvent(std::move(conn2_resp_event));
  PX_UNUSED(conn0_close);  // Missing close event.
  PX_UNUSED(conn1_close);  // Missing close event.

  connector_->TransferData(ctx_.get());
  EXPECT_OK(source_->GetConnTracker(kPID, kFD));

  // TransferData results in countdown = kDeathCountdownIters for old generations.

  // Death countdown period: keep calling Transfer Data to increment iterations.
  for (int32_t i = 0; i < ConnTracker::kDeathCountdownIters - 1; ++i) {
    connector_->TransferData(ctx_.get());
  }

  connector_->TransferData(ctx_.get());
  EXPECT_NOT_OK(source_->GetConnTracker(kPID, kFD));
}

TEST_F(SocketTraceConnectorTest, ConnectionCleanupNoProtocol) {
  struct socket_control_event_t conn0 = event_gen_.InitConn();
  struct socket_control_event_t conn0_close = event_gen_.InitClose();

  source_->AcceptControlEvent(conn0);
  source_->AcceptControlEvent(conn0_close);

  // TransferData results in countdown = kDeathCountdownIters for old generations.

  // Death countdown period: keep calling Transfer Data to increment iterations.
  for (int32_t i = 0; i < ConnTracker::kDeathCountdownIters - 1; ++i) {
    connector_->TransferData(ctx_.get());
    EXPECT_OK(source_->GetConnTracker(kPID, kFD));
  }

  connector_->TransferData(ctx_.get());
  EXPECT_NOT_OK(source_->GetConnTracker(kPID, kFD));
}

TEST_F(SocketTraceConnectorTest, ConnectionCleanupCollecting) {
  // Create an event with family PX_AF_UNKNOWN so that tracker goes into collecting state.
  struct socket_control_event_t conn0 = event_gen_.InitConn();
  conn0.open.raddr.sa.sa_family = PX_AF_UNKNOWN;

  std::unique_ptr<SocketDataEvent> conn0_req_event =
      event_gen_.InitSendEvent<kProtocolHTTP>(kReq0.substr(0, 10));

  // Need an initial TransferData() to initialize the times.
  connector_->TransferData(ctx_.get());

  source_->AcceptControlEvent(conn0);
  source_->AcceptDataEvent(std::move(conn0_req_event));

  // After events arrive, we expect the tracker to be in collecting state
  {
    ASSERT_OK_AND_ASSIGN(const ConnTracker* tracker, source_->GetConnTracker(kPID, kFD));
    ASSERT_EQ(tracker->state(), ConnTracker::State::kCollecting);
    ASSERT_GT(tracker->send_data().data_buffer().size(), 0);
  }

  connector_->TransferData(ctx_.get());

  // With default TransferData(), we expect the data to be retained.
  {
    ASSERT_OK_AND_ASSIGN(const ConnTracker* tracker, source_->GetConnTracker(kPID, kFD));
    ASSERT_EQ(tracker->state(), ConnTracker::State::kCollecting);
    ASSERT_GT(tracker->send_data().data_buffer().size(), 0);
  }

  // Now set retention size to 0 and expect the collecting tracker to be cleaned-up.
  PX_SET_FOR_SCOPE(FLAGS_datastream_buffer_retention_size, 0);
  connector_->TransferData(ctx_.get());

  {
    ASSERT_OK_AND_ASSIGN(const ConnTracker* tracker, source_->GetConnTracker(kPID, kFD));
    ASSERT_EQ(tracker->state(), ConnTracker::State::kCollecting);
    ASSERT_EQ(tracker->send_data().data_buffer().size(), 0);
  }
}

TEST_F(SocketTraceConnectorTest, ConnectionCleanupInactiveDead) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_check_proc_for_conn_close, true);

  // Inactive dead connections are determined by checking the /proc filesystem.
  // Here we create a PID that is a valid number, but non-existent on any Linux system.
  // Note that max PID bits in Linux is 22 bits.
  const uint32_t impossible_pid = 1 << 23;

  testing::EventGenerator event_gen(&mock_clock_, impossible_pid, 1);
  struct socket_control_event_t conn0 = event_gen.InitConn();

  std::unique_ptr<SocketDataEvent> conn0_req_event = event_gen.InitSendEvent<kProtocolHTTP>(kReq0);

  std::unique_ptr<SocketDataEvent> conn0_resp_event =
      event_gen.InitRecvEvent<kProtocolHTTP>(kResp0);

  // Simulating events being emitted from BPF perf buffer.
  source_->AcceptControlEvent(conn0);
  source_->AcceptDataEvent(std::move(conn0_req_event));
  source_->AcceptDataEvent(std::move(conn0_resp_event));

  // Note that close event was not recorded, so this connection remains open.

  // Start with an active connection.
  EXPECT_OK(source_->GetConnTracker(impossible_pid, 1));

  // A bunch of iterations to trigger the idleness check.
  for (int i = 0; i < 100; ++i) {
    connector_->TransferData(ctx_.get());
  }

  // Connection should have been marked as idle by now,
  // and a check of /proc/<pid>/<fd> will trigger MarkForDeath().

  EXPECT_NOT_OK(source_->GetConnTracker(impossible_pid, 1));
}

TEST_F(SocketTraceConnectorTest, ConnectionCleanupInactiveAlive) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_check_proc_for_conn_close, true);
  std::chrono::seconds kInactivityDuration(1);
  ConnTracker::set_inactivity_duration(kInactivityDuration);

  // Inactive alive connections are determined by checking the /proc filesystem.
  // Here we create a PID that is a real PID, by using the test process itself.
  // And we create a real FD, by using FD 1, which is stdout.

  uint32_t real_pid = getpid();
  uint32_t real_fd = 1;

  testing::EventGenerator event_gen(&mock_clock_, real_pid, real_fd);
  struct socket_control_event_t conn0 = event_gen.InitConn();

  // An incomplete message means it shouldn't be parseable (we don't want TransferData to succeed).
  std::unique_ptr<SocketDataEvent> conn0_req_event =
      event_gen.InitSendEvent<kProtocolHTTP>("GET /index.html HTTP/1.1\r\n");

  std::vector<TaggedRecordBatch> tablets;

  // Simulating events being emitted from BPF perf buffer.
  source_->AcceptControlEvent(conn0);
  source_->AcceptDataEvent(std::move(conn0_req_event));

  for (int i = 0; i < 100; ++i) {
    connector_->TransferData(ctx_.get());
    EXPECT_OK(source_->GetConnTracker(real_pid, real_fd));
  }

  // Advance the time by the inactivity duration.
  mock_clock_.advance(
      std::chrono::duration_cast<std::chrono::nanoseconds>(kInactivityDuration).count());

  // Connection should be timed out by next TransferData,
  // which should also cause events to be flushed, but the connection is still alive.
  connector_->TransferData(ctx_.get());
  EXPECT_OK(source_->GetConnTracker(real_pid, real_fd));

  // Should not have transferred any data.
  tablets = http_table_->ConsumeRecords();
  ASSERT_TRUE(tablets.empty());

  // Events should have been flushed.
  ASSERT_OK_AND_ASSIGN(const ConnTracker* tracker, source_->GetConnTracker(real_pid, real_fd));
  EXPECT_TRUE((tracker->recv_data().Empty<http::stream_id_t, http::Message>()));
  EXPECT_TRUE((tracker->send_data().Empty<http::stream_id_t, http::Message>()));
}

TEST_F(SocketTraceConnectorTest, TrackedUPIDTransfersData) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_untracked_upid_threshold_seconds, 1);

  // By default, events come from a pid that is in the context.
  struct socket_control_event_t conn0 = event_gen_.InitConn();
  std::unique_ptr<SocketDataEvent> conn0_req_event = event_gen_.InitSendEvent<kProtocolHTTP>(kReq0);
  std::unique_ptr<SocketDataEvent> conn0_resp_event =
      event_gen_.InitRecvEvent<kProtocolHTTP>(kResp0);

  source_->AcceptControlEvent(conn0);
  source_->AcceptDataEvent(std::move(conn0_req_event));
  source_->AcceptDataEvent(std::move(conn0_resp_event));

  connector_->TransferData(ctx_.get());

  ASSERT_OK_AND_ASSIGN(const ConnTracker* tracker, source_->GetConnTracker(kPID, kFD));
  EXPECT_TRUE(tracker->is_tracked_upid());
  EXPECT_EQ(tracker->state(), ConnTracker::State::kTransferring);

  // Should have transferred the data.
  std::vector<TaggedRecordBatch> tablets;
  tablets = http_table_->ConsumeRecords();

  ASSERT_FALSE(tablets.empty());
  RecordBatch& record_batch = tablets[0].records;
  EXPECT_THAT(record_batch, RecordBatchSizeIs(1));
}

TEST_F(SocketTraceConnectorTest, UntrackedUPIDDoesNotTransferData) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_untracked_upid_threshold_seconds, 1);

  // Choose an event generator for a pid that is not in the context.
  const uint32_t kNonContextPID = 1;
  const uint32_t kNonContextFD = 37;
  testing::EventGenerator event_gen(&mock_clock_, kNonContextPID, kNonContextFD);

  // Simulated events.
  source_->AcceptControlEvent(event_gen.InitConn());
  source_->AcceptDataEvent(event_gen.InitSendEvent<kProtocolHTTP>(kReq0));
  source_->AcceptDataEvent(event_gen.InitRecvEvent<kProtocolHTTP>(kResp0));

  connector_->TransferData(ctx_.get());

  ASSERT_OK_AND_ASSIGN(const ConnTracker* tracker,
                       source_->GetConnTracker(kNonContextPID, kNonContextFD));
  EXPECT_FALSE(tracker->is_tracked_upid());
  EXPECT_EQ(tracker->state(), ConnTracker::State::kTransferring);

  // Record should be transferred.
  // TODO(oazizi): Change behavior that the tracker stays in the collecting state, and doesn't
  // transfer data.
  {
    std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();

    ASSERT_FALSE(tablets.empty());
    RecordBatch& record_batch = tablets[0].records;
    EXPECT_THAT(record_batch, RecordBatchSizeIs(1));
  }

  // After some more time, the tracker should be disabled.
  mock_clock_.advance(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::seconds(2)).count());

  source_->AcceptDataEvent(event_gen.InitSendEvent<kProtocolHTTP>(kReq0));
  source_->AcceptDataEvent(event_gen.InitRecvEvent<kProtocolHTTP>(kResp0));

  connector_->TransferData(ctx_.get());

  EXPECT_FALSE(tracker->is_tracked_upid());
  EXPECT_EQ(tracker->state(), ConnTracker::State::kDisabled);

  // Should not transfer any data anymore.
  ASSERT_TRUE(http_table_->ConsumeRecords().empty());
}

constexpr std::string_view kTestProcPath = "src/common/system/testdata/proc";

TEST_F(SocketTraceConnectorTest, UProbeTargetsAreContextUPIDsWhenHostProcessesAreOff) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_deploy_uprobes_on_host_processes, false);
  PX_SET_FOR_SCOPE(FLAGS_proc_path, ::px::testing::BazelRunfilePath(kTestProcPath).string());

  EXPECT_THAT(source_->UProbeTargetUPIDs(ctx_.get()),
              UnorderedElementsAre(md::UPID(kASID, kPID, kPIDStartTimeTicks)));
}

TEST_F(SocketTraceConnectorTest, UProbeTargetsIncludeHostProcessesByDefault) {
  PX_SET_FOR_SCOPE(FLAGS_proc_path, ::px::testing::BazelRunfilePath(kTestProcPath).string());

  EXPECT_THAT(source_->UProbeTargetUPIDs(ctx_.get()),
              UnorderedElementsAre(md::UPID(kASID, kPID, kPIDStartTimeTicks),
                                   md::UPID(kASID, 123, 14329), md::UPID(kASID, 1, 13),
                                   md::UPID(kASID, 456, 17594622), md::UPID(kASID, 789, 46120203)));
}

TEST_F(SocketTraceConnectorTest, HostUProbeTargetsRefreshPeriodically) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_deploy_uprobes_on_host_processes, true);
  PX_SET_FOR_SCOPE(FLAGS_proc_path, ::px::testing::BazelRunfilePath(kTestProcPath).string());
  EXPECT_EQ(source_->UProbeTargetUPIDs(ctx_.get()).size(), 5);

  ::px::testing::TempDir empty_proc;
  FLAGS_proc_path = empty_proc.path().string();

  mock_clock_.advance(std::chrono::nanoseconds(std::chrono::seconds(5)).count());
  EXPECT_EQ(source_->UProbeTargetUPIDs(ctx_.get()).size(), 5);

  mock_clock_.advance(std::chrono::nanoseconds(std::chrono::seconds(10)).count());
  EXPECT_THAT(source_->UProbeTargetUPIDs(ctx_.get()),
              UnorderedElementsAre(md::UPID(kASID, kPID, kPIDStartTimeTicks)));
}

TEST_F(SocketTraceConnectorTest, MySQLServerSplitHeaderInference) {
  using std::string_view_literals::operator""sv;
  constexpr std::string_view kReqHeader = "\x0b\x00\x00\x00"sv;
  constexpr std::string_view kReq1Body = "\x03SET @x = 1"sv;
  constexpr std::string_view kReq2Body = "\x03SET @x = 2"sv;
  constexpr std::string_view kOKResp = "\x07\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00"sv;
  static_assert(kReqHeader.size() == 4);
  static_assert(kReq1Body.size() == 0x0b);
  static_assert(kReq2Body.size() == 0x0b);

  source_->AcceptControlEvent(event_gen_.InitConn(kRoleServer));

  // Packet 1: 4-byte header read advances stream pos to 4 before protocol inference, then the body
  // read infers MySQL with prepend_length_header=true.
  auto unsubmitted_hdr = event_gen_.InitRecvEvent<kProtocolUnknown, kRoleServer>(kReqHeader);
  PX_UNUSED(unsubmitted_hdr);
  auto req1_body = event_gen_.InitRecvEvent<kProtocolMySQL, kRoleServer>(kReq1Body);
  auto req1_raw = std::make_unique<socket_data_event_t>();
  req1_raw->attr = req1_body->attr;
  req1_raw->attr.prepend_length_header = true;
  memcpy(&req1_raw->attr.length_header, kReqHeader.data(), kReqHeader.size());
  memcpy(req1_raw->msg, kReq1Body.data(), kReq1Body.size());
  source_->HandleDataEvent(req1_raw.get(), sizeof(req1_raw->attr) + kReq1Body.size());
  source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolMySQL, kRoleServer>(kOKResp));

  // Packet 2: protocol is already kProtocolMySQL, so both split reads arrive as normal events.
  source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolMySQL, kRoleServer>(kReqHeader));
  source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolMySQL, kRoleServer>(kReq2Body));
  source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolMySQL, kRoleServer>(kOKResp));

  source_->AcceptControlEvent(event_gen_.InitClose());
  connector_->TransferData(ctx_.get());

  DataTable* mysql_table = data_tables_[SocketTraceConnector::kMySQLTableNum];
  std::vector<TaggedRecordBatch> tablets = mysql_table->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);

  ASSERT_THAT(records, RecordBatchSizeIs(2));
  EXPECT_THAT(ToStringVector(records[kMySQLReqBodyIdx]), ElementsAre("SET @x = 1", "SET @x = 2"));
  EXPECT_THAT(ToIntVector<types::Int64Value>(records[kMySQLTable.ColIndex("trace_role")]),
              ElementsAre(kRoleServer, kRoleServer));
}

TEST_F(SocketTraceConnectorTest, ResizePerfBufferSpecsProportionalScaling) {
  using bpf_tools::PerfBufferSizeCategory;
  using bpf_tools::PerfBufferSpec;

  constexpr size_t k12CPUs = 12;
  constexpr size_t kMaxTotalDataBytes = 256ULL * 1024 * 1024;
  constexpr int k9MiB = 9 * 1024 * 1024;

  const std::map<PerfBufferSizeCategory, size_t> category_maximums = {
      {PerfBufferSizeCategory::kData, kMaxTotalDataBytes},
      {PerfBufferSizeCategory::kControl, 16ULL * 1024 * 1024},
  };

  // With 5 kData buffers at 9 MiB/CPU on 12 CPUs, raw sum (45 MiB) exceeds max_per_cpu (~21.33 MiB)
  // so ResizePerfBufferSpecs scales each buffer proportionally while keeping total raw size <= max.
  {
    std::vector<PerfBufferSpec> specs(5);
    for (int i = 0; i < 5; ++i) {
      specs[i].name = absl::StrCat("data_", i);
      specs[i].size_bytes = k9MiB;
      specs[i].size_category = PerfBufferSizeCategory::kData;
    }

    SocketTraceConnectorFriend::ResizePerfBufferSpecs(&specs, category_maximums, k12CPUs);

    size_t raw_total = 0;
    for (const auto& spec : specs) {
      EXPECT_GT(spec.size_bytes, 4 * 1024 * 1024);
      EXPECT_LT(spec.size_bytes, k9MiB);
      raw_total += static_cast<size_t>(spec.size_bytes) * k12CPUs;
    }
    EXPECT_LE(raw_total, kMaxTotalDataBytes);
  }

  // With 2 kData buffers at 9 MiB/CPU on 12 CPUs, raw sum (18 MiB) <= max_per_cpu (~21.33 MiB), so
  // each buffer keeps its full unscaled target size.
  {
    std::vector<PerfBufferSpec> specs(2);
    for (int i = 0; i < 2; ++i) {
      specs[i].name = absl::StrCat("data_", i);
      specs[i].size_bytes = k9MiB;
      specs[i].size_category = PerfBufferSizeCategory::kData;
    }

    SocketTraceConnectorFriend::ResizePerfBufferSpecs(&specs, category_maximums, k12CPUs);

    for (const auto& spec : specs) {
      EXPECT_EQ(spec.size_bytes, k9MiB);
    }
  }

  // Verify positive size_bytes floor even when max_total < ncpus.
  {
    std::vector<PerfBufferSpec> specs = {
        {"ctrl_0", nullptr, nullptr, nullptr, 0, PerfBufferSizeCategory::kControl},
        {"ctrl_1", nullptr, nullptr, nullptr, 64 * 1024, PerfBufferSizeCategory::kControl},
    };
    const std::map<PerfBufferSizeCategory, size_t> tiny_maximums = {
        {PerfBufferSizeCategory::kControl, 1},
    };

    SocketTraceConnectorFriend::ResizePerfBufferSpecs(&specs, tiny_maximums, k12CPUs);

    for (const auto& spec : specs) {
      EXPECT_GE(spec.size_bytes, 1);
    }
  }
}

TEST_F(SocketTraceConnectorTest, DefaultPerfBufferSizesAcrossCPUs) {
  constexpr size_t kPageSize = 4096;
  auto allocated_bytes_per_cpu = [](int size_bytes) -> size_t {
    const size_t pages =
        IntRoundUpToPow2(IntRoundUpDivide(static_cast<size_t>(size_bytes), kPageSize));
    return pages * kPageSize;
  };
  auto find_spec = [](const std::vector<bpf_tools::PerfBufferSpec>& specs,
                      std::string_view name) -> const bpf_tools::PerfBufferSpec* {
    for (const auto& spec : specs) {
      if (spec.name == name) {
        return &spec;
      }
    }
    return nullptr;
  };

  struct ExpectedCase {
    size_t ncpus;
    size_t expected_control_bytes;
    size_t expected_data_bytes;
  };
  const std::vector<ExpectedCase> kCases = {
      {2, 1024 * 1024, 32 * 1024 * 1024}, {8, 1024 * 1024, 16 * 1024 * 1024},
      {16, 512 * 1024, 8 * 1024 * 1024},  {32, 256 * 1024, 4 * 1024 * 1024},
      {64, 128 * 1024, 2 * 1024 * 1024},
  };

  PX_SET_FOR_SCOPE(FLAGS_stirling_enable_grpc_c_tracing, false);
  PX_SET_FOR_SCOPE(FLAGS_stirling_rescan_for_dlopen, false);

  for (const auto& tc : kCases) {
    const auto specs = source_->InitPerfBufferSpecs(tc.ncpus);
    const auto* ctrl = find_spec(specs, "socket_control_events");
    const auto* stats = find_spec(specs, "conn_stats_events");
    const auto* data = find_spec(specs, "socket_data_events");
    const auto* go_grpc = find_spec(specs, "go_grpc_events");
    ASSERT_NE(ctrl, nullptr);
    ASSERT_NE(stats, nullptr);
    ASSERT_NE(data, nullptr);
    ASSERT_NE(go_grpc, nullptr);

    EXPECT_EQ(allocated_bytes_per_cpu(ctrl->size_bytes), tc.expected_control_bytes)
        << "ncpus=" << tc.ncpus;
    EXPECT_EQ(allocated_bytes_per_cpu(stats->size_bytes), tc.expected_control_bytes)
        << "ncpus=" << tc.ncpus;
    EXPECT_EQ(allocated_bytes_per_cpu(data->size_bytes), tc.expected_data_bytes)
        << "ncpus=" << tc.ncpus;
    EXPECT_EQ(allocated_bytes_per_cpu(go_grpc->size_bytes), tc.expected_data_bytes)
        << "ncpus=" << tc.ncpus;
  }

  // With gRPC-C tracing enabled at 2 CPUs, active data buffers retain their full 32 MiB/CPU size.
  {
    PX_SET_FOR_SCOPE(FLAGS_stirling_enable_grpc_c_tracing, true);
    const auto specs = source_->InitPerfBufferSpecs(/*ncpus*/ 2);
    const auto* data = find_spec(specs, "socket_data_events");
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(allocated_bytes_per_cpu(data->size_bytes), 32ULL * 1024 * 1024);
  }
}

TEST_F(SocketTraceConnectorTest, InitSpecsGateDisabledGrpcCAndMMap) {
  auto spec_names = [](const std::vector<bpf_tools::PerfBufferSpec>& specs) {
    std::vector<std::string> names;
    names.reserve(specs.size());
    for (const auto& spec : specs) {
      names.push_back(spec.name);
    }
    return names;
  };
  auto has_mmap_kprobe = [](const std::vector<bpf_tools::KProbeSpec>& kprobes) {
    return std::any_of(kprobes.begin(), kprobes.end(), [](const bpf_tools::KProbeSpec& kp) {
      return kp.probe_fn == "syscall__probe_entry_mmap";
    });
  };

  {
    PX_SET_FOR_SCOPE(FLAGS_stirling_enable_grpc_c_tracing, false);
    PX_SET_FOR_SCOPE(FLAGS_stirling_rescan_for_dlopen, false);

    EXPECT_THAT(spec_names(source_->InitPerfBufferSpecs()),
                ::testing::ElementsAre("socket_data_events", "socket_control_events",
                                       "conn_stats_events", "go_grpc_events"));
    EXPECT_FALSE(has_mmap_kprobe(SocketTraceConnectorFriend::InitKProbeSpecs()));
  }

  {
    PX_SET_FOR_SCOPE(FLAGS_stirling_enable_grpc_c_tracing, true);
    PX_SET_FOR_SCOPE(FLAGS_stirling_rescan_for_dlopen, false);

    EXPECT_THAT(spec_names(source_->InitPerfBufferSpecs()),
                ::testing::ElementsAre("socket_data_events", "socket_control_events",
                                       "conn_stats_events", "go_grpc_events", "grpc_c_events",
                                       "grpc_c_header_events", "grpc_c_close_events"));
    EXPECT_FALSE(has_mmap_kprobe(SocketTraceConnectorFriend::InitKProbeSpecs()));
  }

  {
    PX_SET_FOR_SCOPE(FLAGS_stirling_enable_grpc_c_tracing, false);
    PX_SET_FOR_SCOPE(FLAGS_stirling_rescan_for_dlopen, true);

    EXPECT_THAT(spec_names(source_->InitPerfBufferSpecs()),
                ::testing::ElementsAre("socket_data_events", "socket_control_events",
                                       "conn_stats_events", "mmap_events", "go_grpc_events"));
    EXPECT_TRUE(has_mmap_kprobe(SocketTraceConnectorFriend::InitKProbeSpecs()));
  }
}

TEST_F(SocketTraceConnectorTest, ControlPlaneAndNodeClientRowsAndTraceRoleDistinction) {
  class ControlPlaneTestContext : public StandaloneContext {
   public:
    ControlPlaneTestContext(absl::flat_hash_set<md::UPID> upids,
                            std::vector<CIDRBlock> cluster_cidrs,
                            std::vector<CIDRBlock> control_plane_cidrs)
        : StandaloneContext(std::move(upids)),
          cluster_cidrs_(std::move(cluster_cidrs)),
          control_plane_cidrs_(std::move(control_plane_cidrs)) {}

    std::vector<CIDRBlock> GetClusterCIDRs() override { return cluster_cidrs_; }
    std::vector<CIDRBlock> GetControlPlaneCIDRs() override { return control_plane_cidrs_; }

   private:
    std::vector<CIDRBlock> cluster_cidrs_;
    std::vector<CIDRBlock> control_plane_cidrs_;
  };

  CIDRBlock pod_cidr;
  CIDRBlock service_cidr;
  CIDRBlock cp_svc_cidr;
  CIDRBlock cp_ep_cidr;
  ASSERT_OK(ParseCIDRBlock("10.42.0.0/16", &pod_cidr));
  ASSERT_OK(ParseCIDRBlock("10.43.0.0/16", &service_cidr));
  ASSERT_OK(ParseCIDRBlock("10.43.0.1/32", &cp_svc_cidr));
  ASSERT_OK(ParseCIDRBlock("172.16.0.10/32", &cp_ep_cidr));

  absl::flat_hash_set<md::UPID> upids = {md::UPID(kASID, kPID, kPIDStartTimeTicks)};
  ControlPlaneTestContext cp_ctx(upids, {pod_cidr, service_cidr}, {cp_svc_cidr, cp_ep_cidr});

  constexpr std::string_view kResp =
      "HTTP/1.1 200 OK\r\n"
      "Content-Length: 2\r\n"
      "\r\n"
      "ok";

  auto emit_http_exchange = [&](endpoint_role_t role, std::string_view ip, uint16_t port,
                                std::string_view path) {
    struct socket_control_event_t conn = event_gen_.InitConn(role);
    testing::SetIPv4RemoteAddr(&conn, ip, port);
    source_->AcceptControlEvent(conn);
    std::string req = absl::StrCat("GET ", path, " HTTP/1.1\r\nHost: ", ip, "\r\n\r\n");
    if (role == kRoleClient) {
      source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolHTTP, kRoleClient>(req));
      source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP, kRoleClient>(kResp));
    } else {
      source_->AcceptDataEvent(event_gen_.InitRecvEvent<kProtocolHTTP, kRoleServer>(req));
      source_->AcceptDataEvent(event_gen_.InitSendEvent<kProtocolHTTP, kRoleServer>(kResp));
    }
    source_->AcceptControlEvent(event_gen_.InitClose());
  };

  emit_http_exchange(kRoleClient, "10.43.0.1", 443, "/api/v1/svc");
  emit_http_exchange(kRoleClient, "172.16.0.2", 10250, "/metrics");
  emit_http_exchange(kRoleClient, "172.16.0.2", 6443, "/api/v1/node");
  emit_http_exchange(kRoleServer, "10.42.1.5", 6443, "/api/v1/server");

  connector_->TransferData(&cp_ctx);

  std::vector<TaggedRecordBatch> tablets = http_table_->ConsumeRecords();
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(RecordBatch & records, tablets);
  ASSERT_THAT(records, RecordBatchSizeIs(4));

  auto paths = ToStringVector(records[kHTTPReqPathIdx]);
  auto roles = ToIntVector<types::Int64Value>(records[kHTTPTable.ColIndex("trace_role")]);
  ASSERT_EQ(paths.size(), roles.size());

  absl::flat_hash_map<std::string, int64_t> role_by_path;
  for (size_t i = 0; i < paths.size(); ++i) {
    role_by_path[paths[i]] = roles[i];
  }
  EXPECT_EQ(role_by_path["/api/v1/svc"], kRoleClient);
  EXPECT_EQ(role_by_path["/metrics"], kRoleClient);
  EXPECT_EQ(role_by_path["/api/v1/node"], kRoleClient);
  EXPECT_EQ(role_by_path["/api/v1/server"], kRoleServer);
}

namespace {

std::optional<double> FindGaugeValue(const std::string& metric_name) {
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name == metric_name && !family.metric.empty()) {
      return family.metric.front().gauge.value;
    }
  }
  return std::nullopt;
}

class FakeStepDownBCCWrapper : public bpf_tools::ReplayingBCCWrapperImpl {
 public:
  Status InitBPFProgram(std::string_view /*bpf_program*/, std::vector<std::string> cflags = {},
                        bool /*requires_linux_headers*/ = true,
                        bool /*always_infer_task_struct_offsets*/ = false) override {
    init_cflags.push_back(std::move(cflags));
    return Status::OK();
  }

  Status AttachKProbes(const ArrayView<bpf_tools::KProbeSpec>& /*probes*/) override {
    ++attach_attempts;
    if (attach_attempts == 1 && fail_first_attach) {
      return error::Internal("E2BIG: BPF program is too large");
    }
    return Status::OK();
  }

  void Reset() override { ++reset_count; }

  bool fail_first_attach = true;
  int attach_attempts = 0;
  int reset_count = 0;
  std::vector<std::vector<std::string>> init_cflags;
};

}  // namespace

TEST(SocketTraceBPFLoopLimitTest, SelectBPFLoopLimitTiersAcrossKernels) {
  EXPECT_THAT(SocketTraceConnectorFriend::SelectBPFLoopLimitTiers({4, 19, 0}, true, true, 34, 4),
              ElementsAre(BPFLoopLimitTier{34, 4}));
  EXPECT_THAT(
      SocketTraceConnectorFriend::SelectBPFLoopLimitTiers({5, 15, 165}, true, true, 34, 4),
      ElementsAre(BPFLoopLimitTier{882, 84}, BPFLoopLimitTier{100, 10}, BPFLoopLimitTier{41, 12}));
  EXPECT_THAT(
      SocketTraceConnectorFriend::SelectBPFLoopLimitTiers({6, 8, 12}, true, true, 34, 4),
      ElementsAre(BPFLoopLimitTier{882, 84}, BPFLoopLimitTier{100, 10}, BPFLoopLimitTier{41, 12}));
  EXPECT_THAT(SocketTraceConnectorFriend::SelectBPFLoopLimitTiers({6, 12, 121}, true, true, 34, 4),
              ElementsAre(BPFLoopLimitTier{100, 10}, BPFLoopLimitTier{41, 12}));
  EXPECT_THAT(SocketTraceConnectorFriend::SelectBPFLoopLimitTiers({6, 18, 67}, true, true, 34, 4),
              ElementsAre(BPFLoopLimitTier{41, 12}));
  EXPECT_THAT(SocketTraceConnectorFriend::SelectBPFLoopLimitTiers({7, 0, 0}, true, true, 34, 4),
              ElementsAre(BPFLoopLimitTier{41, 12}));

  // Explicit non-default flags must never be overridden.
  EXPECT_THAT(SocketTraceConnectorFriend::SelectBPFLoopLimitTiers({6, 12, 121}, false, true, 64, 4),
              ElementsAre(BPFLoopLimitTier{64, 4}));
  EXPECT_THAT(SocketTraceConnectorFriend::SelectBPFLoopLimitTiers({6, 18, 67}, true, false, 34, 8),
              ElementsAre(BPFLoopLimitTier{34, 8}));
  EXPECT_THAT(
      SocketTraceConnectorFriend::SelectBPFLoopLimitTiers({5, 15, 165}, false, false, 50, 6),
      ElementsAre(BPFLoopLimitTier{50, 6}));
}

TEST(SocketTraceBPFLoopLimitTest, RecordBPFLoopLimitStatusDirectAndStepDown) {
  auto* monitor = StirlingMonitor::GetInstance();
  monitor->ConsumeSourceStatusRecords();

  // Direct 6.18 and 7.0 tier selection (< 882 on kernel >= 5.1) emits INFO OK record.
  for (const system::KernelVersion kernel :
       {system::KernelVersion{6, 18, 67}, system::KernelVersion{7, 0, 0}}) {
    const auto tiers =
        SocketTraceConnectorFriend::SelectBPFLoopLimitTiers(kernel, true, true, 34, 4);
    ASSERT_THAT(tiers, ElementsAre(BPFLoopLimitTier{41, 12}));
    SocketTraceConnectorFriend::RecordBPFLoopLimitStatus(kernel, tiers, 0, true, true);
    const auto records = monitor->ConsumeSourceStatusRecords();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].source_connector, SocketTraceConnector::kName);
    EXPECT_EQ(records[0].status, statuspb::Code::OK);
    EXPECT_TRUE(absl::StartsWith(records[0].context, "INFO: "));
    EXPECT_TRUE(absl::StrContains(
        records[0].context,
        absl::Substitute("BPF loop/chunk limits configured to 41/12 on kernel $0 (max 882/84)",
                         kernel.ToString())));
  }

  // Legacy < 5.1 and 882/84 direct selection do not emit informational records.
  SocketTraceConnectorFriend::RecordBPFLoopLimitStatus({4, 19, 0}, {{34, 4}}, 0, true, true);
  SocketTraceConnectorFriend::RecordBPFLoopLimitStatus(
      {5, 15, 165}, {{882, 84}, {100, 10}, {41, 12}}, 0, true, true);
  EXPECT_TRUE(monitor->ConsumeSourceStatusRecords().empty());

  // Step-down emits INFO OK record.
  const system::KernelVersion step_kernel{6, 12, 121};
  const auto step_tiers =
      SocketTraceConnectorFriend::SelectBPFLoopLimitTiers(step_kernel, true, true, 34, 4);
  SocketTraceConnectorFriend::RecordBPFLoopLimitStatus(step_kernel, step_tiers, 1, true, true);
  const auto step_records = monitor->ConsumeSourceStatusRecords();
  ASSERT_EQ(step_records.size(), 1U);
  EXPECT_EQ(step_records[0].source_connector, SocketTraceConnector::kName);
  EXPECT_EQ(step_records[0].status, statuspb::Code::OK);
  EXPECT_TRUE(absl::StartsWith(step_records[0].context, "INFO: "));
  EXPECT_TRUE(absl::StrContains(
      step_records[0].context,
      absl::Substitute("BPF loop/chunk limits stepped down from 100/10 to 41/12 on kernel $0",
                       step_kernel.ToString())));
}

TEST_F(SocketTraceConnectorTest, InitBPFStepsDownOnAttachFailure) {
  TestOnlyResetMetricsRegistry();
  // Drain any stale monitor records before testing step-down reporting.
  StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords();

  const auto kernel = system::GetCachedKernelVersion();
  const auto expected_tiers = SocketTraceConnectorFriend::SelectBPFLoopLimitTiers(
      kernel, /*loop_limit_is_default=*/true, /*chunk_limit_is_default=*/true, 34, 4);
  if (expected_tiers.size() < 2) {
    GTEST_SKIP() << "Kernel " << kernel.ToString() << " has a single BPF loop-limit tier";
  }

  auto fake_bcc = std::make_unique<FakeStepDownBCCWrapper>();
  auto* fake_ptr = fake_bcc.get();
  source_->SetBCC(std::move(fake_bcc));

  ASSERT_OK(source_->InitBPF());

  EXPECT_EQ(fake_ptr->reset_count, 1);
  EXPECT_EQ(fake_ptr->attach_attempts, 2);
  ASSERT_EQ(fake_ptr->init_cflags.size(), 2U);
  EXPECT_THAT(fake_ptr->init_cflags[0],
              ::testing::Contains(absl::StrCat("-DBPF_LOOP_LIMIT=", expected_tiers[0].loop_limit)));
  EXPECT_THAT(fake_ptr->init_cflags[0], ::testing::Contains(absl::StrCat(
                                            "-DBPF_CHUNK_LIMIT=", expected_tiers[0].chunk_limit)));
  EXPECT_THAT(fake_ptr->init_cflags[1],
              ::testing::Contains(absl::StrCat("-DBPF_LOOP_LIMIT=", expected_tiers[1].loop_limit)));
  EXPECT_THAT(fake_ptr->init_cflags[1], ::testing::Contains(absl::StrCat(
                                            "-DBPF_CHUNK_LIMIT=", expected_tiers[1].chunk_limit)));

  EXPECT_EQ(FindGaugeValue("stirling_socket_tracer_bpf_loop_limit"),
            static_cast<double>(expected_tiers[1].loop_limit));
  EXPECT_EQ(FindGaugeValue("stirling_socket_tracer_bpf_chunk_limit"),
            static_cast<double>(expected_tiers[1].chunk_limit));

  const auto records = StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords();
  EXPECT_TRUE(std::any_of(records.begin(), records.end(), [&](const SourceStatusRecord& r) {
    return r.source_connector == SocketTraceConnector::kName && r.status == statuspb::Code::OK &&
           absl::StartsWith(r.context, "INFO: ") &&
           absl::StrContains(
               r.context,
               absl::Substitute(
                   "BPF loop/chunk limits stepped down from $0/$1 to $2/$3 on kernel $4",
                   expected_tiers[0].loop_limit, expected_tiers[0].chunk_limit,
                   expected_tiers[1].loop_limit, expected_tiers[1].chunk_limit, kernel.ToString()));
  }));
}

}  // namespace stirling
}  // namespace px
