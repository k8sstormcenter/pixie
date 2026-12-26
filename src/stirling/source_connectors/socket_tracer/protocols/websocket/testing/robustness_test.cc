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

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/k8s_exec.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_dictionary.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

// Gives the tracer what no peer sends: bytes that are no frames, the bytes of sessions with some
// of them changed, and frames that RFC 6455 forbids. For most of these there is no telling what
// the records should be. What is held against the tracer is what it promises whatever the bytes
// are: it comes to an end, after a number of steps that the number of bytes bounds; a record
// holds no more than the limits allow; and a record says which connection it is of. Where the
// bytes leave no doubt about what was sent, the records are compared with it.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr message_type_t kSides[] = {message_type_t::kRequest, message_type_t::kResponse};
constexpr Pipeline::Processing kProcessings[] = {Pipeline::Processing::kAtTheEnd,
                                                 Pipeline::Processing::kAfterEachEvent};
constexpr uint8_t kOpcodes[] = {kOpContinuation, kOpText, kOpBinary, kOpClose, kOpPing, kOpPong};

// How many kinds of connections there are. A test is made for each of them when the tests are
// listed, which is before the kinds are.
constexpr size_t kKinds = 9;

// The limits that the tests with tight limits set, in the place of 1024 bytes and 256 KiB.
constexpr uint32_t kTightPayloadLimit = 2;
constexpr uint32_t kTightReconstructionLimit = 5;

// The longest payload of a control frame (RFC 6455, section 5.5).
constexpr size_t kMaxControlPayloadSize = 125;
// The headers of a SPDY stream are not shown if they inflate to more than this (kMaxHeadersSize
// of spdy_reader.cc).
constexpr size_t kMaxSpdyHeadersSize = 64 * 1024;
// What a record of a command shows of the input and of the output of the command: what the
// decoder buffers of a stream (kMaxBufferedOutput of k8s_exec.cc), a list of the files of an
// archive of the same size, and the line that says that the archive was cut.
constexpr size_t kMaxExecShownSize = 4096 + 4096 + 12;
// A stream of the tracer holds no more ranges of bytes that were not captured than this
// (DataStream::kMaxUncapturedRanges).
constexpr size_t kMaxUncapturedRanges = 64;

constexpr uint64_t kTimestampStepNs = 1000;
// A tracer is given about this many events at most, if it makes records after each of them.
constexpr size_t kMaxSmallEvents = 3000;

// The channels of the Kubernetes channel protocols (k8s.io/apimachinery/pkg/util/remotecommand).
constexpr uint8_t kStdinChannel = 0;
constexpr uint8_t kStdoutChannel = 1;
constexpr uint8_t kStderrChannel = 2;
constexpr uint8_t kStatusChannel = 3;

// The types and the flag of the frames of "SPDY Protocol - Draft 3.1", section 2.6.
constexpr uint16_t kSpdySynStream = 1;
constexpr uint16_t kSpdySynReply = 2;
constexpr uint16_t kSpdyRstStream = 3;
constexpr uint8_t kSpdyFlagFin = 0x01;

message_type_t Other(message_type_t type) {
  return type == message_type_t::kRequest ? message_type_t::kResponse : message_type_t::kRequest;
}

//-----------------------------------------------------------------------------
// The kinds of connections
//-----------------------------------------------------------------------------

// What the messages of a connection carry.
enum class Content {
  // Messages of an application, some of which are JSON calls.
  kCalls,
  // The bytes of a SPDY connection.
  kSpdy,
  // The streams of a command that runs in a container.
  kChannels,
};

struct Kind {
  std::string name;
  Content content = Content::kCalls;
  Connection conn;
};

Kind MakeKind(std::string name, Content content, std::string path, std::string subprotocol,
              std::string extensions) {
  Kind kind;
  kind.name = std::move(name);
  kind.content = content;
  kind.conn.path = std::move(path);
  kind.conn.subprotocol = std::move(subprotocol);
  kind.conn.extensions = std::move(extensions);
  return kind;
}

const std::vector<Kind>& Kinds() {
  static const std::vector<Kind>* kinds = new std::vector<Kind>{
      MakeKind("no_subprotocol", Content::kCalls, "/socket", "", ""),
      MakeKind("deflate", Content::kCalls, "/socket", "", "permessage-deflate"),
      MakeKind("deflate_client_no_takeover", Content::kCalls, "/socket", "",
               "permessage-deflate; client_no_context_takeover"),
      MakeKind("deflate_server_no_takeover", Content::kCalls, "/socket", "",
               "permessage-deflate; server_no_context_takeover"),
      MakeKind("deflate_no_takeover", Content::kCalls, "/socket", "",
               "permessage-deflate; client_no_context_takeover; server_no_context_takeover"),
      MakeKind("spdy_portforward", Content::kSpdy,
               "/api/v1/namespaces/default/pods/web/portforward", "SPDY/3.1+portforward.k8s.io",
               ""),
      MakeKind(
          "channel_v5", Content::kChannels,
          "/api/v1/namespaces/default/pods/web/exec?command=sh&stdin=true&stdout=true&tty=true",
          "v5.channel.k8s.io", ""),
      MakeKind(
          "channel_v4", Content::kChannels,
          "/api/v1/namespaces/default/pods/web/exec?command=tar&command=cf&command=-&stdout=true",
          "v4.channel.k8s.io", ""),
      MakeKind("unknown_subprotocol", Content::kCalls, "/graphql", "graphql-transport-ws",
               "permessage-deflate"),
  };
  return *kinds;
}

// Whether the tracer takes the messages of a connection for the streams of a command.
bool IsChannelProtocol(const Connection& conn) {
  return absl::EndsWith(conn.subprotocol, "channel.k8s.io") &&
         !absl::EndsWith(conn.subprotocol, "base64.channel.k8s.io");
}

// How much of the payload of a message the tracer keeps on a connection. Of a message of a
// Kubernetes channel protocol it keeps 64 KiB, whatever the limit for payloads is.
size_t KeptOn(const Connection& conn, const Limits& limits) {
  if (!IsChannelProtocol(conn)) {
    return limits.kept();
  }
  return limits.reconstruct ? std::max(kK8sChannelPayloadLimitBytes, limits.reconstruction_limit)
                            : kK8sChannelPayloadLimitBytes;
}

//-----------------------------------------------------------------------------
// What the peers of a connection send
//-----------------------------------------------------------------------------

// A number of 32 bits with its most significant byte first.
std::string Word(uint32_t word) {
  std::string bytes;
  for (int shift = 24; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<char>((word >> shift) & 0xff));
  }
  return bytes;
}

// The checksum of RFC 1950, section 8.2.
uint32_t Adler32(std::string_view bytes) {
  constexpr uint32_t kBase = 65521;
  uint32_t s1 = 1;
  uint32_t s2 = 0;
  for (const char byte : bytes) {
    s1 = (s1 + static_cast<uint8_t>(byte)) % kBase;
    s2 = (s2 + s1) % kBase;
  }
  return (s2 << 16) | s1;
}

// A deflate block that holds the bytes as they are (RFC 1951, section 3.2.4).
std::string StoredBlock(std::string_view plain, bool last) {
  CHECK_LE(plain.size(), 0xffffU);
  const uint16_t size = static_cast<uint16_t>(plain.size());
  const uint16_t complement = static_cast<uint16_t>(~size);
  std::string block;
  block.push_back(last ? '\x01' : '\x00');
  block.push_back(static_cast<char>(size & 0xff));
  block.push_back(static_cast<char>(size >> 8));
  block.push_back(static_cast<char>(complement & 0xff));
  block.push_back(static_cast<char>(complement >> 8));
  block.append(plain);
  return block;
}

// A zlib stream that holds the bytes as they are: content that an application compressed
// itself (RFC 1950, section 2.2).
std::string StoredZlib(std::string_view plain) {
  // Deflate with a window of 32 KiB, and no dictionary.
  std::string stream("\x78\x01", 2);
  stream.append(StoredBlock(plain, true));
  stream.append(Word(Adler32(plain)));
  return stream;
}

// The headers of a SPDY stream ("SPDY Protocol - Draft 3.1", section 2.6.10), as the next part
// of the zlib stream that holds all the headers of a side. Nothing of it is compressed, so that
// it is written here without zlib. The header of the stream says that the stream was deflated
// with a dictionary, and gives the checksum of the dictionary (RFC 1950, section 2.2).
std::string SpdyHeaders(const std::vector<std::pair<std::string, std::string>>& headers,
                        bool first) {
  std::string plain = Word(static_cast<uint32_t>(headers.size()));
  for (const auto& [name, value] : headers) {
    plain.append(Word(static_cast<uint32_t>(name.size())));
    plain.append(name);
    plain.append(Word(static_cast<uint32_t>(value.size())));
    plain.append(value);
  }

  std::string block;
  if (first) {
    const std::string_view dictionary(reinterpret_cast<const char*>(kSpdyHeaderDictionary),
                                      sizeof(kSpdyHeaderDictionary));
    // Deflate with a window of 32 KiB, and a dictionary.
    block.append("\x78\xf9", 2);
    block.append(Word(Adler32(dictionary)));
  }
  block.append(StoredBlock(plain, false));
  return block;
}

std::string SpdyControlFrame(uint16_t type, uint8_t flags, std::string_view body) {
  constexpr uint32_t kControlBit = 0x80000000;
  constexpr uint32_t kVersion = 3;
  return Word(kControlBit | kVersion << 16 | type) +
         Word(static_cast<uint32_t>(flags) << 24 | static_cast<uint32_t>(body.size())) +
         std::string(body);
}

// The stream is associated to none, and has the highest priority.
std::string SpdySynStream(uint32_t stream_id, std::string_view headers) {
  return SpdyControlFrame(kSpdySynStream, 0,
                          Word(stream_id) + Word(0) + std::string(2, '\0') + std::string(headers));
}

std::string SpdySynReply(uint32_t stream_id, std::string_view headers) {
  return SpdyControlFrame(kSpdySynReply, 0, Word(stream_id) + std::string(headers));
}

