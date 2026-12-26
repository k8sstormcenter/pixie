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

#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/match.h>

#include "src/common/base/base.h"
#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/spdy_writer.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

// What the tracer is expected to make of a SPDY/3.1 connection that the binary messages of a
// WebSocket connection carry, as Kubernetes sends the streams of a port forward. The frames of
// both sides are written down as they are sent, together with the messages that carry them. The
// records follow from where the frames are in the messages. No frame is parsed here: the only
// bytes that are looked at are the first two words of a frame with which the tracer goes on after
// it lost bytes.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {
namespace spdy {

// The subprotocol of a connection that carries the streams of a port forward.
constexpr std::string_view kPortForwardProtocol = "SPDY/3.1+portforward.k8s.io";

// The tracer follows this many streams. To follow one more, it gives up the one with the lowest
// id.
constexpr size_t kMaxStreams = 256;
// What the exchanges of all the streams hold of what was sent. With more than this after a
// message, all of them become records.
constexpr size_t kMaxKeptBytes = 1024 * 1024;
// An exchange that began longer ago than this becomes a record. That is looked at when a binary
// message arrives, and not more often than once in a period.
constexpr uint64_t kSecondNs = 1000ULL * 1000 * 1000;
constexpr uint64_t kMaxExchangeNs = 30 * kSecondNs;
constexpr uint64_t kCheckPeriodNs = kSecondNs;
// A control frame with more bytes than this after its first two words is passed over.
constexpr size_t kMaxControlFrameSize = 64 * 1024;
// Once the tracer lost track of a side, it does not take a data frame of more bytes for one.
constexpr size_t kMaxDataFrameSizeAfterLoss = 1024 * 1024;
// The headers of a frame are not read if they inflate to more than this.
constexpr size_t kMaxHeadersSize = 64 * 1024;

inline Connection PortForwardConnection() {
  Connection conn;
  conn.path = "/api/v1/namespaces/default/pods/web-0/portforward";
  conn.subprotocol = std::string(kPortForwardProtocol);
  return conn;
}

// The headers of a stream of a port forward: whether the stream carries the data of the
// forwarded connection or the errors of the server, the port, and the number of the request.
inline HeaderList PortForwardHeaders(std::string_view stream_type, int port, int request_id) {
  return {{"streamtype", std::string(stream_type)},
          {"port", std::to_string(port)},
          {"requestid", std::to_string(request_id)}};
}

// The headers as the record of a stream shows them: sorted by name, one in a line. Of the
// headers with the same name, the last one counts.
inline std::string HeaderLines(const HeaderList& headers) {
  std::map<std::string, std::string> by_name;
  for (const auto& [name, value] : headers) {
    by_name[name] = value;
  }
  std::string lines;
  bool first = true;
  for (const auto& [name, value] : by_name) {
    if (!first) {
      lines.push_back('\n');
    }
    first = false;
    lines.append(name);
    lines.append(": ");
    lines.append(value);
  }
  return lines;
}

// Bytes that say where they belong: which side sent them, on which stream, and at which position
// of what the side sent on the stream. They are lower-case hexadecimal digits, none of which can
// be taken for the first byte of a WebSocket frame.
inline std::string StreamBytes(message_type_t side, uint32_t stream_id, size_t offset,
                               size_t size) {
  constexpr std::string_view kDigits = "0123456789abcdef";
  constexpr size_t kBlockSize = 8;
  std::string bytes;
  bytes.reserve(size);
  for (size_t pos = offset; pos < offset + size; ++pos) {
    const uint32_t block = static_cast<uint32_t>(pos / kBlockSize);
    const uint32_t word = (side == message_type_t::kRequest ? 0 : 0x80000000U) |
                          ((stream_id & 0x7fff) << 16) | (block & 0xffff);
    const size_t shift = 28 - 4 * (pos % kBlockSize);
    bytes.push_back(kDigits[(word >> shift) & 0xf]);
  }
  return bytes;
}

// A frame of the SPDY connection, as its side wrote it.
struct TunnelFrame {
  enum class Kind {
    // SYN_STREAM, SYN_REPLY and HEADERS.
    kOpen,
    kReply,
    kHeaders,
    kData,
    // RST_STREAM.
    kReset,
    // A frame that is about the connection: SETTINGS, PING, GOAWAY and WINDOW_UPDATE.
    kOther,
    // Bytes that are no frame of SPDY/3.1, so that there is no telling where the next one begins.
    kUnreadable,
  };

