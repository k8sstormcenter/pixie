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

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/decoder.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_reader.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

// Kubernetes sends the bytes of a SPDY/3.1 connection in the binary messages of a connection
// whose subprotocol begins with this (WebsocketsSPDYTunnelingPrefix of
// k8s.io/apimachinery/pkg/util/portforward), as it does for the streams of a port forward.
constexpr std::string_view kSpdyTunnelPrefix = "SPDY/3.1+";

// Decodes the SPDY/3.1 connection that the binary messages of a connection carry. A stream that
// is opened becomes a record with the headers of the stream, which say what the stream is for.
// What the two sides send on a stream becomes one record for every exchange: what the client
// sent, and what the server sent after that, until the client sends again.
class SpdyDecoder : public Decoder {
 public:
  void Decode(std::vector<Message> messages, std::vector<Record>* records) override;
  void Finish(std::vector<Record>* records) override;

 private:
  // What the sides of a stream sent since the last record of the stream.
  struct Exchange {
    // When the exchange began, when its last bytes arrived, and which side began.
    uint64_t timestamp_ns = 0;
    uint64_t end_timestamp_ns = 0;
    message_type_t first = message_type_t::kUnknown;
    // The data frames of the side that began.
    size_t frames = 0;
    // What the client and the server sent: its beginning, and its size.
    std::string sent;
    size_t sent_size = 0;
    std::string received;
    size_t received_size = 0;
  };

  struct Stream {
    // Whether a side sends no more.
    bool client_done = false;
    bool server_done = false;
    Exchange exchange;
  };

  void Handle(const Message& msg, const SpdyEvent& event, std::vector<Record>* records);
  // The stream with the given id. A stream is not known if it was opened before the first
  // message, or among bytes that were lost.
  Stream* GetStream(uint32_t id, std::vector<Record>* records);
  void AddData(const Message& msg, const SpdyEvent& event, Stream* stream,
               std::vector<Record>* records);
  // Turns the exchange of a stream into a record, if there is one.
  void Flush(Stream* stream, std::vector<Record>* records);
  void FlushAll(std::vector<Record>* records);
  // Forgets a stream, after its exchange became a record.
  void End(uint32_t id, std::vector<Record>* records);
  // Turns the exchanges into records that began long before the given time.
  void FlushOld(uint64_t now_ns, std::vector<Record>* records);

  SpdyReader client_;
  SpdyReader server_;
  // The streams that are open, by their ids.
  std::map<uint32_t, Stream> streams_;
  // The size of what the exchanges of the streams hold.
  size_t kept_bytes_ = 0;
  uint64_t last_flush_ns_ = 0;
};

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