std::string SpdyRstStream(uint32_t stream_id) {
  constexpr uint32_t kCancel = 5;
  return SpdyControlFrame(kSpdyRstStream, 0, Word(stream_id) + Word(kCancel));
}

std::string SpdyDataFrame(uint32_t stream_id, uint8_t flags, std::string_view data) {
  return Word(stream_id) +
         Word(static_cast<uint32_t>(flags) << 24 | static_cast<uint32_t>(data.size())) +
         std::string(data);
}

// The payload of a message of a Kubernetes channel protocol: the channel, and its bytes.
std::string Channel(uint8_t channel, std::string_view data) {
  return std::string(1, static_cast<char>(channel)) + std::string(data);
}

// The block of a tar archive that comes before the bytes of a file: the name, the mode and the
// size of the file, and the word that the ustar format is known by, at the places of the format.
std::string TarHeader(std::string_view name, size_t size) {
  constexpr size_t kBlockSize = 512;
  std::string block(kBlockSize, '\0');
  block.replace(0, name.size(), name);
  block.replace(100, 7, "0000644");
  block.replace(124, 11, absl::StrFormat("%011o", size));
  block[156] = '0';
  block.replace(257, 5, "ustar");
  return block;
}

// How a data message of a connection is put into frames.
Shape RandomShape(const Kind& kind, Rng* rng) {
  Shape shape;
  shape.compressed = !kind.conn.extensions.empty() && rng->OneIn(2);
  if (rng->OneIn(3)) {
    const size_t frames = rng->Between(1, 3);
    for (size_t i = 0; i < frames; ++i) {
      shape.frame_sizes.push_back(rng->Below(24));
    }
  }
  return shape;
}

// Messages that are expected as one record each.
void SendMessages(const Kind& kind, size_t max_payload, Rng* rng, Session* session) {
  for (const message_type_t type : kSides) {
    const std::string text = rng->Text(rng->Below(max_payload));
    const Shape text_shape = RandomShape(kind, rng);
    session->Send(type, kOpText, text, text_shape);
    const std::string bytes = rng->Bytes(rng->Below(max_payload));
    const Shape bytes_shape = RandomShape(kind, rng);
    session->Send(Other(type), kOpBinary, bytes, bytes_shape);
  }
}

// A call and its response, a request that gets no response, and content that the application
// compressed.
void SendCalls(const Kind& kind, size_t round, size_t max_payload, Rng* rng, Session* session) {
  const std::string params = rng->Text(rng->Below(max_payload));
  const Shape request_shape = RandomShape(kind, rng);
  session->Request(
      kOpText, absl::StrCat("{\"id\":", round, ",\"method\":\"get\",\"params\":\"", params, "\"}"),
      request_shape);
  const std::string result = rng->Text(rng->Below(max_payload));
  const Shape response_shape = RandomShape(kind, rng);
  session->Response(kOpText, absl::StrCat("{\"id\":", round, ",\"result\":\"", result, "\"}"),
                    response_shape);
  session->Request(kOpText, absl::StrCat("{\"id\":\"w", round, "\",\"method\":\"watch\"}"));
  const std::string content = StoredZlib(rng->Text(rng->Below(max_payload)));
  session->Response(kOpBinary, content, RandomShape(kind, rng));
}

// A stream that the client opens, what the two sides send on it, and its end.
void SendSpdy(const Kind& kind, size_t round, size_t max_payload, Rng* rng, Session* session) {
  const uint32_t stream_id = static_cast<uint32_t>(2 * round + 1);
  const bool first = round == 0;
  const std::string sent = rng->Bytes(rng->Below(max_payload));
  const Shape sent_shape = RandomShape(kind, rng);
  session->Request(
      kOpBinary,
      SpdySynStream(stream_id, SpdyHeaders({{"port", "80"}, {"streamtype", "data"}}, first)) +
          SpdyDataFrame(stream_id, 0, sent),
      sent_shape);
  const std::string received = rng->Text(rng->Below(max_payload));
  const Shape received_shape = RandomShape(kind, rng);
  session->Response(kOpBinary,
                    SpdySynReply(stream_id, SpdyHeaders({}, first)) +
                        SpdyDataFrame(stream_id, kSpdyFlagFin, received),
                    received_shape);
  session->Request(kOpBinary, rng->OneIn(2) ? SpdyDataFrame(stream_id, kSpdyFlagFin, "")
                                            : SpdyRstStream(stream_id));
}

// A line that is typed, what the command writes, now and then an archive, and now and then
// the status that the command ends with.
void SendChannels(const Kind& kind, size_t round, size_t max_payload, Rng* rng, Session* session) {
  const std::string line = absl::StrCat("ls ", rng->Text(rng->Below(max_payload)));
  session->Request(kOpBinary, Channel(kStdinChannel, line + "\r"), RandomShape(kind, rng));
  const std::string output = rng->Text(rng->Below(max_payload));
  session->Response(kOpBinary, Channel(kStdoutChannel, line + "\r\n" + output + "\r\n$ "),
                    RandomShape(kind, rng));
  session->Response(kOpBinary, Channel(kStderrChannel, rng->Text(rng->Below(max_payload))));
  if (round % 4 == 2) {
    constexpr size_t kBlockSize = 512;
    const std::string file = rng->Text(rng->Between(1, 700));
    std::string archive = TarHeader("etc/hosts", file.size()) + file;
    archive.resize((archive.size() + kBlockSize - 1) / kBlockSize * kBlockSize, '\0');
    session->Response(kOpBinary, Channel(kStdoutChannel, archive), RandomShape(kind, rng));
  }
  if (round % 4 == 3) {
    session->Response(kOpBinary, Channel(kStatusChannel, "{\"status\":\"Success\"}"));
  }
}

// What the peers of a connection of the kind send. With `carried`, the messages of an
// application hold what the tracer takes for the parts of a protocol that messages carry;
// without, each of them is expected as one record.
std::vector<Sent> SessionOf(const Kind& kind, uint64_t seed, size_t rounds, size_t max_payload,
                            bool carried) {
  Session session(kind.conn, seed);
  Rng rng(seed);
  for (size_t round = 0; round < rounds; ++round) {
    switch (kind.content) {
      case Content::kCalls:
        if (carried) {
          SendCalls(kind, round, max_payload, &rng, &session);
        } else {
          SendMessages(kind, max_payload, &rng, &session);
        }
        break;
      case Content::kSpdy:
        SendSpdy(kind, round, max_payload, &rng, &session);
        break;
      case Content::kChannels:
        SendChannels(kind, round, max_payload, &rng, &session);
        break;
    }
    if (rng.OneIn(3)) {
      const std::string token = rng.Text(rng.Below(std::min(max_payload, kMaxControlPayloadSize)));
      session.Request(kOpPing, token);
      session.Response(kOpPong, token);
    }
  }
  const std::string normal_closure("\x03\xe8", 2);
  session.Request(kOpClose, normal_closure);
  session.Response(kOpClose, normal_closure);
  return session.sent();
}

// The records of the messages of a session. FrameRecords() shows all of the payload of a control
// frame, of which the tracer keeps no more than of any other payload.
std::vector<Record> ExpectedRecords(const std::vector<Sent>& sent, const Connection& conn,
                                    const Limits& limits) {
  std::vector<Record> records = FrameRecords(sent, conn, limits);
  for (Record& record : records) {
    if (IsControl(record.msg.opcode) && record.msg.payload.size() > limits.kept()) {
      record.msg.payload.resize(limits.kept());
    }
  }
  return records;
}

//-----------------------------------------------------------------------------
// Streams and events
//-----------------------------------------------------------------------------

// What the two sides of a connection wrote.
struct Streams {
  std::string client;
  std::string server;

  const std::string& of(message_type_t type) const {
    return type == message_type_t::kRequest ? client : server;
  }
  std::string* mutable_of(message_type_t type) {
    return type == message_type_t::kRequest ? &client : &server;
  }
  size_t size() const { return client.size() + server.size(); }
};

Streams StreamsOf(const std::vector<Sent>& sent) {
  Streams streams;
  for (const Sent& message : sent) {
    streams.mutable_of(message.type)->append(message.wire);
  }
  return streams;
}

// The streams with the one of a side replaced.
Streams With(Streams streams, message_type_t type, std::string stream) {
  *streams.mutable_of(type) = std::move(stream);
  return streams;
}

// One event for all that a side wrote.
std::vector<Chunk> Whole(const Streams& streams) {
  std::vector<Chunk> chunks;
  uint64_t timestamp_ns = 0;
  for (const message_type_t type : kSides) {
    if (streams.of(type).empty()) {
      continue;
    }
    Chunk chunk;
    chunk.type = type;
    timestamp_ns += kTimestampStepNs;
    chunk.timestamp_ns = timestamp_ns;
    chunk.bytes = streams.of(type);
    chunks.push_back(std::move(chunk));
  }
  return chunks;
}

// The events of the streams if the two sides write in turns, up to the given size at a time.
std::vector<Chunk> Writes(const Streams& streams, size_t max_size, Rng* rng) {
  std::vector<Chunk> chunks;
  size_t client_pos = 0;
  size_t server_pos = 0;
  uint64_t timestamp_ns = 0;
  while (client_pos < streams.client.size() || server_pos < streams.server.size()) {
    const bool client = server_pos == streams.server.size() ||
                        (client_pos < streams.client.size() && rng->OneIn(2));
    const std::string& stream = client ? streams.client : streams.server;
    size_t* pos = client ? &client_pos : &server_pos;

    Chunk chunk;
    chunk.type = client ? message_type_t::kRequest : message_type_t::kResponse;
    timestamp_ns += kTimestampStepNs;
    chunk.timestamp_ns = timestamp_ns;
    chunk.pos = *pos;
    chunk.bytes = stream.substr(*pos, rng->Between(1, max_size));
    *pos += chunk.bytes.size();
    chunks.push_back(std::move(chunk));
  }
  return chunks;
}