  message_type_t side = message_type_t::kRequest;
  Kind kind = Kind::kOther;
  uint32_t stream_id = 0;
  // Whether the side sends no more on the stream, and for kOpen whether the other side sends
  // nothing on it.
  bool fin = false;
  bool unidirectional = false;
  // For kOpen: the headers, and whether they can be read once they are inflated.
  HeaderList headers;
  bool headers_shown = true;
  // For the frames with headers: whether their headers cannot be inflated. The headers of a
  // side are one zlib stream, so that no headers that the side sends later can be read either.
  bool breaks_headers = false;
  // The bytes of the frame.
  std::string bytes;
};

// What the two sides sent on a stream.
struct StreamData {
  std::string client;
  std::string server;
};

// How the bytes of the SPDY connection of a side are put into binary messages.
struct Packing {
  // Whether a message ends where a frame ends.
  bool at_frame_ends = true;
  // A message ends after every so many bytes of a side, unless this is zero.
  size_t every = 0;
  // Where else a message ends: positions among the bytes of the client and of the server.
  std::vector<size_t> client_cuts;
  std::vector<size_t> server_cuts;
  // How a message with a payload of the given size is put into frames. One frame, if not set.
  std::function<Shape(size_t)> shape;
};

// The two sides of a tunnel. The frames that they write go into binary messages as the packing
// says, in the order in which they are written.
class Tunnel {
 public:
  explicit Tunnel(const Connection& conn, Packing packing = {}, uint64_t seed = 1)
      : conn_(conn),
        packing_(std::move(packing)),
        client_(message_type_t::kRequest, conn, seed),
        server_(message_type_t::kResponse, conn, seed + 1) {
    std::sort(packing_.client_cuts.begin(), packing_.client_cuts.end());
    std::sort(packing_.server_cuts.begin(), packing_.server_cuts.end());
  }

  const Connection& conn() const { return conn_; }
  // The frames of both sides, in the order in which they were written.
  const std::vector<TunnelFrame>& frames() const { return frames_; }
  // The messages, in the order in which they were sent, and for each binary one where its
  // payload begins among the bytes of the SPDY connection of its side.
  const std::vector<Sent>& sent() const { return sent_; }
  const std::vector<size_t>& begins() const { return begins_; }
  // What was sent on the streams, by their ids.
  const std::map<uint32_t, StreamData>& stream_data() const { return stream_data_; }
  // What deflates the headers of a side, for a frame that is put together elsewhere.
  Writer* writer(message_type_t side) { return &SideOf(side).writer; }

  void Open(message_type_t side, uint32_t id, const HeaderList& headers, uint8_t flags = 0) {
    TunnelFrame frame = NewFrame(side, TunnelFrame::Kind::kOpen, id);
    frame.fin = flags & kFlagFin;
    frame.unidirectional = flags & kFlagUnidirectional;
    frame.headers = headers;
    frame.bytes = writer(side)->SynStream(id, headers, flags);
    Add(std::move(frame));
  }

  void Reply(message_type_t side, uint32_t id, const HeaderList& headers, uint8_t flags = 0) {
    TunnelFrame frame = NewFrame(side, TunnelFrame::Kind::kReply, id);
    frame.fin = flags & kFlagFin;
    frame.bytes = writer(side)->SynReply(id, headers, flags);
    Add(std::move(frame));
  }

  void Headers(message_type_t side, uint32_t id, const HeaderList& headers, uint8_t flags = 0) {
    TunnelFrame frame = NewFrame(side, TunnelFrame::Kind::kHeaders, id);
    frame.fin = flags & kFlagFin;
    frame.bytes = writer(side)->Headers(id, headers, flags);
    Add(std::move(frame));
  }

  void Data(message_type_t side, uint32_t id, std::string_view data, bool fin = false) {
    TunnelFrame frame = NewFrame(side, TunnelFrame::Kind::kData, id);
    frame.fin = fin;
    frame.bytes = DataFrame(id, data, fin ? kFlagFin : 0);
    StreamData& stream = stream_data_[id];
    (side == message_type_t::kRequest ? stream.client : stream.server).append(data);
    Add(std::move(frame));
  }

