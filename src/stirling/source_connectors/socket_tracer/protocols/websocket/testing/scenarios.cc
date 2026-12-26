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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/scenarios.h"

#include <cctype>
#include <string_view>
#include <utility>

#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr message_type_t kSides[] = {message_type_t::kRequest, message_type_t::kResponse};

Scenario FromSession(std::string name, const Session& session) {
  Scenario scenario;
  scenario.name = std::move(name);
  scenario.conn = session.conn();
  scenario.writes = session.sent();
  scenario.messages = session.sent();
  return scenario;
}

Connection Deflate(std::string_view params = "") {
  Connection conn;
  conn.path = "/socket";
  conn.extensions = absl::Substitute("permessage-deflate$0", params);
  return conn;
}

Scenario Greetings() {
  Session session{Connection()};
  session.Request(kOpText, "Hello");
  session.Response(kOpText, "hi");
  session.Request(kOpBinary, std::string("\x00\x01\x02\xff", 4));
  session.Response(kOpBinary, std::string("\xfe\x00", 2));
  return FromSession("greetings", session);
}

Scenario EmptyMessages() {
  Session session{Connection()};
  session.Request(kOpText, "");
  session.Response(kOpBinary, "");
  session.Request(kOpPing, "");
  session.Response(kOpPong, "");
  session.Request(kOpText, "", Shape{false, {0, 0}});
  session.Response(kOpClose, "");
  session.Request(kOpClose, "");
  return FromSession("empty messages", session);
}

Scenario Fragments() {
  Session session{Connection()};
  session.Request(kOpText, "a message in several frames", Shape{false, {1, 2, 3, 4}});
  session.Response(kOpBinary, "frames without payload in between", Shape{false, {0, 5, 0, 0, 7}});
  session.Request(kOpBinary, "x", Shape{false, {1}});
  session.Response(kOpText, "the last frame is empty", Shape{false, {23}});
  return FromSession("fragments", session);
}

Scenario ControlFrames() {
  Session session{Connection()};
  session.Request(kOpPing, "are you there");
  session.Response(kOpPong, "are you there");
  session.Response(kOpPing, std::string(125, 'p'));
  session.Request(kOpPong, std::string(125, 'p'));
  session.Request(kOpClose, std::string("\x03\xe8", 2) + "done");
  session.Response(kOpClose, std::string("\x03\xe8", 2));
  return FromSession("control frames", session);
}

// A ping of the client between the frames of a message of the client, in one write. The ping
// is shown before the message, which ends after it.
Scenario ControlFrameInsideAMessage() {
  const std::string key("\x11\x22\x33\x44", 4);
  WireFrame first;
  first.fin = false;
  first.opcode = kOpText;
  first.masking_key = key;
  first.payload = "Hel";
  WireFrame ping;
  ping.opcode = kOpPing;
  ping.masking_key = key;
  ping.payload = "p";
  WireFrame last;
  last.opcode = kOpContinuation;
  last.masking_key = key;
  last.payload = "lo";

  Sent write;
  write.type = message_type_t::kRequest;
  write.wire = Encode(first) + Encode(ping) + Encode(last);
  write.timestamp_ns = 1000;

  Sent ping_message;
  ping_message.type = message_type_t::kRequest;
  ping_message.opcode = kOpPing;
  ping_message.payload = "p";
  ping_message.frames = 1;
  ping_message.timestamp_ns = 1000;
  Sent text_message;
  text_message.type = message_type_t::kRequest;
  text_message.opcode = kOpText;
  text_message.payload = "Hello";
  text_message.frames = 2;
  text_message.wire_payload_size = 5;
  text_message.timestamp_ns = 1000;

  Scenario scenario;
  scenario.name = "control frame inside a message";
  scenario.writes = {write};
  scenario.messages = {ping_message, text_message};
  return scenario;
}

Scenario LengthsOfEveryForm() {
  Session session{Connection()};
  Rng rng(7);
  for (const size_t size : {124, 125, 126, 127, 128, 255, 256}) {
    session.Request(kOpBinary, rng.Bytes(size));
    session.Response(kOpText, rng.Text(size));
  }
  return FromSession("lengths of every form", session);
}