// Has some events arrive behind up to three of the events that followed them.
void Disorder(std::vector<Chunk>* chunks, Rng* rng) {
  for (size_t i = 0; i + 1 < chunks->size(); ++i) {
    if (rng->OneIn(3)) {
      const size_t later = std::min<size_t>(chunks->size() - 1, i + rng->Between(1, 3));
      std::swap((*chunks)[i], (*chunks)[later]);
    }
  }
}

// The events without the bytes of up to three places: the events that held them never arrive,
// or there are zeros in their place.
std::vector<Chunk> LoseSome(std::vector<Chunk> chunks, Rng* rng) {
  const size_t places = rng->Between(1, 3);
  for (size_t i = 0; i < places; ++i) {
    const message_type_t type = kSides[rng->Below(std::size(kSides))];
    const size_t size = StreamSize(chunks, type);
    if (size == 0) {
      continue;
    }
    const size_t begin = rng->Below(size);
    const size_t end = std::min<size_t>(size, begin + rng->Between(1, 64));
    chunks = rng->OneIn(2) ? Drop(chunks, type, begin, end) : Blank(chunks, type, begin, end);
  }
  return chunks;
}

// The events with one byte of the stream of a side changed.
std::vector<Chunk> WithByte(std::vector<Chunk> chunks, message_type_t type, size_t pos, char byte) {
  for (Chunk& chunk : chunks) {
    if (chunk.type == type && chunk.pos <= pos && pos < chunk.pos + chunk.bytes.size()) {
      chunk.bytes[pos - chunk.pos] = byte;
    }
  }
  return chunks;
}

// Where the frames of the messages of a side begin in the stream of the side.
std::vector<size_t> FrameStarts(const std::vector<Sent>& sent, message_type_t type) {
  std::vector<size_t> starts;
  size_t offset = 0;
  for (const Sent& message : sent) {
    if (message.type != type) {
      continue;
    }
    for (const FrameSpan& span : message.frame_spans) {
      starts.push_back(offset + span.begin);
    }
    offset += message.wire.size();
  }
  return starts;
}

// How many messages of a side end before the given position of the stream of the side.
size_t MessagesBefore(const std::vector<Sent>& sent, message_type_t type, size_t pos) {
  size_t end = 0;
  size_t messages = 0;
  for (const Sent& message : sent) {
    if (message.type != type) {
      continue;
    }
    end += message.wire.size();
    if (end > pos) {
      break;
    }
    ++messages;
  }
  return messages;
}

//-----------------------------------------------------------------------------
// Bytes that no peer sends
//-----------------------------------------------------------------------------

// Bytes that are no frames, with what looks like the header of a frame here and there.
std::string Noise(size_t size, message_type_t type, Rng* rng) {
  std::string noise;
  while (noise.size() < size) {
    WireFrame frame;
    frame.fin = rng->OneIn(2);
    frame.rsv = rng->OneIn(4) ? static_cast<uint8_t>(rng->Below(8)) : uint8_t{0};
    frame.opcode = rng->OneIn(4) ? static_cast<uint8_t>(rng->Below(16))
                                 : kOpcodes[rng->Below(std::size(kOpcodes))];
    // Most of the headers are masked the way the frames of the side are.
    if ((type == message_type_t::kRequest) != rng->OneIn(8)) {
      frame.masking_key = rng->Bytes(kMaskingKeySize);
    }
    frame.length = static_cast<WireFrame::Length>(rng->Below(3));
    // A length that the bytes behind the header may hold, or one that nothing holds.
    const uint64_t declared = rng->OneIn(3) ? rng->Next() >> rng->Below(64) : rng->Below(300);
    noise.append(EncodeHeader(frame, declared));
    noise.append(rng->Bytes(rng->Below(40)));
  }
  noise.resize(size);
  return noise;
}

enum class Change { kBitFlips, kInsertion, kDeletion, kDuplication, kTransposition };
constexpr Change kChanges[] = {Change::kBitFlips, Change::kInsertion, Change::kDeletion,
                               Change::kDuplication, Change::kTransposition};

// The bytes with one change at a random place.
std::string Changed(std::string_view bytes, Change change, Rng* rng) {
  std::string out(bytes);
  if (out.empty()) {
    return out;
  }
  const size_t begin = rng->Below(out.size());
  switch (change) {
    case Change::kBitFlips: {
      const size_t flips = rng->Between(1, 8);
      for (size_t i = 0; i < flips; ++i) {
        out[rng->Below(out.size())] ^= static_cast<char>(1U << rng->Below(8));
      }
      break;
    }
    case Change::kInsertion:
      out.insert(begin, rng->Bytes(rng->Between(1, 40)));
      break;
    case Change::kDeletion:
      out.erase(begin, rng->Between(1, 200));
      break;
    case Change::kDuplication:
      out.insert(begin, out.substr(begin, rng->Between(1, 200)));
      break;
    case Change::kTransposition: {
      // Two ranges that follow one another change places.
      const std::string first = out.substr(begin, rng->Between(1, 100));
      const std::string second = out.substr(begin + first.size(), rng->Between(1, 100));
      out.replace(begin, first.size() + second.size(), second + first);
      break;
    }
  }
  return out;
}

// A frame of a side. A client masks its frames (RFC 6455, section 5.1), here with the key of the
// examples of section 5.7.
WireFrame FrameOf(message_type_t type, uint8_t opcode, std::string_view payload, bool fin = true) {
  WireFrame frame;
  frame.fin = fin;
  frame.opcode = opcode;
  frame.payload = std::string(payload);
  if (type == message_type_t::kRequest) {
    frame.masking_key = std::string("\x37\xfa\x21\x3d", 4);
  }
  return frame;
}

std::string EncodeAll(const std::vector<WireFrame>& frames) {
  std::string bytes;
  for (const WireFrame& frame : frames) {
    bytes.append(Encode(frame));
  }
  return bytes;
}

// A message as the tracer is expected to show it, if all of it arrived in one event.
Sent Shown(message_type_t type, uint8_t opcode, std::string_view payload, size_t frames) {
  Sent sent;
  sent.type = type;
  sent.opcode = opcode;
  sent.payload = std::string(payload);
  sent.frames = frames;
  sent.wire_payload_size = payload.size();
  sent.timestamp_ns = kTimestampStepNs;
  return sent;
}

// Frames of one side that do not follow one another the way RFC 6455 asks for, and what the
// tracer makes of them. It follows a connection that goes on, so that it shows what it can.
struct Misuse {
  std::string name;
  std::vector<WireFrame> frames;
  // The messages that are shown, in the order of their records, and the errors that are counted.
  std::vector<Sent> shown;
  int errors = 0;
};

std::vector<Misuse> Misuses(message_type_t type) {
  const std::string normal_closure("\x03\xe8", 2);
  std::vector<Misuse> misuses;

  // Section 5.4: "The fragments of one message MUST NOT be interleaved between the fragments of
  // another message unless an extension has been negotiated that can interpret the
  // interleaving." The message that was not finished is given up.
  misuses.push_back({"a message inside a message",
                     {FrameOf(type, kOpText, "abc", false), FrameOf(type, kOpBinary, "def"),
                      FrameOf(type, kOpText, "ghi")},
                     {Shown(type, kOpBinary, "def", 1), Shown(type, kOpText, "ghi", 1)},
                     1});
  misuses.push_back({"a continuation without a message",
                     {FrameOf(type, kOpContinuation, "x"), FrameOf(type, kOpText, "y")},
                     {Shown(type, kOpText, "y", 1)},
                     1});
  // Section 5.4: "Control frames (see Section 5.5) MAY be injected in the middle of a fragmented
  // message." This is no misuse; the frames that follow are.
  misuses.push_back(
      {"control frames inside a message",
       {FrameOf(type, kOpText, "a", false), FrameOf(type, kOpPing, "p"),
        FrameOf(type, kOpContinuation, "b", false), FrameOf(type, kOpPong, "q"),
        FrameOf(type, kOpContinuation, "c")},
       {Shown(type, kOpPing, "p", 1), Shown(type, kOpPong, "q", 1), Shown(type, kOpText, "abc", 3)},
       0});
  // Section 5.5.1: "The application MUST NOT send any more data frames after sending a Close
  // frame."
  misuses.push_back({"a close inside a message",
                     {FrameOf(type, kOpText, "a", false), FrameOf(type, kOpClose, normal_closure),
                      FrameOf(type, kOpContinuation, "b")},
                     {Shown(type, kOpClose, normal_closure, 1), Shown(type, kOpText, "ab", 2)},
                     0});
  misuses.push_back({"frames after a close",
                     {FrameOf(type, kOpClose, normal_closure), FrameOf(type, kOpText, "late"),
                      FrameOf(type, kOpPing, "")},
                     {Shown(type, kOpClose, normal_closure, 1), Shown(type, kOpText, "late", 1),
                      Shown(type, kOpPing, "", 1)},
                     0});
  // Section 5.1: "a client MUST mask all frames that it sends to the server", and "A server MUST
  // NOT mask any frames that it sends to the client." What a frame of the wrong kind holds is
  // shown as it was sent, and never as it is masked.
  misuses.push_back({"frames that are masked the way the other side masks",
                     {FrameOf(Other(type), kOpText, "wrong"), FrameOf(Other(type), kOpPing, "way")},
                     {Shown(type, kOpText, "wrong", 1), Shown(type, kOpPing, "way", 1)},
                     0});
  return misuses;
}

struct NamedStream {
  std::string name;
  std::string bytes;
};

// The header of a frame that says that the payload has the given length, and the given number of
// bytes of the payload.
std::string DeclaredFrame(const WireFrame& frame, uint64_t declared, std::string_view payload) {
  return EncodeHeader(frame, declared) + Mask(payload, frame.masking_key);
}