  // A data frame with the given number of bytes that say where they belong.
  void DataOfSize(message_type_t side, uint32_t id, size_t size, bool fin = false) {
    const StreamData& stream = stream_data_[id];
    const size_t offset =
        side == message_type_t::kRequest ? stream.client.size() : stream.server.size();
    Data(side, id, StreamBytes(side, id, offset, size), fin);
  }

  void Reset(message_type_t side, uint32_t id, uint32_t status = 5) {
    TunnelFrame frame = NewFrame(side, TunnelFrame::Kind::kReset, id);
    frame.bytes = RstStreamFrame(id, status);
    Add(std::move(frame));
  }

  void Ping(message_type_t side, uint32_t id) { AddOther(side, PingFrame(id)); }
  void Settings(message_type_t side) { AddOther(side, SettingsFrame({{4, 100}, {7, 65536}})); }
  void GoAway(message_type_t side, uint32_t last_good_stream_id) {
    AddOther(side, GoAwayFrame(last_good_stream_id, 0));
  }
  void WindowUpdate(message_type_t side, uint32_t id, uint32_t delta) {
    AddOther(side, WindowUpdateFrame(id, delta));
  }

  // A frame that is about the connection, or bytes that are no frame.
  void AddOther(message_type_t side, std::string bytes) {
    TunnelFrame frame = NewFrame(side, TunnelFrame::Kind::kOther, 0);
    frame.bytes = std::move(bytes);
    Add(std::move(frame));
  }
  void AddUnreadable(message_type_t side, std::string bytes) {
    TunnelFrame frame = NewFrame(side, TunnelFrame::Kind::kUnreadable, 0);
    frame.bytes = std::move(bytes);
    Add(std::move(frame));
  }

  // Takes a frame that was written elsewhere.
  void Add(TunnelFrame frame) {
    CHECK_GE(frame.bytes.size(), kFrameHeaderSize);
    const message_type_t type = frame.side;
    SideOf(type).pending.append(frame.bytes);
    frames_.push_back(std::move(frame));
    SendWhatIsDue(type);
  }

  // Sends what a side wrote and did not send yet.
  void Flush(message_type_t type) {
    const Side& side = SideOf(type);
    if (side.pending_pos < side.pending.size()) {
      SendBytes(type, side.pending.size() - side.pending_pos);
    }
  }
  void Flush() {
    Flush(message_type_t::kRequest);
    Flush(message_type_t::kResponse);
  }

  // Sends a message that is not a part of the tunnel: its opcode is not the one of a binary
  // message.
  void Other(message_type_t type, uint8_t opcode, std::string_view payload,
             const Shape& shape = {}) {
    CHECK_NE(opcode, kOpBinary);
    sent_.push_back(SideOf(type).endpoint.Message(opcode, payload, shape));
    sent_.back().timestamp_ns = Tick();
    begins_.push_back(0);
  }

  // Lets time pass before the next message.
  void Wait(uint64_t duration_ns) { clock_ns_ += duration_ns; }

 private:
  // A message is sent this long after the one before it.
  static constexpr uint64_t kStepNs = 1000;

  struct Side {
    Side(message_type_t type, const Connection& conn, uint64_t seed)
        : endpoint(type, DeflateOptions(conn, type), seed) {}

    Endpoint endpoint;
    Writer writer;
    // What the side wrote, from the first byte that is still held, and where in it the bytes
    // begin that were not sent.
    std::string pending;
    size_t pending_pos = 0;
    // How many bytes of its SPDY connection the side sent.
    size_t sent_size = 0;
  };

  Side& SideOf(message_type_t type) { return type == message_type_t::kRequest ? client_ : server_; }

  TunnelFrame NewFrame(message_type_t side, TunnelFrame::Kind kind, uint32_t id) {
    TunnelFrame frame;
    frame.side = side;
    frame.kind = kind;
    frame.stream_id = id;
    return frame;
  }

  uint64_t Tick() {
    clock_ns_ += kStepNs;
    return clock_ns_;
  }