// Lengths that are written in more bytes than they take, which RFC 6455 does not allow, and
// which a peer can send all the same.
Scenario LengthsInMoreBytesThanTheyTake() {
  Scenario scenario;
  scenario.name = "lengths in more bytes than they take";
  uint64_t timestamp_ns = 0;
  for (const WireFrame::Length length : {WireFrame::Length::k16Bits, WireFrame::Length::k64Bits}) {
    for (const message_type_t type : kSides) {
      WireFrame frame;
      frame.opcode = kOpBinary;
      frame.length = length;
      frame.payload = "short";
      if (type == message_type_t::kRequest) {
        frame.masking_key = std::string("\xa1\xb2\xc3\xd4", 4);
      }
      Sent sent;
      sent.type = type;
      sent.opcode = kOpBinary;
      sent.payload = frame.payload;
      sent.wire = Encode(frame);
      sent.frames = 1;
      sent.frame_spans = {FrameSpan{0, sent.wire.size() - frame.payload.size(), sent.wire.size()}};
      sent.wire_payload_size = frame.payload.size();
      sent.timestamp_ns = timestamp_ns += 1000;
      scenario.writes.push_back(sent);
    }
  }
  scenario.messages = scenario.writes;
  return scenario;
}

Scenario ManySmallMessages() {
  Session session{Connection()};
  Rng rng(11);
  for (int i = 0; i < 40; ++i) {
    const message_type_t type = rng.OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
    const uint8_t opcode = rng.OneIn(2) ? kOpText : kOpBinary;
    session.Send(type, opcode, rng.Text(rng.Below(4)));
  }
  return FromSession("many small messages", session);
}

// Payloads of zeros, and frames whose bytes are all zeros: bytes that were captured, however
// much they look like bytes that were not.
Scenario Zeros() {
  Session session{Connection()};
  session.Response(kOpBinary, std::string(40, '\0'));
  session.Response(kOpBinary, std::string(9, '\0'), Shape{false, {0, 0, 3, 0}});
  session.Request(kOpBinary, std::string(40, '\0'));
  session.Response(kOpBinary, "", Shape{false, {0, 0, 0}});
  session.Response(kOpText, "after the zeros");
  return FromSession("zeros", session);
}

// Payloads that are the bytes of frames.
Scenario FramesInPayloads() {
  Session inner{Connection()};
  inner.Request(kOpText, "inner request");
  inner.Response(kOpText, "inner response");
  inner.Response(kOpPing, "inner ping");

  Session session{Connection()};
  for (const Sent& sent : inner.sent()) {
    session.Request(kOpBinary, sent.wire);
    session.Response(kOpBinary, sent.wire, Shape{false, {1, 1}});
  }
  return FromSession("frames in payloads", session);
}

Scenario AroundThePayloadLimit() {
  Session session{Connection()};
  Rng rng(13);
  for (const size_t size : {1023, 1024, 1025, 2000}) {
    session.Request(kOpBinary, rng.Bytes(size));
    session.Response(kOpText, rng.Text(size), Shape{false, {500, 500}});
  }
  session.Request(kOpText, "after the long ones");
  return FromSession("around the payload limit", session);
}

// Frames that are longer than a data event can be.
Scenario LongFrames() {
  Session session{Connection()};
  Rng rng(17);
  session.Request(kOpBinary, rng.Bytes(70000));
  session.Response(kOpBinary, rng.Bytes(100000), Shape{false, {66000, 10}});
  session.Request(kOpText, "after the long frames");
  session.Response(kOpText, "and on the other side");
  return FromSession("long frames", session);
}

Scenario Compressed(std::string name, std::string_view params) {
  Session session{Deflate(params)};
  Rng rng(19);
  const std::string text = rng.Text(300);
  session.Request(kOpText, text, Shape{true, {}});
  session.Response(kOpText, text, Shape{true, {}});
  // The same text again: with a window that is kept, it is sent as a reference to the first one.
  session.Request(kOpText, text, Shape{true, {5, 1}});
  session.Response(kOpText, text, Shape{true, {1}});
  session.Request(kOpText, "not compressed in between");
  session.Response(kOpBinary, "", Shape{true, {}});
  session.Request(kOpBinary, rng.Bytes(64), Shape{true, {10, 10}});
  session.Response(kOpText, text + text, Shape{true, {3, 3, 3}});
  session.Request(kOpPing, "ping");
  session.Request(kOpText, text.substr(100), Shape{true, {}});
  return FromSession(std::move(name), session);
}