// Streams of one side that hold what RFC 6455 forbids.
std::vector<NamedStream> ForbiddenStreams(message_type_t type, Rng* rng) {
  std::vector<NamedStream> streams;
  for (const Misuse& misuse : Misuses(type)) {
    streams.push_back({misuse.name, EncodeAll(misuse.frames)});
  }

  // Lengths that no payload follows, or little of one. Section 5.2 allows a length of up to
  // 63 bits: "the most significant bit MUST be 0".
  for (const uint64_t declared :
       {uint64_t{126}, uint64_t{0xffff}, uint64_t{0x10000}, uint64_t{1} << 31, uint64_t{1} << 32,
        uint64_t{1} << 40, uint64_t{1} << 62, (uint64_t{1} << 63) - 1, uint64_t{1} << 63,
        ~uint64_t{0}}) {
    for (const uint8_t opcode : {kOpText, kOpBinary, kOpContinuation}) {
      for (const size_t following : {0, 1, 300}) {
        WireFrame frame = FrameOf(type, opcode, "");
        frame.length = WireFrame::Length::k64Bits;
        frame.rsv = rng->OneIn(4) ? kRsv1 : uint8_t{0};
        streams.push_back({absl::StrCat("a length of ", declared, " and ", following,
                                        " bytes, opcode ", static_cast<int>(opcode)),
                           DeclaredFrame(frame, declared, rng->Bytes(following)) +
                               Encode(FrameOf(type, kOpText, "after"))});
      }
    }
  }

  // Frames without a payload of every opcode, with every combination of the reserved bits.
  // Section 5.2: RSV1, RSV2 and RSV3 "MUST be 0 unless an extension is negotiated that defines
  // meanings for non-zero values", and the opcodes 0x3 to 0x7 and 0xb to 0xf are reserved.
  for (int opcode = 0; opcode < 16; ++opcode) {
    std::vector<WireFrame> frames;
    for (int rsv = 0; rsv < 8; ++rsv) {
      for (const bool fin : {false, true}) {
        WireFrame frame = FrameOf(type, static_cast<uint8_t>(opcode), "", fin);
        frame.rsv = static_cast<uint8_t>(rsv);
        frames.push_back(frame);
      }
    }
    streams.push_back({absl::StrCat("empty frames of opcode ", opcode), EncodeAll(frames)});
  }

  // A control frame of every opcode, the reserved ones too, inside a message.
  for (int opcode = 0x8; opcode < 16; ++opcode) {
    streams.push_back({absl::StrCat("a control frame of opcode ", opcode, " inside a message"),
                       EncodeAll({FrameOf(type, kOpBinary, "begin", false),
                                  FrameOf(type, static_cast<uint8_t>(opcode), "control"),
                                  FrameOf(type, kOpContinuation, "end")})});
  }

  // Section 5.5: "All control frames MUST have a payload length of 125 bytes or less and MUST
  // NOT be fragmented."
  WireFrame long_ping = FrameOf(type, kOpPing, std::string(126, 'p'));
  streams.push_back({"a control frame of 126 bytes",
                     Encode(long_ping) + Encode(FrameOf(type, kOpText, "after"))});
  streams.push_back(
      {"a control frame in two frames",
       EncodeAll({FrameOf(type, kOpPing, "pi", false), FrameOf(type, kOpContinuation, "ng"),
                  FrameOf(type, kOpText, "after")})});

  // RFC 7692, section 6: "An endpoint MUST NOT set the "Per-Message Compressed" bit of control
  // frames and non-first fragments of a data message."
  WireFrame compressed_ping = FrameOf(type, kOpPing, "ping");
  compressed_ping.rsv = kRsv1;
  WireFrame compressed_continuation = FrameOf(type, kOpContinuation, "end");
  compressed_continuation.rsv = kRsv1;
  streams.push_back({"a compressed control frame and a compressed continuation",
                     EncodeAll({compressed_ping, FrameOf(type, kOpText, "begin", false),
                                compressed_continuation, FrameOf(type, kOpText, "after")})});

  // A message that is marked as compressed, and whose payload is no deflate stream.
  WireFrame not_deflated = FrameOf(type, kOpBinary, rng->Bytes(200));
  not_deflated.rsv = kRsv1;
  streams.push_back({"a compressed message that does not inflate",
                     EncodeAll({not_deflated, FrameOf(type, kOpText, "after")})});
  return streams;
}

//-----------------------------------------------------------------------------
// What the tracer promises for any bytes
//-----------------------------------------------------------------------------

::testing::AssertionResult CheckRecord(const Record& record, const Connection& conn,
                                       const Limits& limits) {
  const Message& msg = record.msg;
  const auto fail = [&record](std::string_view why) {
    return ::testing::AssertionFailure() << why << ":\n  " << Describe(record);
  };

  if (msg.type != message_type_t::kRequest && msg.type != message_type_t::kResponse) {
    return fail("a record of neither side");
  }
  if (record.subprotocol != conn.subprotocol || record.req_path != conn.path) {
    return fail("a record without the subprotocol and the path of its connection");
  }
  if (msg.removed && msg.payload != kRemovedCompressed && msg.payload != kRemovedIncomplete) {
    return fail("a payload that was removed, and that does not say why");
  }

  const size_t kept = KeptOn(conn, limits);
  if (IsChannelProtocol(conn)) {
    // The messages are taken for the streams of a command, with or without reconstruction.
    switch (record.kind) {
      case RecordKind::kExec:
        if (msg.payload.size() > conn.path.size()) {
          return fail("a command that is longer than the path that it is read from");
        }
        break;
      case RecordKind::kInput:
        if (msg.payload.size() > kMaxExecShownSize) {
          return fail("more input than the decoder buffers");
        }
        break;
      case RecordKind::kExit:
        if (msg.payload.size() > kept) {
          return fail("a status that is longer than the payload of a message");
        }
        break;
      default:
        return fail("a record that is not of a command");
    }
    if (msg.removed || record.output.size() > kMaxExecShownSize) {
      return fail("more output than the decoder buffers");
    }
    return ::testing::AssertionSuccess();
  }

  const bool spdy = absl::StartsWith(conn.subprotocol, "SPDY/3.1+");
  switch (record.kind) {
    case RecordKind::kFrame:
      if (!record.output.empty() || record.output_size != 0) {
        return fail("a message with an output");
      }
      break;
    case RecordKind::kCall:
      if (!limits.reconstruct || spdy || msg.removed) {
        return fail("a call where none is expected");
      }
      if (record.output.size() > kept || record.output.size() > record.output_size) {
        return fail("more of a response than the limit allows, or than the response has");
      }
      break;
    case RecordKind::kStream:
      // The headers of a stream are not read beyond kMaxSpdyHeadersSize, and no more is shown of
      // them than of a message.
      if (!limits.reconstruct || !spdy || msg.removed || !record.output.empty() ||
          msg.payload.size() > msg.payload_size ||
          msg.payload.size() > std::min(kMaxSpdyHeadersSize, kept)) {
        return fail("a stream that shows more headers than the limit allows, or than it has");
      }
      return ::testing::AssertionSuccess();
    case RecordKind::kData: {
      if (!limits.reconstruct || !spdy || msg.removed) {
        return fail("an exchange where none is expected");
      }
      const size_t limit = limits.reconstruction_limit;
      if (msg.payload.size() > std::min(limit, msg.payload_size) ||
          record.output.size() > std::min(limit, record.output_size) ||
          msg.payload_size + record.output_size == 0) {
        return fail("more of an exchange than the limit allows, or than the exchange has");
      }
      return ::testing::AssertionSuccess();
    }
    default:
      return fail("a record of a command on a connection that carries none");
  }

  // The record of a message, with or without the response to it.
  if (msg.opcode == Opcode::kContinuation || msg.fragments == 0) {
    return fail("a message without a first frame");
  }
  if (IsControl(msg.opcode) &&
      (msg.payload_size > kMaxControlPayloadSize || msg.fragments != 1 || msg.compressed)) {
    return fail("a control frame that is long, fragmented or compressed");
  }
  if (!limits.reconstruct && msg.compressed && (!msg.removed || conn.extensions.empty())) {
    return fail("a compressed message that is shown, or that no extension allows");
  }
  if (msg.removed) {
    return ::testing::AssertionSuccess();
  }
  if (msg.payload.size() > kept || msg.payload.size() > msg.payload_size) {
    return fail("more of a payload than the limit allows, or than the message has");
  }
  // A payload is cut only if it is longer than the limit.
  if (msg.payload_size <= kept && msg.payload.size() != msg.payload_size) {
    return fail("a payload that was cut below the limit");
  }
  return ::testing::AssertionSuccess();
}

// What is held against the tracer after any run: what its records hold, how many records and
// how many searches for a frame the bytes led to, and what it keeps of the messages that have
// not ended.
::testing::AssertionResult CheckRun(const std::vector<Record>& records, const Pipeline& pipeline,
                                    const Connection& conn, const Limits& limits,
                                    size_t input_size) {
  const size_t kept = KeptOn(conn, limits);
  for (const Record& record : records) {
    ::testing::AssertionResult result = CheckRecord(record, conn, limits);
    if (!result) {
      return result;
    }
  }
  // A frame has two bytes at least, and the records of what messages carry are made of the bytes
  // of the messages. A command that ran adds the records of its start and of its end.
  constexpr size_t kRecordsOfACommand = 4;
  if (records.size() > input_size + kRecordsOfACommand) {
    return ::testing::AssertionFailure()
           << records.size() << " records of " << input_size << " bytes";
  }
  // The parser goes on behind bytes that are no frame, at least one byte further.
  if (static_cast<size_t>(pipeline.invalid_frames()) > input_size) {
    return ::testing::AssertionFailure()
           << pipeline.invalid_frames() << " searches for a frame in " << input_size << " bytes";
  }

  const StateWrapper& state = pipeline.state();
  for (const DirectionState* direction : {&state.send, &state.recv}) {
    if (direction->partial.has_value() && direction->partial->msg.payload.size() > kept) {
      return ::testing::AssertionFailure()
             << "the tracer keeps " << direction->partial->msg.payload.size()
             << " bytes of a message that has not ended, and the limit is " << kept;
    }
    if (direction->control.has_value() &&
        direction->control->payload.size() > kMaxControlPayloadSize) {
      return ::testing::AssertionFailure()
             << "the tracer keeps " << direction->control->payload.size()
             << " bytes of a control frame that has not ended";
    }
    if (!direction->frame.payload.empty() || direction->masking_key.size() > kMaskingKeySize ||
        direction->uncaptured.size() > kMaxUncapturedRanges) {
      return ::testing::AssertionFailure()
             << "the tracer keeps the payload of a frame, a long masking key, or "
             << direction->uncaptured.size() << " ranges of bytes that were not captured";
    }
  }
  return ::testing::AssertionSuccess();
}