  // Sends the messages of a side that end among the bytes that the side wrote.
  void SendWhatIsDue(message_type_t type) {
    Side& side = SideOf(type);
    const std::vector<size_t>& cuts =
        type == message_type_t::kRequest ? packing_.client_cuts : packing_.server_cuts;
    while (true) {
      const size_t written = side.sent_size + side.pending.size() - side.pending_pos;
      size_t next = written + 1;
      const auto cut = std::upper_bound(cuts.begin(), cuts.end(), side.sent_size);
      if (cut != cuts.end()) {
        next = std::min(next, *cut);
      }
      if (packing_.every > 0) {
        next = std::min(next, (side.sent_size / packing_.every + 1) * packing_.every);
      }
      if (next > written) {
        break;
      }
      SendBytes(type, next - side.sent_size);
    }
    if (packing_.at_frame_ends) {
      Flush(type);
    }
  }

  // Sends the next bytes of a side as one binary message.
  void SendBytes(message_type_t type, size_t size) {
    Side& side = SideOf(type);
    const std::string_view payload = std::string_view(side.pending).substr(side.pending_pos, size);
    const Shape shape = packing_.shape ? packing_.shape(size) : Shape();
    sent_.push_back(side.endpoint.Message(kOpBinary, payload, shape));
    sent_.back().timestamp_ns = Tick();
    begins_.push_back(side.sent_size);

    side.sent_size += size;
    side.pending_pos += size;
    if (side.pending_pos == side.pending.size()) {
      side.pending.clear();
      side.pending_pos = 0;
    }
  }

  const Connection conn_;
  Packing packing_;
  Side client_;
  Side server_;
  std::vector<TunnelFrame> frames_;
  std::vector<Sent> sent_;
  std::vector<size_t> begins_;
  std::map<uint32_t, StreamData> stream_data_;
  uint64_t clock_ns_ = 0;
};

// What the tracer gets to see of a tunnel, where that is not all of it.
struct Seen {
  // The first message that the tracer follows. Both sides are at the beginning of a frame there.
  size_t first_message = 0;
  // How many bytes of the payload of a message the tracer holds, by the index of the message,
  // where that is not what the limits say.
  std::map<size_t, size_t> held;
  // Whether the tracer cannot read the headers that a side sends, because it lost bytes of the
  // side before the first message that it follows.
  bool client_headers_lost = false;
  bool server_headers_lost = false;
};

// Works out the records of a tunnel:
//
// - A record for every stream that is opened, with the headers of the stream, at the time of the
//   message that the frame ends in.
// - A record for every exchange of a stream: what the client sent, and what the server sent
//   after that, until the client sends again. It holds the beginning of what each side sent, up
//   to the limit and up to the first bytes that the tracer did not hold, and the sizes of all
//   that was sent. Its time is the one of the message that the exchange began in, and it counts
//   the data frames of the side that began.
// - An exchange becomes a record when the stream ends: when both sides said that they send no
//   more, which is looked at when a frame with data or with FLAG_FIN arrives, when a side resets
//   the stream, when the id of the stream is used again, and when the connection closes. It also
//   becomes one when the limits above say so. Records that are made at the same moment come in
//   the order of the ids of their streams.
// - Bytes that the tracer does not hold are passed over if they are all in the body of one
//   frame. After other missing bytes, and after bytes that are no frame, the tracer has lost
//   track: all the exchanges become records, and the messages of the side are not read until one
//   begins with a control frame whose length is one that the draft gives its type. The headers of
//   the side cannot be read any more then. A message that begins with other bytes, or with a
//   frame of another length, changes nothing: nothing of it was read.
// - Once the tracer lost track of a side, it takes a data frame of the side that is longer than a
//   limit for bytes that are no frame.
// - A message that is not binary is not a part of the tunnel, and becomes a record of its own.
class Model {
 public:
  Model(const Tunnel& tunnel, const Limits& limits, const Seen& seen)
      : tunnel_(tunnel), limits_(limits), seen_(seen) {
    for (const TunnelFrame& frame : tunnel.frames()) {
      Side& side = SideOf(frame.side);
      Placed placed;
      placed.frame = &frame;
      placed.begin = side.size;
      placed.end = side.size + frame.bytes.size();
      side.size = placed.end;
      side.frames.push_back(placed);
    }
    client_.headers_ok = !seen.client_headers_lost;
    server_.headers_ok = !seen.server_headers_lost;
  }

