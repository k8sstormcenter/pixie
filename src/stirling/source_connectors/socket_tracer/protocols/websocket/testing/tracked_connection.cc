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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/tracked_connection.h"

#include <sys/socket.h>

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/strings/str_cat.h>

#include "src/stirling/source_connectors/socket_tracer/protocols/http/types.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr int32_t kFD = 3;
constexpr uint32_t kPID = 12345;

// What the flags of the connector are by default (see socket_trace_connector.cc).
constexpr size_t kFrameSizeLimitBytes = 1024 * 1024;
constexpr size_t kBufferSizeLimitBytes = 1024 * 1024;
constexpr std::chrono::seconds kFrameExpiry{60};
constexpr std::chrono::seconds kBufferExpiry{10};

conn_id_t ConnID() {
  conn_id_t conn_id{};
  conn_id.upid.pid = kPID;
  conn_id.fd = kFD;
  conn_id.tsid = 1;
  return conn_id;
}

socket_control_event_t ControlEvent(control_event_type_t type, uint64_t timestamp_ns) {
  socket_control_event_t event{};
  event.type = type;
  event.timestamp_ns = timestamp_ns;
  event.conn_id = ConnID();
  return event;
}

void Append(std::vector<Record> more, std::vector<Record>* records) {
  for (Record& record : more) {
    records->push_back(std::move(record));
  }
}

}  // namespace

std::string UpgradeRequest(const Connection& conn) {
  std::string request = absl::StrCat("GET ", conn.path, " HTTP/1.1\r\n",
                                     "Host: example.com\r\n"
                                     "Connection: Upgrade\r\n"
                                     "Upgrade: websocket\r\n"
                                     "Sec-WebSocket-Version: 13\r\n"
                                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n");
  if (!conn.subprotocol.empty()) {
    absl::StrAppend(&request, "Sec-WebSocket-Protocol: ", conn.subprotocol, "\r\n");
  }
  if (!conn.extensions.empty()) {
    absl::StrAppend(&request, "Sec-WebSocket-Extensions: permessage-deflate\r\n");
  }
  return request + "\r\n";
}

std::string UpgradeResponse(const Connection& conn) {
  std::string response =
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n";
  if (!conn.subprotocol.empty()) {
    absl::StrAppend(&response, "Sec-WebSocket-Protocol: ", conn.subprotocol, "\r\n");
  }
  if (!conn.extensions.empty()) {
    absl::StrAppend(&response, "Sec-WebSocket-Extensions: ", conn.extensions, "\r\n");
  }
  return response + "\r\n";
}

std::vector<Chunk> WithHandshake(const Connection& conn, const std::vector<Chunk>& chunks) {
  Chunk request;
  request.type = message_type_t::kRequest;
  request.timestamp_ns = 1;
  request.bytes = UpgradeRequest(conn);
  Chunk response;
  response.type = message_type_t::kResponse;
  response.timestamp_ns = 2;
  response.bytes = UpgradeResponse(conn);

  std::vector<Chunk> all = {request, response};
  for (Chunk chunk : chunks) {
    chunk.pos +=
        chunk.type == message_type_t::kRequest ? request.bytes.size() : response.bytes.size();
    all.push_back(std::move(chunk));
  }
  return all;
}

std::unique_ptr<SocketDataEvent> DataEvent(const Chunk& chunk, const conn_id_t& conn_id,
                                           endpoint_role_t role, uint64_t timestamp_ns) {
  auto event = std::make_unique<SocketDataEvent>();
  event->attr.timestamp_ns = timestamp_ns;
  // The probes go by the first bytes of the connection. They do not learn of its upgrade.
  event->attr.protocol = kProtocolHTTP;
  event->attr.role = role;
  event->attr.conn_id = conn_id;
  const bool sent = (chunk.type == message_type_t::kRequest) == (role == kRoleClient);
  event->attr.direction = sent ? kEgress : kIngress;
  event->attr.pos = chunk.pos;
  event->attr.msg_size = chunk.bytes.size();
  event->attr.msg_buf_size = chunk.bytes.size();
  event->msg = chunk.bytes;
  event->filler = chunk.filler;
  return event;
}

TrackedConnection::TrackedConnection(endpoint_role_t role) : role_(role) {
  tracker_.set_current_time(time_);
  socket_control_event_t open = ControlEvent(kConnOpen, EventTime(0));
  open.open.raddr.sa.sa_family = AF_INET;
  open.open.role = role;
  tracker_.AddControlEvent(open);
}

uint64_t TrackedConnection::EventTime(uint64_t sent_at) const {
  return std::chrono::nanoseconds(time_.time_since_epoch()).count() + sent_at;
}

void TrackedConnection::Add(const Chunk& chunk) {
  const uint64_t timestamp_ns = EventTime(chunk.timestamp_ns);
  sent_at_[timestamp_ns] = chunk.timestamp_ns;
  last_sent_at_ = std::max(last_sent_at_, chunk.timestamp_ns);
  // The stream copies the bytes.
  tracker_.AddDataEvent(DataEvent(chunk, ConnID(), role_, timestamp_ns));
}

template <typename TProtocolTraits>
std::vector<typename TProtocolTraits::record_type> TrackedConnection::Transfer() {
  tracker_.InitFrames<typename TProtocolTraits::key_type, typename TProtocolTraits::frame_type>();
  std::vector<typename TProtocolTraits::record_type> records;
  if (!disabled()) {
    records = tracker_.ProcessToRecords<TProtocolTraits>();
  }
  tracker_.Cleanup<TProtocolTraits>(kFrameSizeLimitBytes, kBufferSizeLimitBytes,
                                    time_ - kFrameExpiry, time_ - kBufferExpiry);
  return records;
}

std::vector<Record> TrackedConnection::Iterate(std::chrono::milliseconds passed) {
  time_ += passed;
  tracker_.set_current_time(time_);

  std::vector<Record> records;
  if (tracker_.protocol() == kProtocolHTTP) {
    http_records_ += Transfer<http::ProtocolTraits>().size();
    tracker_.MaybeUpgradeToWebSocket();
  } else if (tracker_.protocol() == kProtocolWebSocket) {
    records = Transfer<ProtocolTraits>();
    for (Record& record : records) {
      record.msg.timestamp_ns = sent_at_.at(record.msg.timestamp_ns);
      record.msg.end_timestamp_ns = sent_at_.at(record.msg.end_timestamp_ns);
    }
  }
  tracker_.IterationPostTick();
  return records;
}

void TrackedConnection::AddClose(uint64_t timestamp_ns) {
  tracker_.AddControlEvent(ControlEvent(kConnClose, EventTime(timestamp_ns)));
}

std::vector<Record> TrackedConnection::Close() {
  AddClose(last_sent_at_ + 1);
  std::vector<Record> records;
  for (int64_t i = 0; i < ConnTracker::kDeathCountdownIters; ++i) {
    Append(Iterate(), &records);
  }
  return records;
}

std::vector<Record> TrackedConnection::Run(const std::vector<Chunk>& chunks, uint64_t times,
                                           Rng* rng) {
  std::vector<Record> records;
  for (const Chunk& chunk : chunks) {
    Add(chunk);
    if (rng->OneIn(times)) {
      Append(Iterate(), &records);
    }
  }
  // The connection can be closed before the tracer looks at it again, or at all.
  if (rng->OneIn(2)) {
    Append(Iterate(), &records);
  }
  Append(Close(), &records);
  return records;
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