// Whether the records of a side begin with the records of the first messages of the side.
::testing::AssertionResult BeginsWith(const std::vector<Record>& records,
                                      const std::vector<Record>& expected, message_type_t type,
                                      size_t count) {
  const std::vector<std::string> lines = DescribeSide(records, type);
  const std::vector<std::string> expected_lines = DescribeSide(expected, type);
  for (size_t i = 0; i < count; ++i) {
    if (i >= lines.size() || lines[i] != expected_lines[i]) {
      return ::testing::AssertionFailure()
             << magic_enum::enum_name(type) << " side: record " << i << " of the first " << count
             << "\n  actual:   " << (i < lines.size() ? lines[i] : "(none)")
             << "\n  expected: " << expected_lines[i];
    }
  }
  return ::testing::AssertionSuccess();
}

// Parses the bytes of one side the way a stream of the tracer does (ParseFramesLoop() of
// event_parser.h, and DataStream::ProcessBytesToFrames()), in pieces of random sizes. Each step
// has to take at least one byte, or to end the work on the piece: the tracer has no other guard
// against a parser that stays where it is. The number of steps is then bounded by the number of
// bytes and of pieces. A search for a frame ends where the parser goes on, so that no byte is
// passed twice by it either.
::testing::AssertionResult ParserMakesProgress(const Connection& conn, message_type_t type,
                                               std::string_view stream, Rng* rng) {
  StateWrapper state;
  state.global.path = conn.path;
  state.global.subprotocol = conn.subprotocol;
  state.global.extensions = conn.extensions;

  std::string held;
  size_t steps = 0;
  size_t pieces = 0;
  size_t pos = 0;
  while (pos < stream.size()) {
    const size_t piece = std::min<size_t>(rng->Between(1, 700), stream.size() - pos);
    held.append(stream.substr(pos, piece));
    pos += piece;
    ++pieces;

    // Now and then the parser is told that some of the bytes were not captured.
    std::vector<std::pair<size_t, size_t>> uncaptured;
    if (rng->OneIn(4)) {
      const size_t begin = rng->Below(held.size());
      uncaptured.emplace_back(begin, std::min<size_t>(held.size(), begin + rng->Between(1, 9)));
    }
    HandleUncapturedRanges(type, &state, held.size(), uncaptured);

    std::string_view buf = held;
    while (!buf.empty()) {
      const size_t before = buf.size();
      Frame frame;
      ++steps;
      const ParseState parse_state = ParseFrame(type, &buf, &frame, &state);
      if (parse_state == ParseState::kNeedsMoreData) {
        break;
      }
      if (parse_state == ParseState::kInvalid) {
        const size_t boundary = FindFrameBoundary<Frame>(type, buf, 1, &state);
        if (boundary == std::string_view::npos) {
          // The stream drops the bytes that it has, and tells the parser how many they were.
          HandleStreamGap(type, &state, buf.size());
          buf = {};
          break;
        }
        if (boundary == 0 || boundary >= buf.size()) {
          return ::testing::AssertionFailure() << "a frame was found at " << boundary << " of "
                                               << buf.size() << " bytes, at step " << steps;
        }
        buf.remove_prefix(boundary);
        continue;
      }
      if (parse_state != ParseState::kSuccess && parse_state != ParseState::kIgnored) {
        return ::testing::AssertionFailure()
               << "the parser returned " << magic_enum::enum_name(parse_state);
      }
      if (buf.size() >= before) {
        return ::testing::AssertionFailure()
               << "the parser took no byte of " << before << " at step " << steps;
      }
      if (frame.payload.size() > before - buf.size()) {
        return ::testing::AssertionFailure()
               << "a frame holds " << frame.payload.size() << " bytes, and the parser took "
               << before - buf.size();
      }
    }
    held.erase(0, held.size() - buf.size());
  }

  if (steps > stream.size() + pieces) {
    return ::testing::AssertionFailure()
           << steps << " steps for " << stream.size() << " bytes in " << pieces << " pieces";
  }
  return ::testing::AssertionSuccess();
}

//-----------------------------------------------------------------------------
// Every kind of connection, with and without reconstruction, with two sets of limits
//-----------------------------------------------------------------------------

// How the tracer is given the bytes of a connection.
enum class Delivery {
  // One event for each side, and records at the end.
  kWhole,
  // Events of one byte, or of a few bytes if there are many, and records after each event.
  kSmallEvents,
  // Events of random sizes, and records now and then.
  kRandomCuts,
  // The same, with some events behind the ones that followed them.
  kOutOfOrder,
  // The same, with bytes that are missing or that were not captured.
  kWithLoss,
};
constexpr Delivery kDeliveries[] = {Delivery::kWhole, Delivery::kSmallEvents, Delivery::kRandomCuts,
                                    Delivery::kOutOfOrder, Delivery::kWithLoss};
// The ways in which all the bytes arrive, in their order.
constexpr Delivery kLosslessDeliveries[] = {Delivery::kWhole, Delivery::kSmallEvents,
                                            Delivery::kRandomCuts};

class RobustnessTest : public ::testing::TestWithParam<std::tuple<size_t, bool, bool>> {
 protected:
  RobustnessTest() : kind_(Kinds()[std::get<0>(GetParam())]) {}

  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = std::get<1>(GetParam());
    if (std::get<2>(GetParam())) {
      FLAGS_websocket_payload_limit_bytes = kTightPayloadLimit;
      FLAGS_websocket_reconstruction_limit_bytes = kTightReconstructionLimit;
    }
    limits_ = CurrentLimits();
  }

  // Whether each message of a session without what messages carry is one record.
  bool ShowsMessages() const { return kind_.content == Content::kCalls; }

  // Gives the tracer the streams in one way, and holds what it makes of them against what it
  // promises for any bytes.
  ::testing::AssertionResult Deliver(const Streams& streams, Delivery delivery, uint64_t seed,
                                     std::vector<Record>* records_out = nullptr,
                                     StateWrapper* state_out = nullptr) {
    Rng rng(seed);
    const size_t max_write = streams.size() <= 20000 ? rng.Between(1, 64) : rng.Between(500, 40000);
    Pipeline pipeline(kind_.conn);
    std::vector<Record> records;
    switch (delivery) {
      case Delivery::kWhole:
        records = pipeline.Run(Whole(streams), Pipeline::Processing::kAtTheEnd);
        break;
      case Delivery::kSmallEvents:
        records = pipeline.Run(
            CutEvery(Writes(streams, 4096, &rng), 1 + streams.size() / kMaxSmallEvents),
            Pipeline::Processing::kAfterEachEvent);
        break;
      case Delivery::kRandomCuts:
        records = pipeline.RunAtRandom(Writes(streams, max_write, &rng), rng.Between(1, 5), &rng);
        break;
      case Delivery::kOutOfOrder: {
        std::vector<Chunk> chunks = Writes(streams, max_write, &rng);
        Disorder(&chunks, &rng);
        records = pipeline.RunAtRandom(chunks, rng.Between(1, 5), &rng);
        break;
      }
      case Delivery::kWithLoss:
        records = pipeline.RunAtRandom(LoseSome(Writes(streams, max_write, &rng), &rng),
                                       rng.Between(1, 5), &rng);
        break;
    }

    ::testing::AssertionResult result =
        CheckRun(records, pipeline, kind_.conn, limits_, streams.size());
    if (records_out != nullptr) {
      *records_out = std::move(records);
    }
    if (state_out != nullptr) {
      *state_out = pipeline.state();
    }
    return result << " (" << magic_enum::enum_name(delivery) << ", seed " << seed << ")";
  }

  // The same for events that are given, with records made at the end or after each event.
  ::testing::AssertionResult Run(const std::vector<Chunk>& chunks, Pipeline::Processing processing,
                                 size_t input_size, std::vector<Record>* records) {
    Pipeline pipeline(kind_.conn);
    *records = pipeline.Run(chunks, processing);
    return CheckRun(*records, pipeline, kind_.conn, limits_, input_size);
  }

  gflags::FlagSaver flag_saver_;
  const Kind& kind_;
  Limits limits_;
};

TEST_P(RobustnessTest, BytesThatAreNoFrames) {
  constexpr uint64_t kSeeds = 3;
  for (const size_t size : {1, 2, 3, 7, 16, 100, 1000, 5000, 40000}) {
    for (const bool headers : {false, true}) {
      for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
        Rng rng(seed * 1000 + size);
        Streams streams;
        for (const message_type_t type : kSides) {
          *streams.mutable_of(type) = headers ? Noise(size, type, &rng) : rng.Bytes(size);
        }
        for (const Delivery delivery : kDeliveries) {
          ASSERT_TRUE(Deliver(streams, delivery, seed))
              << size << " bytes on each side, " << (headers ? "with" : "without")
              << " headers among them, seed " << seed;
        }
      }
    }
  }
}