  std::vector<Record> Run() {
    const std::vector<Sent>& sent = tunnel_.sent();
    for (size_t i = seen_.first_message; i < sent.size(); ++i) {
      if (sent[i].opcode == kOpBinary) {
        Take(i);
      } else {
        records_.push_back(FrameRecord(sent[i], tunnel_.conn(), limits_));
      }
    }
    EndAllExchanges();
    return std::move(records_);
  }

 private:
  struct Exchange {
    bool begun = false;
    message_type_t first_side = message_type_t::kRequest;
    uint64_t timestamp_ns = 0;
    uint64_t end_timestamp_ns = 0;
    size_t frames = 0;
    std::string sent;
    size_t sent_size = 0;
    std::string received;
    size_t received_size = 0;
  };

  struct Stream {
    bool client_done = false;
    bool server_done = false;
    Exchange exchange;
  };

  // A frame, and where it is among the bytes of its side.
  struct Placed {
    const TunnelFrame* frame = nullptr;
    size_t begin = 0;
    size_t end = 0;
  };

  struct Side {
    std::vector<Placed> frames;
    size_t size = 0;
    // Whether the tracer knows where the next frame of the side begins.
    bool in_step = true;
    bool headers_ok = true;
    // Whether bytes are missing of the control frame that the side is in the middle of.
    bool damaged = false;
    // Whether the tracer has not taken a frame since it lost track: the frame whose first two
    // words arrive next is the first one after the lost bytes.
    bool after_loss = false;
    // Whether the tracer ever lost track.
    bool was_lost = false;
  };

  Side& SideOf(message_type_t type) { return type == message_type_t::kRequest ? client_ : server_; }

  // Takes a binary message.
  void Take(size_t index) {
    const Sent& sent = tunnel_.sent()[index];
    const size_t begin = tunnel_.begins()[index];
    const size_t end = begin + sent.payload.size();
    const auto held = seen_.held.find(index);
    const size_t held_size =
        held != seen_.held.end() ? held->second : std::min(sent.payload.size(), limits_.kept());

    EndOldExchanges(sent.timestamp_ns);

    Side& side = SideOf(sent.type);
    if (!side.in_step && held_size >= 2 && ControlFrameBeginsAt(side, begin)) {
      side.in_step = true;
      side.after_loss = true;
    }
    bool lost_track = false;
    if (side.in_step && !Read(sent, begin, begin + held_size, end, &side)) {
      side.in_step = false;
      side.headers_ok = false;
      side.damaged = false;
      side.was_lost = true;
      // No frame is lost that was not lost before if the tracer did not go on with the message.
      lost_track = !side.after_loss;
    }
    if (lost_track || KeptBytes() > kMaxKeptBytes) {
      EndAllExchanges();
    }
  }

  bool ControlFrameBeginsAt(const Side& side, size_t pos) {
    const auto it =
        std::lower_bound(side.frames.begin(), side.frames.end(), pos,
                         [](const Placed& placed, size_t value) { return placed.begin < value; });
    if (it == side.frames.end() || it->begin != pos) {
      return false;
    }
    // The first bit of a control frame, and the version (section 2.2.1).
    return it->frame->bytes[0] == '\x80' && it->frame->bytes[1] == '\x03';
  }

  // Whether the tracer goes on with a control frame that is the first one after lost bytes. The
  // payload of a data frame can begin with the bytes that a control frame begins with, but it
  // seldom goes on with a length that the draft gives the type (sections 2.6.3 to 2.6.8): 8 for
  // RST_STREAM, GOAWAY and WINDOW_UPDATE, 4 for PING, a number of entries of 8 bytes after a
  // word for SETTINGS, and for the frames with headers what comes before the headers, or more.
  // A frame of which the tracer keeps no more than a part is not one to go on with either.
  static bool HasALengthOfItsType(const TunnelFrame& frame) {
    const auto byte = [&frame](size_t i) { return static_cast<uint8_t>(frame.bytes[i]); };
    const uint32_t type = byte(2) << 8 | byte(3);
    const size_t length = byte(5) << 16 | byte(6) << 8 | byte(7);
    switch (type) {
      case kPing:
        return length == 4;
      case kRstStream:
      case kGoAway:
      case kWindowUpdate:
        return length == 8;
      case kSettings:
        return length >= 4 && (length - 4) % 8 == 0 && length <= kMaxControlFrameSize;
      case kSynStream:
        return length >= 10 && length <= kMaxControlFrameSize;
      case kSynReply:
      case kHeaders:
        return length >= 4 && length <= kMaxControlFrameSize;
      default:
        return false;
    }
  }

