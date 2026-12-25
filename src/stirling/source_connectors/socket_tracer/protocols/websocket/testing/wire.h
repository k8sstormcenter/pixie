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

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "src/common/base/base.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

struct z_stream_s;

// Writes the bytes of a WebSocket connection from RFC 6455 and RFC 7692, with nothing of the
// code that reads them. What the tracer makes of the bytes is compared to what was written.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// The opcodes (RFC 6455, section 5.2). They are numbers here, so that a frame can be written with
// an opcode that the RFC reserves.
constexpr uint8_t kOpContinuation = 0x0;
constexpr uint8_t kOpText = 0x1;
constexpr uint8_t kOpBinary = 0x2;
constexpr uint8_t kOpClose = 0x8;
constexpr uint8_t kOpPing = 0x9;
constexpr uint8_t kOpPong = 0xa;

// RSV1, RSV2 and RSV3, as the three bits of WireFrame::rsv.
constexpr uint8_t kRsv1 = 0x4;
constexpr uint8_t kRsv2 = 0x2;
constexpr uint8_t kRsv3 = 0x1;

constexpr size_t kMaskingKeySize = 4;

struct WireFrame {
  // How the length of the payload is written. The RFC asks for as few bytes as the length takes.
  enum class Length { kShortest, k16Bits, k64Bits };

  bool fin = true;
  uint8_t rsv = 0;
  uint8_t opcode = kOpText;
  // The key that the payload is masked with: four bytes, or none for a frame that is not masked.
  std::string masking_key;
  // The payload as it is before it is masked.
  std::string payload;
  Length length = Length::kShortest;
};

// The header of a frame whose payload has the given length, which need not be the length of the
// payload that the frame holds.
std::string EncodeHeader(const WireFrame& frame, uint64_t payload_length);

// The bytes of a frame.
std::string Encode(const WireFrame& frame);

// The payload, masked or unmasked with the key (RFC 6455, section 5.3).
std::string Mask(std::string_view payload, std::string_view masking_key);

// Deflates the messages of one side of a connection as permessage-deflate asks for (RFC 7692,
// section 7.2.1).
class Deflater : public NotCopyMoveable {
 public:
  struct Options {
    // What zlib is told: the level, the strategy, and the size of the window as a power of two,
    // from 9 to 15.
    int level = -1;
    int strategy = 0;
    int window_bits = 15;
    // Whether a message can refer to the messages before it.
    bool context_takeover = true;
    // Whether the last block of each message is marked as the last one of a stream (section
    // 7.2.3.4). No message then refers to the ones before it.
    bool final_blocks = false;
  };

  explicit Deflater(const Options& options);
  ~Deflater();

  // The payload of the message that is compressed from the given one.
  std::string Deflate(std::string_view plain);

 private:
  const Options options_;
  std::unique_ptr<z_stream_s> stream_;
};

// How a message is put into frames.
struct Shape {
  // Whether the message is compressed, which RSV1 of its first frame says.
  bool compressed = false;
  // The sizes of the payloads of the frames before the last one, which holds the rest. A message
  // without any is one frame.
  std::vector<size_t> frame_sizes;
};

// Where a frame is in the bytes of its message: where its header begins, where its payload
// begins, and where it ends.
struct FrameSpan {
  size_t begin = 0;
  size_t payload = 0;
  size_t end = 0;
};

// A message as it was sent.
struct Sent {
  message_type_t type = message_type_t::kRequest;
  uint8_t opcode = kOpText;
  // What the application sent.
  std::string payload;
  bool compressed = false;
  // The frames of the message, how many they are, and where they are.
  std::string wire;
  size_t frames = 0;
  std::vector<FrameSpan> frame_spans;
  // The size of the payloads of the frames together.
  size_t wire_payload_size = 0;
  // When the message was written.
  uint64_t timestamp_ns = 0;
};

// What the two sides agreed on when the connection was opened.
struct Connection {
  std::string path = "/";
  std::string subprotocol;
  // The Sec-WebSocket-Extensions header of the server.
  std::string extensions;
};

// How a side of the connection deflates, as far as the extensions say.
Deflater::Options DeflateOptions(const Connection& conn, message_type_t type);

// Writes the messages of one side of a connection. A client masks its frames (RFC 6455, section
// 5.1), and it is the client that sends the requests.
class Endpoint {
 public:
  Endpoint(message_type_t type, const Deflater::Options& deflate, uint64_t seed);

  Sent Message(uint8_t opcode, std::string_view payload, const Shape& shape = {});

 private:
  const message_type_t type_;
  Deflater deflater_;
  Rng rng_;
};

// The two sides of a connection, and what they sent, in the order in which they sent it.
class Session {
 public:
  explicit Session(const Connection& conn, uint64_t seed = 1);

  const Connection& conn() const { return conn_; }
  const std::vector<Sent>& sent() const { return sent_; }

  // Sends a message. It is the last of sent() after that.
  void Send(message_type_t type, uint8_t opcode, std::string_view payload, const Shape& shape = {});
  void Request(uint8_t opcode, std::string_view payload, const Shape& shape = {}) {
    Send(message_type_t::kRequest, opcode, payload, shape);
  }
  void Response(uint8_t opcode, std::string_view payload, const Shape& shape = {}) {
    Send(message_type_t::kResponse, opcode, payload, shape);
  }

  // Sends bytes that the session did not write, in the place of a message of the given side.
  void SendWire(message_type_t type, std::string_view wire);

 private:
  const Connection conn_;
  Endpoint client_;
  Endpoint server_;
  std::vector<Sent> sent_;
};

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