TEST_P(RobustnessTest, TheParserMakesProgressOnAnyBytes) {
  constexpr uint64_t kSeeds = 20;
  constexpr size_t kSize = 4000;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    const Streams session = StreamsOf(SessionOf(kind_, seed, 6, 120, true));
    for (const message_type_t type : kSides) {
      const std::vector<NamedStream> streams = {
          {"random bytes", rng.Bytes(kSize)},
          {"bytes with headers among them", Noise(kSize, type, &rng)},
          {"a session", session.of(type)},
          {"a session with a change",
           Changed(session.of(type), kChanges[rng.Below(std::size(kChanges))], &rng)},
          {"a session of the other side", session.of(Other(type))},
      };
      for (const NamedStream& stream : streams) {
        ASSERT_TRUE(ParserMakesProgress(kind_.conn, type, stream.bytes, &rng))
            << stream.name << ", " << magic_enum::enum_name(type) << " side, seed " << seed;
      }
    }
  }
}

TEST_P(RobustnessTest, EveryBitFlipOfAShortSession) {
  for (const bool carried : {false, true}) {
    if (!carried && !ShowsMessages()) {
      continue;
    }
    const std::vector<Sent> sent = SessionOf(kind_, 7, 1, 12, carried);
    const std::vector<Chunk> whole = WholeWrites(sent);
    const std::vector<Record> expected = ExpectedRecords(sent, kind_.conn, limits_);
    const Streams streams = StreamsOf(sent);

    for (const message_type_t type : kSides) {
      const std::string& stream = streams.of(type);
      for (size_t pos = 0; pos < stream.size(); ++pos) {
        for (int bit = 0; bit < 8; ++bit) {
          const char byte = static_cast<char>(stream[pos] ^ (1 << bit));
          const std::string what = absl::StrCat(magic_enum::enum_name(type), " side, bit ", bit,
                                                " of byte ", pos, carried ? ", carried" : "");
          std::vector<Record> records;
          ASSERT_TRUE(Run(WithByte(whole, type, pos, byte), Pipeline::Processing::kAtTheEnd,
                          streams.size(), &records))
              << what;
          if (!carried) {
            // The other side is as it was sent, and so is what came before the bit.
            ASSERT_EQ(DescribeSide(records, Other(type)), DescribeSide(expected, Other(type)))
                << what;
            ASSERT_TRUE(BeginsWith(records, expected, type, MessagesBefore(sent, type, pos)))
                << what;
          }

          // Some of the flips are given to the tracer in the other ways too.
          const size_t flip = pos * 8 + bit;
          if (flip % 5 == 0) {
            std::string flipped = stream;
            flipped[pos] = byte;
            const Delivery delivery = kDeliveries[flip / 5 % std::size(kDeliveries)];
            ASSERT_TRUE(Deliver(With(streams, type, std::move(flipped)), delivery, flip)) << what;
          }
        }
      }
    }
  }
}

TEST_P(RobustnessTest, SessionsWithAChange) {
  constexpr uint64_t kSeeds = 8;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    const Streams streams = StreamsOf(SessionOf(kind_, seed, 6, 120, true));
    for (const Change change : kChanges) {
      Rng rng(seed * 100 + static_cast<uint64_t>(change));
      const message_type_t type = kSides[rng.Below(std::size(kSides))];
      // One change, or one on top of the other.
      std::string changed = Changed(streams.of(type), change, &rng);
      if (rng.OneIn(3)) {
        changed = Changed(changed, kChanges[rng.Below(std::size(kChanges))], &rng);
      }
      const Streams changed_streams = With(streams, type, std::move(changed));
      for (const Delivery delivery : kDeliveries) {
        ASSERT_TRUE(Deliver(changed_streams, delivery, seed))
            << magic_enum::enum_name(change) << " on the " << magic_enum::enum_name(type)
            << " side, seed " << seed;
      }
    }
  }
}

TEST_P(RobustnessTest, SessionsThatEndAtEveryByte) {
  for (const bool carried : {false, true}) {
    if (!carried && !ShowsMessages()) {
      continue;
    }
    const std::vector<Sent> sent = SessionOf(kind_, 3, 2, 24, carried);
    const std::vector<Chunk> whole = WholeWrites(sent);
    const std::vector<Record> expected = ExpectedRecords(sent, kind_.conn, limits_);

    for (const message_type_t type : kSides) {
      const size_t size = StreamSize(whole, type);
      for (size_t end = 0; end < size; ++end) {
        const std::vector<Chunk> chunks = Drop(whole, type, end, size);
        for (const Pipeline::Processing processing : kProcessings) {
          const std::string what = absl::StrCat(magic_enum::enum_name(type), " side ends after ",
                                                end, " bytes", carried ? ", carried" : "");
          std::vector<Record> records;
          ASSERT_TRUE(Run(chunks, processing, StreamSize(whole, Other(type)) + end, &records))
              << what;
          if (!carried) {
            // Nothing is shown that was not sent, and nothing is missing of what arrived.
            ASSERT_TRUE(SoundRecords(records, expected)) << what;
            ASSERT_EQ(DescribeSide(records, Other(type)), DescribeSide(expected, Other(type)))
                << what;
            ASSERT_TRUE(BeginsWith(records, expected, type, MessagesBefore(sent, type, end)))
                << what;
          }
        }
      }
    }
  }
}

TEST_P(RobustnessTest, TwoSessionsJoinedAtEveryByte) {
  const Streams first = StreamsOf(SessionOf(kind_, 5, 2, 24, true));
  const Streams second = StreamsOf(SessionOf(kind_, 6, 2, 24, true));
  Rng rng(1);
  for (const message_type_t type : kSides) {
    const std::string& head = first.of(type);
    const std::string& tail = second.of(type);
    for (size_t pos = 0; pos <= head.size(); ++pos) {
      // The second session goes on where the first one stopped, or anywhere.
      for (const size_t from : {std::min(pos, tail.size()), size_t{rng.Below(tail.size() + 1)}}) {
        const Streams joined = With(first, type, head.substr(0, pos) + tail.substr(from));
        const Delivery delivery =
            pos % 4 == 0 ? kDeliveries[pos / 4 % std::size(kDeliveries)] : Delivery::kWhole;
        ASSERT_TRUE(Deliver(joined, delivery, pos))
            << magic_enum::enum_name(type) << " side: " << pos
            << " bytes of one session, and another one from byte " << from;
      }
    }
  }
}

TEST_P(RobustnessTest, FramesThatNoPeerSends) {
  Rng rng(1);
  const Streams session = StreamsOf(SessionOf(kind_, 9, 1, 24, true));
  for (const message_type_t type : kSides) {
    uint64_t seed = 0;
    for (const NamedStream& stream : ForbiddenStreams(type, &rng)) {
      const std::string what =
          absl::StrCat(stream.name, ", ", magic_enum::enum_name(type), " side");
      Streams alone;
      *alone.mutable_of(type) = stream.bytes;
      for (const Delivery delivery : kDeliveries) {
        ASSERT_TRUE(Deliver(alone, delivery, ++seed)) << what;
      }
      // The same behind a session, while the other side goes on.
      const Streams behind = With(session, type, session.of(type) + stream.bytes);
      for (const Delivery delivery : {Delivery::kWhole, Delivery::kWithLoss}) {
        ASSERT_TRUE(Deliver(behind, delivery, ++seed)) << what << ", behind a session";
      }
    }
  }
}

TEST_P(RobustnessTest, ReservedBitsAndOpcodesInEveryFrame) {
  for (const bool carried : {false, true}) {
    if (!carried && !ShowsMessages()) {
      continue;
    }
    const std::vector<Sent> sent = SessionOf(kind_, 11, 2, 24, carried);
    const std::vector<Chunk> whole = WholeWrites(sent);
    const std::vector<Record> expected = ExpectedRecords(sent, kind_.conn, limits_);
    const Streams streams = StreamsOf(sent);

    for (const message_type_t type : kSides) {
      for (const size_t pos : FrameStarts(sent, type)) {
        const uint8_t first_byte = static_cast<uint8_t>(streams.of(type)[pos]);
        // The first byte with one more of the reserved bits, and with each reserved opcode
        // (RFC 6455, section 5.2).
        std::vector<uint8_t> first_bytes;
        for (const uint8_t rsv : {kRsv1, kRsv2, kRsv3}) {
          first_bytes.push_back(static_cast<uint8_t>(first_byte | (rsv << 4)));
        }
        for (int opcode = 0x3; opcode < 16; ++opcode) {
          if (opcode < 0x8 || opcode > 0xa) {
            first_bytes.push_back(static_cast<uint8_t>((first_byte & 0xf0) | opcode));
          }
        }

        for (const uint8_t byte : first_bytes) {
          const std::vector<Chunk> chunks = WithByte(whole, type, pos, static_cast<char>(byte));
          for (const Pipeline::Processing processing : kProcessings) {
            const std::string what =
                absl::StrCat(magic_enum::enum_name(type), " side, the frame at ", pos,
                             " begins with ", absl::Hex(byte), carried ? ", carried" : "");
            std::vector<Record> records;
            ASSERT_TRUE(Run(chunks, processing, streams.size(), &records)) << what;
            if (!carried) {
              ASSERT_EQ(DescribeSide(records, Other(type)), DescribeSide(expected, Other(type)))
                  << what;
              ASSERT_TRUE(BeginsWith(records, expected, type, MessagesBefore(sent, type, pos)))
                  << what;
            }
          }
        }
      }
    }
  }
}

TEST_P(RobustnessTest, ManyEmptyFrames) {
  constexpr size_t kFrames = 100000;
  for (const message_type_t type : kSides) {
    const std::string frame = Encode(FrameOf(type, kOpText, ""));
    Streams streams;
    streams.mutable_of(type)->reserve(kFrames * frame.size());
    for (size_t i = 0; i < kFrames; ++i) {
      streams.mutable_of(type)->append(frame);
    }

    for (const Delivery delivery : {Delivery::kWhole, Delivery::kRandomCuts, Delivery::kWithLoss}) {
      std::vector<Record> records;
      ASSERT_TRUE(Deliver(streams, delivery, 1, &records)) << magic_enum::enum_name(type);
      // Each frame is a message, and a message without a payload is nothing that a command
      // reads or writes.
      if (delivery != Delivery::kWithLoss) {
        ASSERT_EQ(records.size(), IsChannelProtocol(kind_.conn) ? 0 : kFrames)
            << magic_enum::enum_name(type) << " side, " << magic_enum::enum_name(delivery);
      }
    }
  }
}