  // Takes the bytes of a side from one position up to another one, of which the tracer holds the
  // ones before `held_end`. Returns false if there is no telling after them where a frame begins.
  bool Read(const Sent& sent, size_t begin, size_t held_end, size_t end, Side* side) {
    auto it =
        std::upper_bound(side->frames.begin(), side->frames.end(), begin,
                         [](size_t value, const Placed& placed) { return value < placed.end; });
    for (; it != side->frames.end() && it->begin < end; ++it) {
      const TunnelFrame& frame = *it->frame;
      // The part of the frame that is in the message, how much of it the tracer holds, and how
      // much is missing.
      const size_t body = it->begin + kFrameHeaderSize;
      const size_t from = std::max(it->begin, begin);
      const size_t to = std::min(it->end, end);
      const size_t held_to = std::min(to, std::max(from, held_end));
      const size_t missing = to - held_to;
      const bool passed_over = missing > 0 && held_to >= body && to == end;
      const bool header_ends_here = from < body && body <= held_to;
      if (header_ends_here && side->after_loss) {
        if (frame.kind == TunnelFrame::Kind::kUnreadable || !HasALengthOfItsType(frame)) {
          return false;
        }
        side->after_loss = false;
      }

      if (frame.kind == TunnelFrame::Kind::kUnreadable) {
        if (header_ends_here || missing > 0) {
          return false;
        }
        continue;
      }

      if (frame.kind == TunnelFrame::Kind::kData) {
        if (header_ends_here && side->was_lost && it->end - body > kMaxDataFrameSizeAfterLoss) {
          return false;
        }
        const size_t data_from = std::max(from, body);
        if (it->end == body) {
          if (header_ends_here) {
            DataEvent(sent, frame, false, {}, 0, frame.fin);
          }
        } else {
          bool first = data_from == body;
          if (held_to > data_from) {
            const std::string_view data =
                std::string_view(frame.bytes).substr(data_from - it->begin, held_to - data_from);
            DataEvent(sent, frame, first, data, 0, frame.fin && to == it->end && missing == 0);
            first = false;
          }
          if (passed_over) {
            DataEvent(sent, frame, first, {}, missing, frame.fin && to == it->end);
          }
        }
        if (missing > 0 && !passed_over) {
          return false;
        }
        continue;
      }

      if (missing > 0) {
        if (!passed_over) {
          return false;
        }
        side->damaged = true;
      }
      if (to == it->end) {
        const bool damaged = side->damaged || it->end - body > kMaxControlFrameSize;
        side->damaged = false;
        EndControlFrame(sent, frame, damaged, side);
      }
    }
    return true;
  }

  // Takes a control frame that ended.
  void EndControlFrame(const Sent& sent, const TunnelFrame& frame, bool damaged, Side* side) {
    const bool has_headers = frame.kind == TunnelFrame::Kind::kOpen ||
                             frame.kind == TunnelFrame::Kind::kReply ||
                             frame.kind == TunnelFrame::Kind::kHeaders;
    if (damaged) {
      // Headers that were not read leave the headers after them unreadable.
      side->headers_ok = side->headers_ok && !has_headers;
      return;
    }
    bool readable = false;
    if (has_headers) {
      readable = side->headers_ok && !frame.breaks_headers && frame.headers_shown;
      side->headers_ok = side->headers_ok && !frame.breaks_headers;
    }

    switch (frame.kind) {
      case TunnelFrame::Kind::kOpen:
        OpenEvent(sent, frame, readable);
        break;
      case TunnelFrame::Kind::kReply:
      case TunnelFrame::Kind::kHeaders:
        // A side can end its part of a stream without a data frame.
        if (frame.fin) {
          DataEvent(sent, frame, false, {}, 0, true);
        }
        break;
      case TunnelFrame::Kind::kReset:
        EndStream(frame.stream_id);
        break;
      default:
        break;
    }
  }