Scenario CompressedLong() {
  Session session{Deflate()};
  Rng rng(23);
  session.Request(kOpText, rng.Text(200000), Shape{true, {}});
  session.Response(kOpBinary, rng.Bytes(70000), Shape{true, {66000}});
  session.Request(kOpText, rng.Text(5000), Shape{true, {100}});
  session.Response(kOpText, "the end", Shape{true, {}});
  return FromSession("compressed and long", session);
}

// Messages of both sides, to be sent after the ones of the given scenario. A tracer that lost its
// place in a stream has enough frames then to find it again.
std::vector<Sent> MessagesAfter(const Scenario& scenario) {
  constexpr int kMessages = 8;
  Session session(scenario.conn, /*seed=*/71);
  for (int i = 0; i < kMessages; ++i) {
    for (const message_type_t type : {message_type_t::kRequest, message_type_t::kResponse}) {
      session.Send(type, kOpText, absl::StrCat("after the loss, ", i));
    }
  }
  const uint64_t last_timestamp_ns =
      scenario.writes.empty() ? 0 : scenario.writes.back().timestamp_ns;
  std::vector<Sent> messages = session.sent();
  for (Sent& message : messages) {
    message.timestamp_ns += last_timestamp_ns;
  }
  return messages;
}

}  // namespace

const std::vector<Scenario>& Scenarios() {
  static const std::vector<Scenario>* scenarios = new std::vector<Scenario>{
      Greetings(),
      EmptyMessages(),
      Fragments(),
      ControlFrames(),
      ControlFrameInsideAMessage(),
      LengthsOfEveryForm(),
      LengthsInMoreBytesThanTheyTake(),
      ManySmallMessages(),
      Zeros(),
      FramesInPayloads(),
      AroundThePayloadLimit(),
      LongFrames(),
      Compressed("compressed", ""),
      Compressed("compressed, client without takeover", "; client_no_context_takeover"),
      Compressed("compressed, server without takeover", "; server_no_context_takeover"),
      Compressed("compressed, neither with takeover",
                 "; client_no_context_takeover; server_no_context_takeover"),
      CompressedLong(),
  };
  return *scenarios;
}

Scenario WithMessagesAfter(Scenario scenario) {
  const std::vector<Sent> after = MessagesAfter(scenario);
  scenario.writes.insert(scenario.writes.end(), after.begin(), after.end());
  scenario.messages.insert(scenario.messages.end(), after.begin(), after.end());
  return scenario;
}

Scenario RandomScenario(uint64_t seed) {
  Rng rng(seed);
  Connection conn;
  conn.path = "/random";
  if (rng.OneIn(2)) {
    conn.extensions = "permessage-deflate";
    conn.extensions += rng.OneIn(3) ? "; server_no_context_takeover" : "";
    conn.extensions += rng.OneIn(3) ? "; client_no_context_takeover" : "";
  }
  Session session(conn, seed);
  const uint64_t messages = rng.Between(5, 25);
  for (uint64_t i = 0; i < messages; ++i) {
    const message_type_t type = rng.OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
    if (rng.OneIn(8)) {
      session.Send(type, rng.OneIn(2) ? kOpPing : kOpPong, rng.Bytes(rng.Below(126)));
      continue;
    }
    const size_t size = rng.OneIn(5) ? rng.Between(126, 3000) : rng.Below(200);
    const std::string payload = rng.OneIn(2) ? rng.Bytes(size) : rng.Text(size);
    Shape shape;
    shape.compressed = !conn.extensions.empty() && rng.OneIn(2);
    if (rng.OneIn(4)) {
      for (uint64_t frames = rng.Between(1, 5); frames > 0; --frames) {
        shape.frame_sizes.push_back(rng.Below(size / 4 + 1));
      }
    }
    session.Send(type, rng.OneIn(2) ? kOpText : kOpBinary, payload, shape);
  }

  Scenario scenario;
  scenario.name = absl::StrCat("random ", seed);
  scenario.conn = conn;
  scenario.writes = session.sent();
  scenario.messages = session.sent();
  return scenario;
}

std::string TestName(const Scenario& scenario) {
  std::string name = scenario.name;
  for (char& c : name) {
    if (!std::isalnum(static_cast<unsigned char>(c))) {
      c = '_';
    }
  }
  return name;
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