TEST_P(RobustnessTest, ManyFragmentsOfOneMessage) {
  constexpr size_t kFragments = 100000;
  Rng rng(1);
  const std::string payload = rng.Text(kFragments);
  for (const message_type_t type : kSides) {
    Streams streams;
    std::string* stream = streams.mutable_of(type);
    for (size_t i = 0; i < kFragments; ++i) {
      stream->append(Encode(FrameOf(type, i == 0 ? kOpText : kOpContinuation, payload.substr(i, 1),
                                    i == kFragments - 1)));
    }

    for (const Delivery delivery : {Delivery::kWhole, Delivery::kRandomCuts, Delivery::kWithLoss}) {
      std::vector<Record> records;
      ASSERT_TRUE(Deliver(streams, delivery, 1, &records)) << magic_enum::enum_name(type);
      if (delivery == Delivery::kWithLoss || IsChannelProtocol(kind_.conn)) {
        continue;
      }
      // One message, of which the beginning is kept.
      ASSERT_EQ(records.size(), 1U) << magic_enum::enum_name(type);
      const Message& msg = records[0].msg;
      EXPECT_EQ(msg.type, type);
      EXPECT_EQ(msg.fragments, kFragments);
      EXPECT_EQ(msg.payload_size, kFragments);
      EXPECT_FALSE(msg.removed);
      EXPECT_EQ(msg.payload, payload.substr(0, limits_.kept())) << magic_enum::enum_name(type);
    }
  }
}

TEST_P(RobustnessTest, AMessageThatNeverEnds) {
  // The frames of a message that is ten times as long as what is kept of a reconstructed
  // message, without the last of them.
  const size_t size = 10 * limits_.reconstruction_limit + 1000;
  const size_t frame_size = size / 2000 + 1;
  const size_t kept = KeptOn(kind_.conn, limits_);
  Rng rng(1);
  const std::string payload = rng.Text(size);

  for (const bool compressed : {false, true}) {
    if (compressed && kind_.conn.extensions.empty()) {
      continue;
    }
    for (const message_type_t type : kSides) {
      const Deflater::Options deflate = DeflateOptions(kind_.conn, type);
      // The size of the payloads of the frames, for which a compressed message is deflated once
      // more than it is sent.
      const size_t wire_size = compressed ? Deflater(deflate).Deflate(payload).size() : size;
      Shape shape;
      shape.compressed = compressed;
      shape.frame_sizes.assign(wire_size / frame_size + 1, frame_size);
      const Sent sent = Endpoint(type, deflate, 1).Message(kOpText, payload, shape);
      ASSERT_EQ(sent.wire_payload_size, wire_size);

      Streams streams;
      *streams.mutable_of(type) = sent.wire.substr(0, sent.frame_spans.back().begin);
      for (const Delivery delivery : kLosslessDeliveries) {
        const std::string what =
            absl::StrCat(magic_enum::enum_name(type), " side, ", magic_enum::enum_name(delivery),
                         compressed ? ", compressed" : "");
        std::vector<Record> records;
        StateWrapper state;
        ASSERT_TRUE(Deliver(streams, delivery, 1, &records, &state)) << what;
        // A command begins with the first message that ends, and no message ends here.
        ASSERT_TRUE(records.empty()) << what << ": " << records.size() << " records";

        const DirectionState& direction =
            type == message_type_t::kRequest ? state.send : state.recv;
        ASSERT_TRUE(direction.partial.has_value()) << what;
        const PartialMessage& partial = direction.partial.value();
        EXPECT_EQ(partial.wire_size, wire_size) << what;
        EXPECT_EQ(partial.msg.fragments, sent.frames - 1) << what;
        EXPECT_LE(partial.msg.payload.size(), kept) << what;
        if (!compressed) {
          EXPECT_EQ(partial.msg.payload, payload.substr(0, kept)) << what;
        } else if (limits_.reconstruct) {
          // What is inflated so far is the beginning of the message.
          EXPECT_TRUE(partial.inflating) << what;
          EXPECT_LE(partial.inflated_size, size) << what;
          EXPECT_EQ(partial.msg.payload.size(), std::min(kept, partial.inflated_size)) << what;
          EXPECT_TRUE(absl::StartsWith(payload, partial.msg.payload)) << what;
        } else {
          EXPECT_TRUE(partial.msg.payload.empty()) << what;
        }
      }
    }
  }
}

std::string CaseName(const ::testing::TestParamInfo<std::tuple<size_t, bool, bool>>& info) {
  return absl::StrCat(Kinds()[std::get<0>(info.param)].name,
                      std::get<1>(info.param) ? "_reconstructed" : "_as_frames",
                      std::get<2>(info.param) ? "_tight_limits" : "_default_limits");
}

INSTANTIATE_TEST_SUITE_P(Kinds, RobustnessTest,
                         ::testing::Combine(::testing::Range<size_t>(0, kKinds), ::testing::Bool(),
                                            ::testing::Bool()),
                         CaseName);

TEST(RobustnessKindsTest, AllKindsAreRun) { EXPECT_EQ(Kinds().size(), kKinds); }

//-----------------------------------------------------------------------------
// Frames of which the bytes leave no doubt, on a connection without a subprotocol
//-----------------------------------------------------------------------------

class ForbiddenFramesTest : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = GetParam();
    limits_ = CurrentLimits();
  }

  // The events of one write of a side.
  static std::vector<Chunk> OneWrite(message_type_t type, std::string wire) {
    Sent write;
    write.type = type;
    write.wire = std::move(wire);
    write.timestamp_ns = kTimestampStepNs;
    return WholeWrites({write});
  }

  gflags::FlagSaver flag_saver_;
  const Connection conn_{};
  Limits limits_;
};

TEST_P(ForbiddenFramesTest, FramesThatDoNotFollowOneAnother) {
  for (const message_type_t type : kSides) {
    for (const Misuse& misuse : Misuses(type)) {
      const std::vector<Chunk> write = OneWrite(type, EncodeAll(misuse.frames));
      const std::vector<Record> expected = FrameRecords(misuse.shown, conn_, limits_);
      // In one event, and a byte at a time.
      for (const std::vector<Chunk>& chunks : {write, CutEvery(write, 1)}) {
        Pipeline pipeline(conn_);
        const std::vector<Record> records =
            pipeline.Run(chunks, Pipeline::Processing::kAfterEachEvent);
        const std::string what = absl::StrCat(misuse.name, ", ", magic_enum::enum_name(type),
                                              " side, ", chunks.size(), " events");
        ASSERT_TRUE(SameRecords(records, expected)) << what;
        EXPECT_EQ(pipeline.error_count(), misuse.errors) << what;
        EXPECT_EQ(pipeline.invalid_frames(), 0) << what;
      }
    }
  }
}

TEST_P(ForbiddenFramesTest, LengthsWithoutTheirPayloads) {
  Rng rng(1);
  for (const message_type_t type : kSides) {
    for (const uint64_t declared :
         {uint64_t{126}, uint64_t{0xffff}, uint64_t{0x10000}, uint64_t{1} << 31, uint64_t{1} << 32,
          uint64_t{1} << 40, uint64_t{1} << 62, (uint64_t{1} << 63) - 1}) {
      // The record of a message is made once the part of its payload arrived that is kept.
      const size_t kept = std::min<uint64_t>(declared, limits_.kept());
      for (const size_t following : {size_t{0}, size_t{1}, kept - 1, kept, kept + 1}) {
        // No more than the payload: what follows a frame that is whole is the next frame.
        if (following > declared) {
          continue;
        }
        const std::string payload = rng.Text(following);
        WireFrame frame = FrameOf(type, kOpText, "");
        frame.length = WireFrame::Length::k64Bits;
        std::string wire = DeclaredFrame(frame, declared, payload);

        std::vector<Record> expected;
        if (following >= kept) {
          Record record =
              FrameRecord(Shown(type, kOpText, payload.substr(0, kept), 1), conn_, limits_);
          record.msg.payload_size = declared;
          expected.push_back(record);
          // What follows is the rest of the payload, whatever it looks like.
          constexpr size_t kFrameSize = 32;
          if (following + kFrameSize <= declared) {
            wire.append(Encode(FrameOf(type, kOpText, "inside")));
          }
        }

        const std::vector<Chunk> write = OneWrite(type, wire);
        for (const std::vector<Chunk>& chunks : {write, CutEvery(write, 997)}) {
          Pipeline pipeline(conn_);
          const std::vector<Record> records =
              pipeline.Run(chunks, Pipeline::Processing::kAfterEachEvent);
          const std::string what =
              absl::StrCat(magic_enum::enum_name(type), " side, a length of ", declared, " and ",
                           following, " bytes, ", chunks.size(), " events");
          ASSERT_TRUE(SameRecords(records, expected)) << what;
          EXPECT_EQ(pipeline.error_count(), 0) << what;
          EXPECT_EQ(pipeline.invalid_frames(), 0) << what;
        }
      }
    }

    // RFC 6455, section 5.2: "the most significant bit MUST be 0".
    for (const uint64_t declared : {uint64_t{1} << 63, ~uint64_t{0}}) {
      WireFrame frame = FrameOf(type, kOpText, "");
      frame.length = WireFrame::Length::k64Bits;
      Pipeline pipeline(conn_);
      const std::vector<Record> records =
          pipeline.Run(OneWrite(type, DeclaredFrame(frame, declared, rng.Text(40))));
      EXPECT_TRUE(records.empty()) << "a length of " << declared;
      EXPECT_GE(pipeline.invalid_frames(), 1) << "a length of " << declared;
    }
  }
}