  void OpenEvent(const Sent& sent, const TunnelFrame& frame, bool readable) {
    EndStream(frame.stream_id);

    Record record = NewRecord(RecordKind::kStream, sent.timestamp_ns, frame.side);
    record.msg.fragments = 1;
    if (readable) {
      record.msg.payload = HeaderLines(frame.headers);
    }
    record.msg.payload_size = record.msg.payload.size();
    record.msg.payload = record.msg.payload.substr(0, limits_.kept());
    records_.push_back(std::move(record));

    Stream& stream = Follow(frame.stream_id);
    const bool client = frame.side == message_type_t::kRequest;
    (client ? stream.client_done : stream.server_done) = frame.fin;
    (client ? stream.server_done : stream.client_done) = frame.unidirectional;
  }

  // Takes a part of a data frame: bytes that the tracer holds, or the number of bytes that it
  // does not hold. `first` says whether it is the first part of its frame, and `fin` whether the
  // side sends no more on the stream after it.
  void DataEvent(const Sent& sent, const TunnelFrame& frame, bool first, std::string_view data,
                 size_t missing, bool fin) {
    const bool client = frame.side == message_type_t::kRequest;
    Stream& stream = Follow(frame.stream_id);
    if (data.size() + missing > 0) {
      // The client goes on after the server answered: the next exchange begins.
      if (client && stream.exchange.received_size > 0) {
        EndExchange(&stream);
      }
      Exchange& exchange = stream.exchange;
      if (!exchange.begun) {
        exchange.begun = true;
        exchange.first_side = frame.side;
        exchange.timestamp_ns = sent.timestamp_ns;
      }
      exchange.end_timestamp_ns = sent.timestamp_ns;
      if (first && frame.side == exchange.first_side) {
        ++exchange.frames;
      }
      std::string& kept = client ? exchange.sent : exchange.received;
      size_t& size = client ? exchange.sent_size : exchange.received_size;
      if (kept.size() == size) {
        const size_t limit = limits_.reconstruction_limit;
        kept.append(data.substr(0, limit - std::min(limit, kept.size())));
      }
      size += data.size() + missing;
    }
    if (fin) {
      (client ? stream.client_done : stream.server_done) = true;
    }
    if (stream.client_done && stream.server_done) {
      EndStream(frame.stream_id);
    }
  }

  // The stream with the given id, which is followed from now on if it was not.
  Stream& Follow(uint32_t id) {
    const auto it = streams_.find(id);
    if (it != streams_.end()) {
      return it->second;
    }
    if (streams_.size() == kMaxStreams) {
      EndStream(streams_.begin()->first);
    }
    return streams_[id];
  }

  void EndStream(uint32_t id) {
    const auto it = streams_.find(id);
    if (it == streams_.end()) {
      return;
    }
    EndExchange(&it->second);
    streams_.erase(it);
  }

  void EndExchange(Stream* stream) {
    Exchange exchange = std::move(stream->exchange);
    stream->exchange = Exchange();
    if (!exchange.begun) {
      return;
    }
    Record record = NewRecord(RecordKind::kData, exchange.timestamp_ns, exchange.first_side);
    record.msg.end_timestamp_ns = exchange.end_timestamp_ns;
    record.msg.fragments = exchange.frames;
    record.msg.payload = std::move(exchange.sent);
    record.msg.payload_size = exchange.sent_size;
    record.output = std::move(exchange.received);
    record.output_size = exchange.received_size;
    records_.push_back(std::move(record));
  }

  void EndAllExchanges() {
    for (auto& [id, stream] : streams_) {
      EndExchange(&stream);
    }
  }

  void EndOldExchanges(uint64_t now_ns) {
    if (now_ns < last_check_ns_ + kCheckPeriodNs) {
      return;
    }
    last_check_ns_ = now_ns;
    for (auto& [id, stream] : streams_) {
      if (stream.exchange.begun && stream.exchange.timestamp_ns + kMaxExchangeNs < now_ns) {
        EndExchange(&stream);
      }
    }
  }

