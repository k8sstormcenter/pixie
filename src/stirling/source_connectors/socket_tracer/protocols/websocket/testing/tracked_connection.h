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

#pragma once

#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "src/common/base/base.h"
#include "src/stirling/source_connectors/socket_tracer/conn_tracker.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// The request that opens a connection, and the response that accepts it.
std::string UpgradeRequest(const Connection& conn);
std::string UpgradeResponse(const Connection& conn);

// The events of a connection from its first byte on: the ones of its messages, after one event for
// the request that opens it, and one for the response.
std::vector<Chunk> WithHandshake(const Connection& conn, const std::vector<Chunk>& chunks);

// The data event that the probes send for a chunk of a connection of which the traced process is
// the given side. The event refers to the bytes of the chunk.
std::unique_ptr<SocketDataEvent> DataEvent(const Chunk& chunk, const conn_id_t& conn_id,
                                           endpoint_role_t role, uint64_t timestamp_ns);

// The tracer as far as it deals with one connection: from the events of an HTTP connection, which
// becomes a WebSocket connection, to records. Time passes from one iteration to the next.
class TrackedConnection : public NotCopyMoveable {
 public:
  // The role is the one of the traced process: a client sends the requests.
  explicit TrackedConnection(endpoint_role_t role);

  void Add(const Chunk& chunk);

  // Lets the given time pass, and does what SocketTraceConnector does with a connection once in
  // an iteration.
  std::vector<Record> Iterate(std::chrono::milliseconds passed = std::chrono::milliseconds(1));

  // The connection is closed at the given time. Events from before that can still arrive.
  void AddClose(uint64_t timestamp_ns);

  // Closes the connection, and iterates as many times as the tracer still does after that.
  std::vector<Record> Close();

  // Gives the tracer the events with an iteration after an event once in the given number of
  // times, closes the connection, with an iteration before that or without one, and returns all
  // the records.
  std::vector<Record> Run(const std::vector<Chunk>& chunks, uint64_t times, Rng* rng);

  // How many HTTP requests were recorded.
  size_t http_records() const { return http_records_; }
  bool upgraded() const { return tracker_.protocol() == kProtocolWebSocket; }
  // Whether the tracer gave up on the connection.
  bool disabled() const { return tracker_.state() == ConnTracker::State::kDisabled; }
  // How many times a parser found bytes that are not a frame, since the upgrade if there was one.
  int invalid_frames() const {
    return tracker_.send_data().stat_invalid_frames() + tracker_.recv_data().stat_invalid_frames();
  }

 private:
  template <typename TProtocolTraits>
  std::vector<typename TProtocolTraits::record_type> Transfer();

  // When an event takes place on the clock of the tracer, which goes on from one iteration to the
  // next and drops what is old. The records have the time that the test gave the event.
  uint64_t EventTime(uint64_t sent_at) const;

  const endpoint_role_t role_;
  std::chrono::time_point<std::chrono::steady_clock> time_{std::chrono::hours(1)};
  // The times that the test gave the events, by the ones on the clock of the tracer.
  std::map<uint64_t, uint64_t> sent_at_;
  uint64_t last_sent_at_ = 0;
  size_t http_records_ = 0;
  ConnTracker tracker_;
};

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