// RFC 6455, section 5.2, on the length of a payload: "the minimal number of bytes MUST be used to
// encode the length". The tracer reads a length that is written in more bytes all the same, and
// must then know as well which bytes of the frame are its payload.
TEST_P(ForbiddenFramesTest, ZerosInThePayloadWhateverTheFormOfTheLength) {
  Rng rng(1);
  for (const message_type_t type : kSides) {
    for (const WireFrame::Length length :
         {WireFrame::Length::kShortest, WireFrame::Length::k16Bits, WireFrame::Length::k64Bits}) {
      for (const size_t size : {1, 5, 125, 2000}) {
        WireFrame frame = FrameOf(type, kOpBinary, rng.Text(size));
        frame.length = length;
        Sent hit = Shown(type, kOpBinary, frame.payload, 1);
        hit.wire = Encode(frame);
        Sent after = Shown(type, kOpText, "after", 1);
        after.wire = Encode(FrameOf(type, kOpText, "after"));
        after.timestamp_ns = 2 * kTimestampStepNs;
        const std::vector<Chunk> whole = WholeWrites({hit, after});

        // The bytes of the payload that are kept, and the ones around the last of them.
        const size_t payload_begin = hit.wire.size() - size;
        const size_t kept = std::min(size, limits_.kept());
        std::vector<size_t> offsets;
        for (size_t offset = 0; offset < std::min<size_t>(size, 130); ++offset) {
          offsets.push_back(offset);
        }
        for (const size_t offset : {kept - 1, kept, kept + 1, size - 1}) {
          if (offset < size) {
            offsets.push_back(offset);
          }
        }

        for (const size_t offset : offsets) {
          for (const size_t lost : {size_t{1}, size - offset}) {
            const std::vector<Chunk> chunks =
                Blank(whole, type, payload_begin + offset, payload_begin + offset + lost);
            // A message is shown unless bytes are missing of what is kept of it.
            Record first = FrameRecord(hit, conn_, limits_);
            if (offset < kept) {
              first.msg.payload = std::string(kRemovedIncomplete);
              first.msg.removed = true;
            }
            const std::vector<Record> expected = {first, FrameRecord(after, conn_, limits_)};
            for (const Pipeline::Processing processing : kProcessings) {
              Pipeline pipeline(conn_);
              ASSERT_TRUE(SameRecords(pipeline.Run(chunks, processing), expected))
                  << magic_enum::enum_name(type) << " side, a length in the form "
                  << magic_enum::enum_name(length) << ", " << lost << " bytes from " << offset
                  << " of " << size << " were not captured";
            }
          }
        }
      }
    }
  }
}

// The place among the messages of a side of the one whose payload holds all the bytes from one
// position of the stream of the side up to another one, if there is such a message.
std::optional<size_t> MessageWithPayloadAround(const std::vector<Sent>& sent, message_type_t type,
                                               size_t begin, size_t end) {
  size_t offset = 0;
  size_t index = 0;
  for (const Sent& message : sent) {
    if (message.type != type) {
      continue;
    }
    for (const FrameSpan& span : message.frame_spans) {
      if (offset + span.payload <= begin && end <= offset + span.end) {
        return index;
      }
    }
    offset += message.wire.size();
    ++index;
  }
  return std::nullopt;
}

// Bytes are lost in the middle of a stream of messages whose payloads are random bytes.
//
// If the lost bytes are all of the payload of one frame, the header of that frame said where the
// frame ends, and the tracer is still there: the message of that frame is the only one that is
// not shown.
//
// If a header was among the lost bytes, the tracer has to find where the next frame starts, among
// bytes that can be the payload of the frame that was cut, and payloads of random bytes hold
// places that read like headers. A record can then show bytes that were not sent as a message.
// How often that happens is measured and logged here, and no rate is asked for; what must hold is
// that the other side is as it was sent, that what arrived before the lost bytes is shown, and
// that every record keeps the promises that hold for any bytes.
TEST_P(ForbiddenFramesTest, FalseFramesAfterLostEventsAreCounted) {
  constexpr uint64_t kSeeds = 1000;
  constexpr size_t kMessages = 16;
  for (const message_type_t type : kSides) {
    size_t runs_that_lost_a_header = 0;
    size_t runs_with_false_records = 0;
    size_t false_records = 0;
    size_t true_records_after_the_loss = 0;
    for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
      Rng rng(seed);
      Session session(conn_, seed);
      for (size_t i = 0; i < kMessages; ++i) {
        session.Send(type, kOpBinary, rng.Bytes(rng.Between(1, 300)));
        if (i % 4 == 0) {
          session.Send(Other(type), kOpText, rng.Text(rng.Between(1, 60)));
        }
      }
      const std::vector<Sent>& sent = session.sent();
      const std::vector<Record> expected = FrameRecords(sent, conn_, limits_);
      const std::vector<Chunk> whole = WholeWrites(sent);

      // No more is lost than a few events hold, and the last byte of the stream arrives.
      const size_t size = StreamSize(whole, type);
      const size_t begin = rng.Between(size / 4, size / 2);
      const size_t end = std::min<size_t>(size - 1, begin + rng.Between(1, 400));
      const std::string what = absl::StrCat("seed ", seed, ": ", magic_enum::enum_name(type),
                                            " side, bytes ", begin, " to ", end);

      Pipeline pipeline(conn_);
      const std::vector<Record> records = pipeline.Run(Drop(whole, type, begin, end));
      ASSERT_TRUE(
          CheckRun(records, pipeline, conn_, limits_, StreamSize(whole, Other(type)) + size))
          << what;
      ASSERT_EQ(DescribeSide(records, Other(type)), DescribeSide(expected, Other(type))) << what;
      const size_t before = MessagesBefore(sent, type, begin);
      ASSERT_TRUE(BeginsWith(records, expected, type, before)) << what;

      const std::optional<size_t> hit = MessageWithPayloadAround(sent, type, begin, end);
      if (hit.has_value()) {
        // All of each payload is kept here, so that the lost bytes are missing from a record.
        std::vector<Record> side;
        for (const Record& record : expected) {
          if (record.msg.type == type) {
            side.push_back(record);
          }
        }
        side[hit.value()].msg.payload = std::string(kRemovedIncomplete);
        side[hit.value()].msg.removed = true;
        ASSERT_EQ(DescribeSide(records, type), DescribeSide(side, type))
            << what << ", which are all of the payload of message " << hit.value();
        continue;
      }

      ++runs_that_lost_a_header;
      const std::vector<std::string> sent_lines = DescribeSide(expected, type);
      const std::set<std::string> sent_set(sent_lines.begin(), sent_lines.end());
      size_t shown = 0;
      size_t not_sent = 0;
      for (const Record& record : records) {
        if (record.msg.type != type || record.msg.removed) {
          continue;
        }
        ++shown;
        not_sent += sent_set.count(Describe(record)) == 0 ? 1 : 0;
      }
      runs_with_false_records += not_sent > 0 ? 1 : 0;
      false_records += not_sent;
      true_records_after_the_loss += shown - not_sent - before;
    }

    const std::string side(magic_enum::enum_name(type));
    LOG(INFO) << "WebSocket records after lost events in binary payloads: side=" << side
              << " reconstruct=" << GetParam() << " runs=" << kSeeds
              << " runs_that_lost_a_header=" << runs_that_lost_a_header
              << " runs_with_false_records=" << runs_with_false_records
              << " false_records=" << false_records
              << " true_records_after_the_loss=" << true_records_after_the_loss;
    RecordProperty(absl::StrCat("runs_", side), static_cast<int>(kSeeds));
    RecordProperty(absl::StrCat("runs_that_lost_a_header_", side),
                   static_cast<int>(runs_that_lost_a_header));
    RecordProperty(absl::StrCat("runs_with_false_records_", side),
                   static_cast<int>(runs_with_false_records));
    RecordProperty(absl::StrCat("false_records_", side), static_cast<int>(false_records));
    RecordProperty(absl::StrCat("true_records_after_the_loss_", side),
                   static_cast<int>(true_records_after_the_loss));
  }
}

std::string ReconstructionName(const ::testing::TestParamInfo<bool>& info) {
  return info.param ? "reconstructed" : "as_frames";
}

INSTANTIATE_TEST_SUITE_P(Reconstruction, ForbiddenFramesTest, ::testing::Bool(),
                         ReconstructionName);

// A command is sent a tar archive in which an entry announces a long name for the file after it
// (the type 'L' of GNU tar) and has no bytes. The record of what the command was sent lists the
// files of the archive: such an entry hides none of them, and gives none of them the bytes of
// another file for a name.
TEST(HostileArchiveTest, AnEntryForALongNameWithoutBytes) {
  constexpr size_t kBlockSize = 512;
  constexpr size_t kTypeOffset = 156;
  constexpr size_t kEventSize = 700;
  Connection conn;
  conn.path =
      "/api/v1/namespaces/default/pods/web/exec?command=tar&command=xf&command=-&stdin=true";
  conn.subprotocol = "v5.channel.k8s.io";

  // A file of an archive: its header and its bytes, up to the end of a block.
  const auto file = [](std::string_view name, std::string_view content) {
    std::string entry = TarHeader(name, content.size()) + std::string(content);
    entry.resize((entry.size() + kBlockSize - 1) / kBlockSize * kBlockSize, '\0');
    return entry;
  };
  std::string long_name = TarHeader("././@LongLink", 0);
  long_name[kTypeOffset] = 'L';
  // Two blocks of zeros end an archive.
  const std::string archive = long_name + file("etc/first", "the bytes of the first file") +
                              file("etc/second", "the bytes of the second file") +
                              std::string(2 * kBlockSize, '\0');

  for (const Pipeline::Processing processing : kProcessings) {
    Session session(conn);
    session.Request(kOpBinary, Channel(kStdinChannel, archive));
    Pipeline pipeline(conn);
    std::string input;
    for (const Record& record :
         pipeline.Run(CutEvery(WholeWrites(session.sent()), kEventSize), processing)) {
      if (record.kind == RecordKind::kInput) {
        input.append(record.msg.payload);
      }
    }
    EXPECT_TRUE(absl::StrContains(input, "etc/first")) << input;
    EXPECT_TRUE(absl::StrContains(input, "etc/second")) << input;
  }
}

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