  size_t KeptBytes() const {
    size_t size = 0;
    for (const auto& [id, stream] : streams_) {
      size += stream.exchange.sent.size() + stream.exchange.received.size();
    }
    return size;
  }

  Record NewRecord(RecordKind kind, uint64_t timestamp_ns, message_type_t type) const {
    Record record;
    record.kind = kind;
    record.subprotocol = tunnel_.conn().subprotocol;
    record.req_path = tunnel_.conn().path;
    record.msg.timestamp_ns = timestamp_ns;
    record.msg.end_timestamp_ns = timestamp_ns;
    record.msg.type = type;
    record.msg.opcode = Opcode::kBinary;
    return record;
  }

  const Tunnel& tunnel_;
  const Limits limits_;
  const Seen seen_;
  Side client_;
  Side server_;
  std::map<uint32_t, Stream> streams_;
  uint64_t last_check_ns_ = 0;
  std::vector<Record> records_;
};

inline std::vector<Record> ExpectedRecords(const Tunnel& tunnel, const Limits& limits,
                                           const Seen& seen = {}) {
  return Model(tunnel, limits, seen).Run();
}

// Whether the records of the streams and of their exchanges show nothing but what was sent, for
// a tunnel of which the tracer lost bytes:
//
// - What the record of an exchange shows of the client is a run of bytes that the client sent on
//   one stream, and what it shows of the server is a run of bytes that the server sent on the
//   same stream. Its sizes are not below what it shows, and not above what was sent.
// - The record of a stream shows the headers of a stream that its side opened, in the order in
//   which the side opened its streams, or none. There are not more such records of a side than
//   streams that the side opened.
//
// The records of the messages that are not binary are not looked at: they are compared to what
// was sent where the loss of the bytes of WebSocket frames is tested.
inline ::testing::AssertionResult ShowsOnlyWhatWasSent(const std::vector<Record>& records,
                                                       const Tunnel& tunnel) {
  struct Opened {
    std::vector<std::string> headers;
    size_t next = 0;
    size_t records = 0;
  };
  Opened client;
  Opened server;
  for (const TunnelFrame& frame : tunnel.frames()) {
    if (frame.kind == TunnelFrame::Kind::kOpen) {
      Opened& opened = frame.side == message_type_t::kRequest ? client : server;
      opened.headers.push_back(HeaderLines(frame.headers));
    }
  }

  for (const Record& record : records) {
    const Message& msg = record.msg;
    if (record.kind == RecordKind::kStream) {
      Opened& opened = msg.type == message_type_t::kRequest ? client : server;
      if (++opened.records > opened.headers.size()) {
        return ::testing::AssertionFailure()
               << "more streams than the side opened: " << Describe(record);
      }
      if (msg.payload.empty()) {
        continue;
      }
      while (opened.next < opened.headers.size() &&
             (opened.headers[opened.next].size() != msg.payload_size ||
              !absl::StartsWith(opened.headers[opened.next], msg.payload))) {
        ++opened.next;
      }
      if (opened.next == opened.headers.size()) {
        return ::testing::AssertionFailure()
               << "headers that were not sent, or not after the ones of the record before: "
               << Describe(record);
      }
      ++opened.next;
      continue;
    }
    if (record.kind != RecordKind::kData) {
      continue;
    }

    if (msg.payload.size() > msg.payload_size || record.output.size() > record.output_size) {
      return ::testing::AssertionFailure() << "more bytes than its size: " << Describe(record);
    }
    bool sent = false;
    for (const auto& [id, stream] : tunnel.stream_data()) {
      if (msg.payload_size <= stream.client.size() && record.output_size <= stream.server.size() &&
          stream.client.find(msg.payload) != std::string::npos &&
          stream.server.find(record.output) != std::string::npos) {
        sent = true;
        break;
      }
    }
    if (!sent) {
      return ::testing::AssertionFailure()
             << "data that was not sent on any one stream: " << Describe(record);
    }
  }
  return ::testing::AssertionSuccess();
}

}  // namespace spdy
}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
