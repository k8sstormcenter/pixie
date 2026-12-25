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
#include <functional>
#include <map>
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
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/spdy_writer.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

// Holds the tracer to its limits. A record shows as much of a message as the flags say, for
// every pair of --websocket_payload_limit_bytes and --websocket_reconstruction_limit_bytes, with
// and without --stirling_websocket_reconstruct_messages. A request and an exchange wait for as
// long as they are said to, to the nanosecond. And the tracer holds no more for a connection
// than a bound that follows from the limits, whatever the peers send and for however long: each
// bound is written as a formula where it is checked.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr message_type_t kSides[] = {message_type_t::kRequest, message_type_t::kResponse};
constexpr Pipeline::Processing kProcessings[] = {Pipeline::Processing::kAtTheEnd,
                                                 Pipeline::Processing::kAfterEachEvent};

constexpr size_t kKiB = 1024;
constexpr size_t kMiB = 1024 * 1024;

// The values that the two limits are given: none, the smallest ones, the sizes at which the
// header of a frame changes its form (RFC 6455, section 5.2), the defaults, and large ones.
constexpr uint32_t kPayloadLimits[] = {0, 1, 2, 125, 126, 1024, 65535, 65536, 1024 * 1024};
constexpr uint32_t kReconstructionLimits[] = {0, 1, 1024, 65536, 256 * 1024, 4 * 1024 * 1024};

// The limits of the tracer that no flag sets.
//
// A compressed message, and content that an application compressed itself, is not inflated
// beyond this (kMaxInflatedSize of inflation_allowance.h).
constexpr size_t kMaxInflatedSize = 64 * kMiB;
// The requests that wait for their responses: how many they are, how large their payloads are
// together, and how long one waits (kMaxPendingCalls, kMaxPendingBytes and kMaxPendingNs of
// call_decoder.cc).
constexpr size_t kMaxPendingCalls = 128;
constexpr size_t kMaxPendingBytes = kMiB;
constexpr uint64_t kMaxPendingNs = 30ULL * 1000 * 1000 * 1000;
// The streams of a SPDY connection: how many are followed, how much their exchanges hold
// together, how long an exchange waits for more, and how often that is looked at (kMaxStreams,
// kMaxKeptBytes, kMaxExchangeNs and kFlushPeriodNs of spdy_decoder.cc).
constexpr size_t kMaxStreams = 256;
constexpr size_t kMaxKeptBytes = kMiB;
constexpr uint64_t kMaxExchangeNs = 30ULL * 1000 * 1000 * 1000;
constexpr uint64_t kFlushPeriodNs = 1000ULL * 1000 * 1000;
// The headers of a SPDY stream are not shown if they inflate to more than this (kMaxHeadersSize
// of spdy_reader.cc).
constexpr size_t kMaxSpdyHeadersSize = 64 * kKiB;
// What the decoder of a command buffers of a stream, and what it keeps of an archive: a block,
// the first bytes of a file, and a long name (kMaxBufferedOutput, kTarBlockSize, kTarHeadSize and
// kTarMaxLongName of k8s_exec.cc).
constexpr size_t kMaxBufferedOutput = 4096;
constexpr size_t kTarBlockSize = 512;
constexpr size_t kTarHeadSize = 64;
constexpr size_t kTarMaxLongName = 4096;
// What a record of a command shows of an input or of an output: what is buffered of the stream,
// a list of the files of an archive of the same size, and the line that says that the archive
// was cut ("[TRUNCATED]\n").
constexpr size_t kMaxExecShownSize = 2 * kMaxBufferedOutput + 12;
// The longest payload of a control frame (RFC 6455, section 5.5).
constexpr size_t kMaxControlPayloadSize = 125;
// A stream of the tracer holds no more ranges of bytes that were not captured than this
// (DataStream::kMaxUncapturedRanges).
constexpr size_t kMaxUncapturedRanges = 64;
// The bytes of one event (MAX_MSG_SIZE of the BPF program).
constexpr size_t kMaxEventSize = 30720;

constexpr uint64_t kTimestampStepNs = 1000;

// The channels of the Kubernetes channel protocols (k8s.io/apimachinery/pkg/util/remotecommand).
constexpr uint8_t kStdinChannel = 0;
constexpr uint8_t kStdoutChannel = 1;
constexpr uint8_t kStderrChannel = 2;

//-----------------------------------------------------------------------------
// Connections
//-----------------------------------------------------------------------------

Connection Conn(std::string path, std::string subprotocol, std::string extensions) {
  Connection conn;
  conn.path = std::move(path);
  conn.subprotocol = std::move(subprotocol);
  conn.extensions = std::move(extensions);
  return conn;
}

Connection PlainConn() { return Conn("/socket", "", ""); }

// Each side deflates a message with what the messages before it left in its window.
Connection DeflateConn() { return Conn("/socket", "", "permessage-deflate"); }

// Each side deflates each message on its own.
Connection NoTakeoverConn() {
  return Conn("/socket", "",
              "permessage-deflate; client_no_context_takeover; server_no_context_takeover");
}

Connection SpdyConn() {
  return Conn("/api/v1/namespaces/default/pods/web/portforward", "SPDY/3.1+portforward.k8s.io", "");
}

// A shell on a terminal.
Connection TerminalConn() {
  return Conn("/api/v1/namespaces/default/pods/web/exec?command=sh&stdin=true&stdout=true&tty=true",
              "v5.channel.k8s.io", "");
}

// A command that reads an archive and writes one, as a copy of files does.
Connection ArchiveConn() {
  return Conn(
      "/api/v1/namespaces/default/pods/web/exec?command=tar&command=xf&command=-&stdin=true",
      "v4.channel.k8s.io", "");
}

// Whether the tracer takes the messages of a connection for the streams of a command.
bool IsChannelProtocol(const Connection& conn) {
  return absl::EndsWith(conn.subprotocol, "channel.k8s.io") &&
         !absl::EndsWith(conn.subprotocol, "base64.channel.k8s.io");
}

bool IsSpdy(const Connection& conn) { return absl::StartsWith(conn.subprotocol, "SPDY/3.1+"); }

// How much of the payload of a message the tracer keeps on a connection:
//   without reconstruction, --websocket_payload_limit_bytes;
//   with it, the larger of that and --websocket_reconstruction_limit_bytes;
//   and on a connection of a Kubernetes channel protocol, 64 KiB in the place of
//   --websocket_payload_limit_bytes.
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

// Text of the given size. It is the same text for the same size, and it is made once.
const std::string& TextOf(size_t size) {
  static std::map<size_t, std::string>* texts = new std::map<size_t, std::string>();
  auto it = texts->find(size);
  if (it == texts->end()) {
    Rng rng(size + 1);
    it = texts->emplace(size, rng.Text(size)).first;
  }
  return it->second;
}

Shape Compressed() {
  Shape shape;
  shape.compressed = true;
  return shape;
}

// A message in six frames: one of a byte, short ones and long ones. A frame is empty if the
// payload ends before it.
Shape InFrames(size_t size, bool compressed) {
  Shape shape;
  shape.compressed = compressed;
  shape.frame_sizes = {1, size / 3, kMaxControlPayloadSize, kMaxControlPayloadSize + 1, size / 4};
  return shape;
}

// A frame of a side. A client masks its frames (RFC 6455, section 5.1), here with the key of the
// examples of section 5.7.
WireFrame FrameOf(message_type_t type, uint8_t opcode, std::string_view payload) {
  WireFrame frame;
  frame.opcode = opcode;
  frame.payload = std::string(payload);
  if (type == message_type_t::kRequest) {
    frame.masking_key = std::string("\x37\xfa\x21\x3d", 4);
  }
  return frame;
}

// A message of one frame, as it is sent and as the tracer is expected to show it.
Sent OneFrame(message_type_t type, uint8_t opcode, std::string_view payload,
              uint64_t timestamp_ns) {
  Sent sent;
  sent.type = type;
  sent.opcode = opcode;
  sent.payload = std::string(payload);
  sent.wire = Encode(FrameOf(type, opcode, payload));
  sent.frames = 1;
  sent.wire_payload_size = payload.size();
  sent.timestamp_ns = timestamp_ns;
  return sent;
}

// A number of 32 bits with its most significant byte first.
std::string BigEndian32(uint32_t value) {
  std::string bytes;
  for (int shift = 24; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<char>((value >> shift) & 0xff));
  }
  return bytes;
}

// The checksum of RFC 1950, section 8.2. The two sums are reduced after as many bytes as they
// can take without overflowing 32 bits.
uint32_t Adler32(std::string_view bytes) {
  constexpr uint32_t kBase = 65521;
  constexpr size_t kBytesBeforeOverflow = 5552;
  uint32_t s1 = 1;
  uint32_t s2 = 0;
  for (size_t begin = 0; begin < bytes.size(); begin += kBytesBeforeOverflow) {
    for (const char byte : bytes.substr(begin, kBytesBeforeOverflow)) {
      s1 += static_cast<uint8_t>(byte);
      s2 += s1;
    }
    s1 %= kBase;
    s2 %= kBase;
  }
  return (s2 << 16) | s1;
}

// The bytes as a zlib stream (RFC 1950): content that an application compressed itself.
std::string ZlibStream(std::string_view plain) {
  Deflater::Options options;
  options.final_blocks = true;
  // The deflater ends the stream, and adds the byte that a sender of compressed messages puts
  // behind a block that is marked as the last one. That byte is no part of the stream.
  std::string deflated = Deflater(options).Deflate(plain);
  deflated.pop_back();
  // Deflate with a window of 32 KiB, and no dictionary (section 2.2).
  std::string stream("\x78\x01", 2);
  stream.append(deflated);
  stream.append(BigEndian32(Adler32(plain)));
  return stream;
}

// The payload of a message of a Kubernetes channel protocol: the channel, and its bytes.
std::string Channel(uint8_t channel, std::string_view data) {
  return std::string(1, static_cast<char>(channel)) + std::string(data);
}

// The block of a tar archive that comes before the bytes of an entry: the name, the mode, the
// size and the type of the entry, and the word that the ustar format is known by, at the places
// of the format.
std::string TarHeader(std::string_view name, size_t size, char type) {
  std::string block(kTarBlockSize, '\0');
  block.replace(0, name.size(), name);
  block.replace(100, 7, "0000644");
  block.replace(124, 11, absl::StrFormat("%011o", size));
  block[156] = type;
  block.replace(257, 5, "ustar");
  return block;
}

// An entry of a tar archive: its header and its bytes, up to the end of a block. The type 'L'
// is an entry whose bytes are the name of the file that follows, where that name is too long
// for a header.
std::string TarEntry(std::string_view name, std::string_view content, char type = '0') {
  std::string entry = TarHeader(name, content.size(), type) + std::string(content);
  entry.resize((entry.size() + kTarBlockSize - 1) / kTarBlockSize * kTarBlockSize, '\0');
  return entry;
}

//-----------------------------------------------------------------------------
// What the tracer is expected to show
//-----------------------------------------------------------------------------

void Append(std::vector<Record> more, std::vector<Record>* records) {
  for (Record& record : more) {
    records->push_back(std::move(record));
  }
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

// A record that is made of what messages carry.
Record CarriedRecord(RecordKind kind, const Connection& conn, message_type_t type,
                     uint64_t timestamp_ns, size_t frames, std::string payload, size_t payload_size,
                     std::string output = "", size_t output_size = 0) {
  Record record;
  record.kind = kind;
  record.subprotocol = conn.subprotocol;
  record.req_path = conn.path;
  record.msg.timestamp_ns = timestamp_ns;
  record.msg.type = type;
  record.msg.opcode = Opcode::kBinary;
  record.msg.fragments = frames;
  record.msg.payload = std::move(payload);
  record.msg.payload_size = payload_size;
  record.output = std::move(output);
  record.output_size = output_size;
  return record;
}

// How much a record may show of what was sent, and of what was answered.
size_t PayloadBound(const Record& record, const Connection& conn, const Limits& limits) {
  switch (record.kind) {
    case RecordKind::kExec:
      // The command, which is read from the path.
      return conn.path.size();
    case RecordKind::kInput:
      return kMaxExecShownSize;
    case RecordKind::kStream:
      // The headers of the stream, which are not read beyond kMaxSpdyHeadersSize.
      return std::min(kMaxSpdyHeadersSize, KeptOn(conn, limits));
    case RecordKind::kData:
      return limits.reconstruction_limit;
    case RecordKind::kFrame:
    case RecordKind::kCall:
    case RecordKind::kExit:
      break;
  }
  return KeptOn(conn, limits);
}

size_t OutputBound(const Record& record, const Connection& conn, const Limits& limits) {
  switch (record.kind) {
    case RecordKind::kExec:
    case RecordKind::kInput:
    case RecordKind::kExit:
      return kMaxExecShownSize;
    case RecordKind::kData:
      return limits.reconstruction_limit;
    case RecordKind::kCall:
      return KeptOn(conn, limits);
    case RecordKind::kFrame:
    case RecordKind::kStream:
      break;
  }
  return 0;
}

// Whether a record shows no more than the limits allow.
::testing::AssertionResult CheckShown(const Record& record, const Connection& conn,
                                      const Limits& limits) {
  const Message& msg = record.msg;
  if (msg.removed) {
    if (msg.payload == kRemovedCompressed || msg.payload == kRemovedIncomplete) {
      return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "a payload that was removed, and that does not say why:\n  " << Describe(record);
  }
  if (msg.payload.size() > PayloadBound(record, conn, limits) ||
      record.output.size() > OutputBound(record, conn, limits)) {
    return ::testing::AssertionFailure()
           << "a record shows more than " << PayloadBound(record, conn, limits) << " and "
           << OutputBound(record, conn, limits) << " bytes:\n  " << Describe(record);
  }
  return ::testing::AssertionSuccess();
}

//-----------------------------------------------------------------------------
// What the tracer holds
//-----------------------------------------------------------------------------

// What the decoder of a command may hold: the line that is typed; the line that waits for its
// output, with the two characters that can end it; what the command wrote and what it was sent;
// and for each of these two as an archive: a block, the long name of a file, the name and the
// first bytes of a file, and the list of the files.
constexpr size_t kMaxExecStateBytes =
    kMaxBufferedOutput + (kMaxBufferedOutput + 2) + 2 * kMaxBufferedOutput +
    2 * (kTarBlockSize + 2 * kTarMaxLongName + kTarHeadSize + kMaxBufferedOutput);

// The size of the strings and of the containers of the state of a connection. The masking key
// of a frame is four bytes or none, and is not counted, and neither is the inflater of a
// direction, whose window has 32 KiB whatever it is given (RFC 1951, section 2). What decodes
// the messages is private, and is measured by the records that it gives out when the connection
// is closed.
size_t HeldBytes(const StateWrapper& state) {
  const State& global = state.global;
  size_t bytes = global.path.size() + global.subprotocol.size() + global.extensions.size();

  const ExecState& exec = global.exec;
  bytes += exec.line.size() + exec.output.size() + exec.stdin_data.size();
  if (exec.pending.has_value()) {
    bytes += exec.pending->line.size();
  }
  for (const TarStream* tar : {&exec.stdout_tar, &exec.stdin_tar}) {
    bytes += tar->held.size() + tar->next_name.size() + tar->manifest.size();
    if (tar->entry.has_value()) {
      bytes += tar->entry->name.size() + tar->entry->head.size();
    }
  }

  for (const DirectionState* direction : {&state.send, &state.recv}) {
    bytes += direction->frame.payload.size();
    bytes += direction->uncaptured.size() * sizeof(std::pair<size_t, size_t>);
    if (direction->partial.has_value()) {
      bytes += direction->partial->msg.payload.size();
    }
    if (direction->control.has_value()) {
      bytes += direction->control->payload.size();
    }
  }
  return bytes;
}

// The bound on HeldBytes(): what the two sides agreed on, the state of a command, and for each
// direction a message up to what is kept of one, a control frame, and the ranges of bytes that
// were not captured.
size_t MaxHeldBytes(const Connection& conn, const Limits& limits) {
  return conn.path.size() + conn.subprotocol.size() + conn.extensions.size() + kMaxExecStateBytes +
         2 * (KeptOn(conn, limits) + kMaxControlPayloadSize +
              kMaxUncapturedRanges * sizeof(std::pair<size_t, size_t>));
}

// Holds each string and each container of the state of a connection against its own bound.
::testing::AssertionResult CheckState(const StateWrapper& state, const Connection& conn,
                                      const Limits& limits) {
  const auto fail = [](std::string_view what, size_t size, size_t bound) {
    return ::testing::AssertionFailure()
           << "the tracer holds " << size << " bytes of " << what << ", and the bound is " << bound;
  };
  const auto check = [&fail](std::string_view what, size_t size,
                             size_t bound) -> ::testing::AssertionResult {
    if (size > bound) {
      return fail(what, size, bound);
    }
    return ::testing::AssertionSuccess();
  };

  // What the two sides agreed on is as it was.
  const State& global = state.global;
  if (global.path != conn.path || global.subprotocol != conn.subprotocol ||
      global.extensions != conn.extensions) {
    return ::testing::AssertionFailure() << "what the sides agreed on has changed";
  }

  const size_t kept = KeptOn(conn, limits);
  for (const DirectionState* direction : {&state.send, &state.recv}) {
    // Of the frame that a direction is in the middle of, the header is kept, and counters.
    ::testing::AssertionResult result =
        check("the payload of a frame", direction->frame.payload.size(), 0);
    if (result) {
      result = check("a masking key", direction->masking_key.size(), kMaskingKeySize);
    }
    if (result) {
      result = check("ranges of bytes that were not captured, in ranges",
                     direction->uncaptured.size(), kMaxUncapturedRanges);
    }
    // No more is kept of a message that has not ended than of one that has.
    if (result && direction->partial.has_value()) {
      result = check("a message that has not ended", direction->partial->msg.payload.size(), kept);
    }
    if (result && direction->control.has_value()) {
      result = check("a control frame that has not ended", direction->control->payload.size(),
                     kMaxControlPayloadSize);
    }
    if (!result) {
      return result;
    }
  }

  const ExecState& exec = global.exec;
  ::testing::AssertionResult result =
      check("a line that is typed", exec.line.size(), kMaxBufferedOutput);
  if (result) {
    result = check("the output of a command", exec.output.size(), kMaxBufferedOutput);
  }
  if (result) {
    result = check("the input of a command", exec.stdin_data.size(), kMaxBufferedOutput);
  }
  if (result && exec.pending.has_value()) {
    result = check("a line that waits for its output", exec.pending->line.size(),
                   kMaxBufferedOutput + 2);
  }
  for (const TarStream* tar : {&exec.stdout_tar, &exec.stdin_tar}) {
    if (result) {
      result = check("a block of an archive", tar->held.size(), kTarBlockSize);
    }
    if (result) {
      result = check("a long name of an archive", tar->next_name.size(), kTarMaxLongName);
    }
    if (result) {
      result =
          check("the list of the files of an archive", tar->manifest.size(), kMaxBufferedOutput);
    }
    if (result && tar->entry.has_value()) {
      result = check("the name of a file of an archive", tar->entry->name.size(), kTarMaxLongName);
    }
    if (result && tar->entry.has_value()) {
      result =
          check("the first bytes of a file of an archive", tar->entry->head.size(), kTarHeadSize);
    }
  }
  return result;
}

// Whether the tracer is in the middle of nothing, and found nothing wrong: as it is after
// messages that all ended.
::testing::AssertionResult AtRest(const Pipeline& pipeline) {
  const StateWrapper& state = pipeline.state();
  for (const DirectionState* direction : {&state.send, &state.recv}) {
    if (direction->partial.has_value() || direction->control.has_value() || direction->keep != 0 ||
        direction->skip != 0) {
      return ::testing::AssertionFailure()
             << "the tracer is in the middle of a frame or of a message";
    }
  }
  if (pipeline.error_count() != 0 || pipeline.invalid_frames() != 0) {
    return ::testing::AssertionFailure()
           << "the tracer counted " << pipeline.error_count() << " errors and "
           << pipeline.invalid_frames() << " searches for a frame";
  }
  return ::testing::AssertionSuccess();
}

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
// The flags
//-----------------------------------------------------------------------------

// The sizes of messages that tell whether a limit is kept: none, a few bytes, and for each of
// the limits a byte less, as much, and a byte more.
std::vector<size_t> SizesAround(const std::vector<size_t>& limits) {
  std::set<size_t> sizes = {0, 1, 2, 3};
  for (const size_t limit : limits) {
    if (limit > 0) {
      sizes.insert(limit - 1);
    }
    sizes.insert(limit);
    sizes.insert(limit + 1);
  }
  return std::vector<size_t>(sizes.begin(), sizes.end());
}

class LimitsTest : public ::testing::TestWithParam<std::tuple<size_t, size_t, bool>> {
 protected:
  void SetUp() override {
    FLAGS_websocket_payload_limit_bytes = kPayloadLimits[std::get<0>(GetParam())];
    FLAGS_websocket_reconstruction_limit_bytes = kReconstructionLimits[std::get<1>(GetParam())];
    FLAGS_stirling_websocket_reconstruct_messages = std::get<2>(GetParam());
    limits_ = CurrentLimits();
  }

  // Gives the tracer the messages in one iteration, and in events as the BPF program sends them
  // over some iterations, and compares the records with the expected ones.
  ::testing::AssertionResult Shows(const Connection& conn, const std::vector<Sent>& sent,
                                   const std::vector<Record>& expected) {
    const std::vector<Chunk> writes = WholeWrites(sent);
    Rng rng(1);
    for (const bool in_events : {false, true}) {
      // Records are made after one event in three.
      constexpr uint64_t kEventsToAnIteration = 3;
      Pipeline pipeline(conn);
      const std::vector<Record> records =
          in_events
              ? pipeline.RunAtRandom(CutEvery(writes, kMaxEventSize), kEventsToAnIteration, &rng)
              : pipeline.Run(writes);
      ::testing::AssertionResult result = SameRecords(records, expected);
      if (result) {
        result = AtRest(pipeline);
      }
      if (!result) {
        return result << (in_events ? " (in events)" : " (in one iteration)");
      }
    }
    return ::testing::AssertionSuccess();
  }

  gflags::FlagSaver flag_saver_;
  Limits limits_;
};

// A record shows the first bytes of a message up to the limit, and says how long the message
// is. Without reconstruction, a compressed message is not shown, whatever the limits are; with
// it, the limit counts the bytes of the message as it is after it was inflated.
TEST_P(LimitsTest, MessagesAroundTheLimits) {
  const Connection conn = DeflateConn();
  Rng rng(1);
  for (const size_t size : SizesAround({limits_.payload_limit, limits_.reconstruction_limit})) {
    const std::string& payload = TextOf(size);
    Session session(conn);
    for (const bool compressed : {false, true}) {
      for (const bool in_frames : {false, true}) {
        const message_type_t type = kSides[rng.Below(std::size(kSides))];
        const uint8_t opcode = rng.OneIn(2) ? kOpBinary : kOpText;
        session.Send(
            type, opcode, payload,
            in_frames ? InFrames(size, compressed) : (compressed ? Compressed() : Shape()));
      }
    }
    // A control frame is cut like any other payload.
    session.Request(kOpPing, TextOf(kMaxControlPayloadSize));
    session.Response(kOpPong, TextOf(kMaxControlPayloadSize));
    session.Response(kOpClose, std::string("\x03\xe8", 2));

    ASSERT_TRUE(Shows(conn, session.sent(), ExpectedRecords(session.sent(), conn, limits_)))
        << "messages of " << size << " bytes";
  }
}

// No more is kept of a message whose last frame has not arrived than of one that ended. The
// bound is KeptOn(): the limit for payloads, or the limit of reconstruction if that is larger
// and messages are reconstructed, and 64 KiB in the place of the limit for payloads if the
// messages are those of a command.
TEST_P(LimitsTest, AMessageThatHasNotEnded) {
  constexpr size_t kBeyond = 1000;
  for (const Connection& conn : {PlainConn(), TerminalConn()}) {
    const size_t kept = KeptOn(conn, limits_);
    const std::string& payload = TextOf(kept + kBeyond);
    for (const message_type_t type : kSides) {
      // Two frames hold more than is kept, and the frame that ends the message never arrives.
      Shape shape;
      shape.frame_sizes = {kept / 2, kept - kept / 2 + kBeyond / 2};
      Session session(conn);
      session.Send(type, kOpBinary, payload, shape);
      Sent sent = session.sent().back();
      sent.wire.resize(sent.frame_spans.back().begin);

      const std::string what = absl::StrCat(magic_enum::enum_name(type), " side, subprotocol \"",
                                            conn.subprotocol, "\"");
      Pipeline pipeline(conn);
      for (const Chunk& chunk : CutEvery(WholeWrites({sent}), kMaxEventSize)) {
        pipeline.Add(chunk);
        pipeline.Process();
        ASSERT_TRUE(CheckState(pipeline.state(), conn, limits_)) << what;
      }
      const DirectionState& direction =
          type == message_type_t::kRequest ? pipeline.state().send : pipeline.state().recv;
      ASSERT_TRUE(direction.partial.has_value()) << what;
      EXPECT_EQ(direction.partial->msg.payload, payload.substr(0, kept)) << what;
      EXPECT_EQ(direction.partial->wire_size, kept + kBeyond / 2) << what;
    }
  }
}

// With reconstruction, the response to a request is the output of the record of the request, up
// to what is kept of a message.
TEST_P(LimitsTest, ResponsesAroundTheLimit) {
  // A request is only known for one if its id and its method are kept, and a response if its
  // id is and its result begins.
  constexpr size_t kMinKept = 64;
  const size_t kept = limits_.kept();
  if (!limits_.reconstruct || kept < kMinKept) {
    return;
  }

  const Connection conn = PlainConn();
  Session session(conn);
  std::vector<Record> expected;
  uint64_t id = 0;
  for (const size_t size : {kept - 1, kept, kept + 1}) {
    ++id;
    session.Request(kOpText, absl::StrCat("{\"id\":", id, ",\"method\":\"get\"}"));
    Record call = FrameRecord(session.sent().back(), conn, limits_);

    // A response of the given size.
    const std::string head = absl::StrCat("{\"id\":", id, ",\"result\":{\"text\":\"");
    const std::string tail = "\"}}";
    const std::string response = absl::StrCat(head, TextOf(size - head.size() - tail.size()), tail);
    ASSERT_EQ(response.size(), size);
    session.Response(kOpText, response);

    call.kind = RecordKind::kCall;
    call.output = response.substr(0, kept);
    call.output_size = response.size();
    expected.push_back(call);
  }
  EXPECT_TRUE(Shows(conn, session.sent(), expected));
}

// With reconstruction, content that an application compressed itself is shown as it is after it
// was inflated, up to what is kept of a message: the larger of the two limits. It is only
// inflated if all of it was kept.
TEST_P(LimitsTest, CompressedContentAroundTheLimit) {
  if (!limits_.reconstruct) {
    return;
  }
  const size_t kept = limits_.kept();
  const Connection conn = PlainConn();
  Session session(conn);
  std::vector<Record> expected;
  for (const size_t size : SizesAround({kept, limits_.reconstruction_limit})) {
    const std::string& plain = TextOf(size);
    session.Response(kOpBinary, ZlibStream(plain));
    const Sent& sent = session.sent().back();

    Record record = FrameRecord(sent, conn, limits_);
    if (sent.payload.size() <= kept) {
      record.msg.payload = plain.substr(0, kept);
      record.msg.payload_size = plain.size();
      record.msg.compressed = true;
    }
    expected.push_back(record);
  }
  EXPECT_TRUE(Shows(conn, session.sent(), expected));
}

// With reconstruction, what a side sends on a SPDY stream is shown up to the limit of
// reconstruction. The message that carries it is cut first, like any message.
TEST_P(LimitsTest, SpdyDataAroundTheLimit) {
  // The frames that open a stream and that end one have to be kept whole.
  constexpr size_t kMinKept = 1024;
  constexpr uint32_t kCancel = 5;
  const size_t kept = limits_.kept();
  if (!limits_.reconstruct || kept < kMinKept) {
    return;
  }

  const size_t limit = limits_.reconstruction_limit;
  const Connection conn = SpdyConn();
  const std::string headers = "port: 80\nstreamtype: data";
  spdy::Writer client;
  Session session(conn);
  std::vector<Record> expected;
  uint32_t stream_id = 1;
  for (const size_t size : SizesAround({limit})) {
    if (size == 0) {
      continue;
    }
    session.Request(kOpBinary,
                    client.SynStream(stream_id, {{"port", "80"}, {"streamtype", "data"}}));
    expected.push_back(CarriedRecord(RecordKind::kStream, conn, message_type_t::kRequest,
                                     session.sent().back().timestamp_ns, 1, headers,
                                     headers.size()));

    const std::string& data = TextOf(size);
    session.Request(kOpBinary, spdy::DataFrame(stream_id, data));
    // What is kept of the message holds the header of the data frame, and the data behind it.
    const size_t shown = std::min({size, limit, kept - spdy::kFrameHeaderSize});
    expected.push_back(CarriedRecord(RecordKind::kData, conn, message_type_t::kRequest,
                                     session.sent().back().timestamp_ns, 1, data.substr(0, shown),
                                     size));

    // The stream ends, so that its record is made before the next stream begins.
    session.Request(kOpBinary, spdy::RstStreamFrame(stream_id, kCancel));
    stream_id += 2;
  }
  EXPECT_TRUE(Shows(conn, session.sent(), expected));
}

// With reconstruction, the record of a SPDY stream shows the headers that the stream was opened
// with. These are deflated in the frame that opens the stream, so that a short frame can stand
// for long headers. The record shows no more of them than a record shows of a message.
TEST_P(LimitsTest, SpdyHeadersAroundTheLimit) {
  // The frame that opens a stream has to be kept whole.
  constexpr size_t kMinKept = 1024;
  const size_t kept = limits_.kept();
  // Headers that inflate to more than kMaxSpdyHeadersSize are not read, whatever the limits are.
  // The headers of this test stay well below that.
  if (!limits_.reconstruct || kept < kMinKept || 2 * kept > kMaxSpdyHeadersSize) {
    return;
  }

  const Connection conn = SpdyConn();
  const std::string start = "port: 80\nx: ";
  for (const size_t size : {kept - 1, kept, kept + 1}) {
    // The same character many times deflates to a few bytes.
    const std::string value(size - start.size(), 'x');
    spdy::Writer client;
    Session session(conn);
    session.Request(kOpBinary, client.SynStream(1, {{"port", "80"}, {"x", value}}));
    const Sent& sent = session.sent().back();
    ASSERT_LE(sent.payload.size(), kept / 2);

    Pipeline pipeline(conn);
    const std::vector<Record> records = pipeline.Run(WholeWrites(session.sent()));
    ASSERT_EQ(records.size(), 1U) << "headers of " << size << " bytes";
    EXPECT_TRUE(CheckShown(records.front(), conn, limits_))
        << "headers of " << size << " bytes in a frame of " << sent.payload.size();
    if (size <= kept) {
      EXPECT_TRUE(
          SameRecords(records, {CarriedRecord(RecordKind::kStream, conn, message_type_t::kRequest,
                                              sent.timestamp_ns, 1, start + value, size)}))
          << "headers of " << size << " bytes";
    }
  }
}

std::string LimitsName(const ::testing::TestParamInfo<std::tuple<size_t, size_t, bool>>& info) {
  return absl::StrCat("payload_", kPayloadLimits[std::get<0>(info.param)], "_reconstruction_",
                      kReconstructionLimits[std::get<1>(info.param)],
                      std::get<2>(info.param) ? "_reconstructed" : "_as_frames");
}

INSTANTIATE_TEST_SUITE_P(
    Flags, LimitsTest,
    ::testing::Combine(::testing::Range<size_t>(0, std::size(kPayloadLimits)),
                       ::testing::Range<size_t>(0, std::size(kReconstructionLimits)),
                       ::testing::Bool()),
    LimitsName);

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
// How long a request and an exchange wait
//-----------------------------------------------------------------------------

class WaitingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = true;
    limits_ = CurrentLimits();
  }

  // Gives the tracer the messages at their times, in one iteration and in one for each message,
  // and compares the records with the expected ones.
  ::testing::AssertionResult Shows(const Connection& conn, const std::vector<Sent>& sent,
                                   const std::vector<Record>& expected) {
    for (const Pipeline::Processing processing : kProcessings) {
      Pipeline pipeline(conn);
      ::testing::AssertionResult result =
          SameRecords(pipeline.Run(WholeWrites(sent), processing), expected);
      if (!result) {
        return result << " (" << magic_enum::enum_name(processing) << ")";
      }
    }
    return ::testing::AssertionSuccess();
  }

  // The time of the first message of a session.
  static constexpr uint64_t kStartNs = 5ULL * 1000 * 1000 * 1000;

  gflags::FlagSaver flag_saver_;
  Limits limits_;
};

// A request waits for its response for 30 seconds of the time of the messages. A message that
// is later than that ends the wait: the request becomes a record of its own, and so does a
// response that comes after it.
TEST_F(WaitingTest, ARequestWaitsForItsResponse) {
  struct Case {
    std::string name;
    // When the client sends another message, if it does, and when the server responds: how long
    // after the request.
    uint64_t note_ns;
    uint64_t response_ns;
    // Whether the response is the output of the record of the request.
    bool call;
  };
  const std::vector<Case> cases = {
      {"the response comes a nanosecond before the time is up", 0, kMaxPendingNs - 1, true},
      {"the response comes when the time is up", 0, kMaxPendingNs, true},
      {"the response comes a nanosecond late", 0, kMaxPendingNs + 1, false},
      {"another message and the response come when the time is up", kMaxPendingNs, kMaxPendingNs,
       true},
      {"another message comes in time, and the response a nanosecond late", kMaxPendingNs,
       kMaxPendingNs + 1, false},
      {"another message comes a nanosecond late, and the response with it", kMaxPendingNs + 1,
       kMaxPendingNs + 1, false},
  };

  const Connection conn = PlainConn();
  for (const Case& c : cases) {
    const bool note = c.note_ns != 0;
    Session session(conn);
    session.Request(kOpText, "{\"id\":1,\"method\":\"get\"}");
    if (note) {
      session.Request(kOpText, "note");
    }
    session.Response(kOpText, "{\"id\":1,\"result\":\"done\"}");
    std::vector<Sent> sent = session.sent();
    sent.front().timestamp_ns = kStartNs;
    if (note) {
      sent[1].timestamp_ns = kStartNs + c.note_ns;
    }
    sent.back().timestamp_ns = kStartNs + c.response_ns;

    const std::vector<Record> frames = FrameRecords(sent, conn, limits_);
    std::vector<Record> expected;
    if (c.call) {
      Record call = frames.front();
      call.kind = RecordKind::kCall;
      call.output = sent.back().payload;
      call.output_size = sent.back().payload.size();
      // The record of a call is made when its response arrives.
      if (note) {
        expected.push_back(frames[1]);
      }
      expected.push_back(call);
    } else {
      // The record of the request is made when the first message arrives that is too late.
      const bool ended_by_note = note && c.note_ns > kMaxPendingNs;
      if (note && !ended_by_note) {
        expected.push_back(frames[1]);
      }
      expected.push_back(frames.front());
      if (ended_by_note) {
        expected.push_back(frames[1]);
      }
      expected.push_back(frames.back());
    }
    EXPECT_TRUE(Shows(conn, sent, expected)) << c.name;
  }
}

// What the sides send on a SPDY stream is one exchange for 30 seconds of the time of the
// messages. What comes later than that begins the next exchange.
TEST_F(WaitingTest, AnExchangeWaitsForMore) {
  const Connection conn = SpdyConn();
  const std::string headers = "port: 80\nstreamtype: data";
  for (const message_type_t type : kSides) {
    for (const uint64_t later_ns : {kMaxExchangeNs - 1, kMaxExchangeNs, kMaxExchangeNs + 1}) {
      // The client opens a stream and sends on it, and then the given side sends.
      spdy::Writer client;
      Session session(conn);
      session.Request(kOpBinary, client.SynStream(1, {{"port", "80"}, {"streamtype", "data"}}) +
                                     spdy::DataFrame(1, "abc"));
      session.Send(type, kOpBinary, spdy::DataFrame(1, "def"));
      std::vector<Sent> sent = session.sent();
      sent[0].timestamp_ns = kStartNs;
      sent[1].timestamp_ns = kStartNs + later_ns;

      const message_type_t client_side = message_type_t::kRequest;
      std::vector<Record> expected = {CarriedRecord(RecordKind::kStream, conn, client_side,
                                                    kStartNs, 1, headers, headers.size())};
      const bool same_exchange = later_ns <= kMaxExchangeNs;
      if (same_exchange && type == client_side) {
        expected.push_back(
            CarriedRecord(RecordKind::kData, conn, client_side, kStartNs, 2, "abcdef", 6));
      } else if (same_exchange) {
        expected.push_back(
            CarriedRecord(RecordKind::kData, conn, client_side, kStartNs, 1, "abc", 3, "def", 3));
      } else {
        expected.push_back(
            CarriedRecord(RecordKind::kData, conn, client_side, kStartNs, 1, "abc", 3));
        // The exchange that the later message begins, with the side that sent it.
        expected.push_back(
            type == client_side
                ? CarriedRecord(RecordKind::kData, conn, type, kStartNs + later_ns, 1, "def", 3)
                : CarriedRecord(RecordKind::kData, conn, type, kStartNs + later_ns, 1, "", 0, "def",
                                3));
      }
      EXPECT_TRUE(Shows(conn, sent, expected))
          << "the " << magic_enum::enum_name(type) << " side sends " << later_ns
          << " ns after the exchange began";
    }
  }
}

// How long the exchanges waited is looked at when a binary message arrives, and no more than
// once in a second of the time of the messages. An exchange can so go on for up to a second
// longer than it waits.
TEST_F(WaitingTest, ExchangesAreLookedAtOnceASecond) {
  const Connection conn = SpdyConn();
  const std::string headers = "port: 80\nstreamtype: data";
  const message_type_t client_side = message_type_t::kRequest;
  for (const uint64_t last_ns : {kFlushPeriodNs - 1, kFlushPeriodNs}) {
    // The second message comes when the time of the exchange is up, which is looked at then,
    // and the third one the given time after it.
    spdy::Writer client;
    Session session(conn);
    session.Request(kOpBinary, client.SynStream(1, {{"port", "80"}, {"streamtype", "data"}}) +
                                   spdy::DataFrame(1, "abc"));
    session.Request(kOpBinary, spdy::DataFrame(1, "def"));
    session.Request(kOpBinary, spdy::DataFrame(1, "ghi"));
    std::vector<Sent> sent = session.sent();
    sent[0].timestamp_ns = kStartNs;
    sent[1].timestamp_ns = kStartNs + kMaxExchangeNs;
    sent[2].timestamp_ns = kStartNs + kMaxExchangeNs + last_ns;

    std::vector<Record> expected = {CarriedRecord(RecordKind::kStream, conn, client_side, kStartNs,
                                                  1, headers, headers.size())};
    if (last_ns < kFlushPeriodNs) {
      expected.push_back(
          CarriedRecord(RecordKind::kData, conn, client_side, kStartNs, 3, "abcdefghi", 9));
    } else {
      expected.push_back(
          CarriedRecord(RecordKind::kData, conn, client_side, kStartNs, 2, "abcdef", 6));
      expected.push_back(
          CarriedRecord(RecordKind::kData, conn, client_side, sent[2].timestamp_ns, 1, "ghi", 3));
    }
    EXPECT_TRUE(Shows(conn, sent, expected))
        << "the last message comes " << last_ns << " ns after the one before it";
  }
}

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
// What the tracer holds after the worst that peers can send
//-----------------------------------------------------------------------------

// A message whose last frame never arrives, `scale` times ten times as long as what is kept of
// a message. A compressed one has empty frames at its end, where its payload ended before them.
std::vector<Sent> NeverEndingMessage(const Connection& conn, size_t scale, bool compressed) {
  constexpr size_t kFrameSize = 20000;
  const size_t size = scale * 10 * KeptOn(conn, CurrentLimits());
  Shape shape;
  shape.compressed = compressed;
  // The frames before the last one hold all of the payload, and the last one is left out.
  shape.frame_sizes.assign(size / kFrameSize + 1, kFrameSize);
  Session session(conn);
  session.Request(kOpText, TextOf(size), shape);
  std::vector<Sent> sent = session.sent();
  sent.back().wire.resize(sent.back().frame_spans.back().begin);
  return sent;
}

std::vector<Sent> NeverEndingPlainMessage(const Connection& conn, size_t scale) {
  return NeverEndingMessage(conn, scale, false);
}

std::vector<Sent> NeverEndingCompressedMessage(const Connection& conn, size_t scale) {
  return NeverEndingMessage(conn, scale, true);
}

// Requests that get no response, `scale` times 10000 of them. Their ids have the same number of
// digits, so that the requests have the same size.
std::vector<Sent> PendingCalls(const Connection& conn, size_t scale) {
  constexpr size_t kFirstId = 1000000;
  Session session(conn);
  for (size_t i = 0; i < scale * 10000; ++i) {
    session.Request(kOpText,
                    absl::StrCat("{\"id\":", kFirstId + i, ",\"method\":\"watch\",\"params\":\"",
                                 TextOf(50), "\"}"));
  }
  return session.sent();
}

// Requests of 64 KiB that get no response, `scale` times 40 of them: more than 1 MiB of
// payloads that wait.
std::vector<Sent> PendingBytes(const Connection& conn, size_t scale) {
  constexpr size_t kFirstId = 1000000;
  constexpr size_t kRequestSize = 64 * kKiB;
  Session session(conn);
  for (size_t i = 0; i < scale * 40; ++i) {
    const std::string head =
        absl::StrCat("{\"id\":", kFirstId + i, ",\"method\":\"put\",\"params\":\"");
    const std::string tail = "\"}";
    session.Request(kOpText,
                    absl::StrCat(head, TextOf(kRequestSize - head.size() - tail.size()), tail));
  }
  return session.sent();
}

// SPDY streams that the client opens and that never end. On each of them the client sends some
// bytes, and the server answers with some if it answers at all.
std::vector<Sent> SpdySession(const Connection& conn, size_t streams, size_t sent_size,
                              size_t received_size) {
  spdy::Writer client;
  spdy::Writer server;
  Session session(conn);
  for (size_t i = 0; i < streams; ++i) {
    const uint32_t stream_id = static_cast<uint32_t>(2 * i + 1);
    session.Request(kOpBinary,
                    client.SynStream(stream_id, {{"port", "80"}, {"streamtype", "data"}}) +
                        spdy::DataFrame(stream_id, TextOf(sent_size)));
    if (received_size > 0) {
      session.Response(kOpBinary, server.SynReply(stream_id, {}) +
                                      spdy::DataFrame(stream_id, TextOf(received_size)));
    }
  }
  return session.sent();
}

// `scale` times 1000 streams with an exchange of 150 bytes each.
std::vector<Sent> SpdyStreams(const Connection& conn, size_t scale) {
  return SpdySession(conn, scale * 1000, 100, 50);
}

// `scale` times 300 streams on which the client sent 8 KiB each: more than 1 MiB together.
std::vector<Sent> SpdyBytes(const Connection& conn, size_t scale) {
  return SpdySession(conn, scale * 300, 8 * kKiB, 0);
}

// A shell on a terminal, for `scale` times 20 rounds: a line of 5000 characters that is
// submitted, as much output, a line as long that is not submitted, and as much on the error
// stream while it is typed.
std::vector<Sent> Terminal(const Connection& conn, size_t scale) {
  const std::string& text = TextOf(5000);
  Session session(conn);
  for (size_t round = 0; round < scale * 20; ++round) {
    session.Request(kOpBinary, Channel(kStdinChannel, text + "\r"));
    session.Response(kOpBinary, Channel(kStdoutChannel, text));
    session.Request(kOpBinary, Channel(kStdinChannel, text));
    session.Response(kOpBinary, Channel(kStderrChannel, text));
  }
  return session.sent();
}

// A command that is sent an archive and writes the same one: `scale` times 300 files, some of
// them with names of 100000 characters, and at the end the first half of one more such name.
std::vector<Sent> Archives(const Connection& conn, size_t scale) {
  constexpr size_t kMessageSize = 4000;
  constexpr size_t kLongNameSize = 100000;
  constexpr std::string_view kLongNameEntry = "././@LongLink";
  std::string archive;
  for (size_t i = 0; i < scale * 300; ++i) {
    if (i % 100 == 0) {
      archive.append(TarEntry(kLongNameEntry, TextOf(kLongNameSize), 'L'));
    }
    // The names have the same size, so that the tracer holds the same at the end of an archive
    // however many files it has.
    archive.append(TarEntry(absl::StrFormat("etc/file%08d", i), TextOf(600)));
  }
  archive.append(TarHeader(kLongNameEntry, kLongNameSize, 'L'));
  archive.append(TextOf(kLongNameSize / 2));

  Session session(conn);
  for (size_t pos = 0; pos < archive.size(); pos += kMessageSize) {
    const std::string_view piece = std::string_view(archive).substr(pos, kMessageSize);
    session.Request(kOpBinary, Channel(kStdinChannel, piece));
    session.Response(kOpBinary, Channel(kStdoutChannel, piece));
  }
  return session.sent();
}

struct WorstCase {
  std::string name;
  Connection conn;
  // What the peers send, for a session that is `scale` times as long.
  std::function<std::vector<Sent>(const Connection&, size_t)> session;
  // Whether the tracer holds the same at the end of the session however long the session is.
  // If not, what it holds goes up and down below its bound, as the exchanges of SPDY streams
  // do that become records each time they hold 1 MiB together.
  bool steady = true;
  // How many records the tracer holds back until the connection is closed if messages are
  // reconstructed, where that is known.
  std::optional<size_t> held_back;
};

std::vector<WorstCase> WorstCases() {
  return {
      {"a message that never ends", PlainConn(), NeverEndingPlainMessage, true, size_t{0}},
      {"a compressed message that never ends", DeflateConn(), NeverEndingCompressedMessage, true,
       size_t{0}},
      {"a message of a command that never ends", TerminalConn(), NeverEndingPlainMessage, true,
       std::nullopt},
      // As many requests wait as are allowed to.
      {"requests without responses", PlainConn(), PendingCalls, true, kMaxPendingCalls},
      // Sixteen requests of 64 KiB are 1 MiB, and one more is too much.
      {"long requests without responses", PlainConn(), PendingBytes, true,
       kMaxPendingBytes / (64 * kKiB)},
      // As many streams are followed as are allowed to be, each with an exchange.
      {"SPDY streams that never end", SpdyConn(), SpdyStreams, true, kMaxStreams},
      {"SPDY streams with a lot of data", SpdyConn(), SpdyBytes, false, std::nullopt},
      {"long lines on a terminal", TerminalConn(), Terminal, true, std::nullopt},
      {"archives with long names", ArchiveConn(), Archives, true, std::nullopt},
  };
}

// What the tracer holds for a connection at the end of a session.
struct Held {
  // The size of the strings and containers of its state.
  size_t state_bytes = 0;
  // The records that it gave out when the connection was closed, which is what it held back
  // until then, and the bytes that these show.
  size_t closed_records = 0;
  size_t closed_bytes = 0;
};

// The bound on what the tracer holds back until a connection is closed.
//   Of a command: the line that waits for its output, what the command was sent, and the end of
//   the command, each with an input and an output of up to kMaxExecShownSize.
//   Without reconstruction, of any other connection: nothing.
//   Of a SPDY connection: one exchange for each of kMaxStreams streams, kMaxKeptBytes together.
//   Of any other connection: kMaxPendingCalls requests, with payloads of kMaxPendingBytes
//   together.
Held MaxHeldBack(const Connection& conn, const Limits& limits) {
  constexpr size_t kRecordsAtTheEndOfACommand = 3;
  Held max;
  if (IsChannelProtocol(conn)) {
    max.closed_records = kRecordsAtTheEndOfACommand;
    max.closed_bytes = kRecordsAtTheEndOfACommand * 2 * kMaxExecShownSize;
  } else if (!limits.reconstruct) {
    max.closed_records = 0;
    max.closed_bytes = 0;
  } else if (IsSpdy(conn)) {
    max.closed_records = kMaxStreams;
    max.closed_bytes = kMaxKeptBytes;
  } else {
    max.closed_records = kMaxPendingCalls;
    max.closed_bytes = kMaxPendingBytes;
  }
  return max;
}

class HeldStateTest : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = GetParam();
    limits_ = CurrentLimits();
  }

  // Holds records and the state that the tracer is in against their bounds.
  ::testing::AssertionResult Check(const std::vector<Record>& records, const Pipeline& pipeline,
                                   const Connection& conn) const {
    for (const Record& record : records) {
      ::testing::AssertionResult result = CheckShown(record, conn, limits_);
      if (!result) {
        return result;
      }
    }
    return CheckState(pipeline.state(), conn, limits_);
  }

  // Gives the tracer a session in events as the BPF program sends them, with records made once
  // in a number of events, and holds the records and the state against their bounds each time.
  // Says what the tracer holds at the end.
  ::testing::AssertionResult Follow(const Connection& conn, const std::vector<Sent>& sent,
                                    Held* held) const {
    constexpr size_t kEventsOfAnIteration = 16;
    Pipeline pipeline(conn);
    size_t events = 0;
    for (const Chunk& chunk : CutEvery(WholeWrites(sent), kMaxEventSize)) {
      pipeline.Add(chunk);
      if (++events % kEventsOfAnIteration != 0) {
        continue;
      }
      ::testing::AssertionResult result = Check(pipeline.Process(), pipeline, conn);
      if (!result) {
        return result << " (after " << events << " events)";
      }
    }
    ::testing::AssertionResult result = Check(pipeline.Process(), pipeline, conn);
    if (!result) {
      return result << " (after all events)";
    }
    held->state_bytes = HeldBytes(pipeline.state());

    const std::vector<Record> closed = pipeline.Close();
    result = Check(closed, pipeline, conn);
    if (!result) {
      return result << " (after the connection was closed)";
    }
    held->closed_records = closed.size();
    held->closed_bytes = 0;
    for (const Record& record : closed) {
      held->closed_bytes += record.msg.payload.size() + record.output.size();
    }
    return ::testing::AssertionSuccess();
  }

  gflags::FlagSaver flag_saver_;
  Limits limits_;
};

TEST_P(HeldStateTest, WorstCaseSessions) {
  for (const WorstCase& worst : WorstCases()) {
    Held once;
    ASSERT_TRUE(Follow(worst.conn, worst.session(worst.conn, 1), &once)) << worst.name;
    Held ten_times;
    ASSERT_TRUE(Follow(worst.conn, worst.session(worst.conn, 10), &ten_times))
        << worst.name << ", ten times as long";

    const Held max = MaxHeldBack(worst.conn, limits_);
    for (const Held* held : {&once, &ten_times}) {
      EXPECT_LE(held->state_bytes, MaxHeldBytes(worst.conn, limits_)) << worst.name;
      EXPECT_LE(held->closed_records, max.closed_records) << worst.name;
      EXPECT_LE(held->closed_bytes, max.closed_bytes) << worst.name;
    }
    // A session that goes on does not have the tracer hold more.
    if (worst.steady) {
      EXPECT_LE(ten_times.state_bytes, once.state_bytes) << worst.name;
      EXPECT_LE(ten_times.closed_records, once.closed_records) << worst.name;
      EXPECT_LE(ten_times.closed_bytes, once.closed_bytes) << worst.name;
    }
    if (limits_.reconstruct && worst.held_back.has_value()) {
      EXPECT_EQ(once.closed_records, worst.held_back.value()) << worst.name;
      EXPECT_EQ(ten_times.closed_records, worst.held_back.value()) << worst.name;
    }
    LOG(INFO) << "WebSocket state after \"" << worst.name << "\": reconstruct=" << GetParam()
              << " state_bytes=" << once.state_bytes << " held_back_records=" << once.closed_records
              << " held_back_bytes=" << once.closed_bytes
              << "; ten times as long: state_bytes=" << ten_times.state_bytes
              << " held_back_records=" << ten_times.closed_records
              << " held_back_bytes=" << ten_times.closed_bytes;
  }
}

// A frame says that it has 2^40 bytes. The tracer gets the first of them, then none for the
// rest of the frame, and then the frame that follows. It holds no more than of any message, it
// counts its way to the end of the frame, and it shows the next message. The long message is
// shown if all that is kept of a message arrived of it.
TEST_P(HeldStateTest, AVeryLongFrameOfWhichLittleArrives) {
  constexpr uint64_t kDeclared = uint64_t{1} << 40;
  const Connection conn = PlainConn();
  const size_t kept = limits_.kept();
  for (const message_type_t type : kSides) {
    for (const bool all_that_is_kept : {true, false}) {
      const std::string what =
          absl::StrCat(magic_enum::enum_name(type), " side, ", all_that_is_kept ? "all" : "half",
                       " of what is kept arrives");
      const WireFrame frame = FrameOf(type, kOpText, "");
      const std::string header = EncodeHeader(frame, kDeclared);
      const std::string& payload = TextOf(all_that_is_kept ? kept + 100 : kept / 2);

      Chunk first;
      first.type = type;
      first.timestamp_ns = kTimestampStepNs;
      first.bytes = header + Mask(payload, frame.masking_key);
      const Sent after = OneFrame(type, kOpText, "after", 2 * kTimestampStepNs);
      Chunk next;
      next.type = type;
      next.timestamp_ns = after.timestamp_ns;
      next.pos = header.size() + kDeclared;
      next.bytes = after.wire;

      Pipeline pipeline(conn);
      std::vector<Record> records;
      for (const Chunk& chunk : CutEvery({first}, kMaxEventSize)) {
        pipeline.Add(chunk);
        Append(pipeline.Process(), &records);
        ASSERT_TRUE(CheckState(pipeline.state(), conn, limits_)) << what;
      }
      EXPECT_LE(HeldBytes(pipeline.state()), MaxHeldBytes(conn, limits_)) << what;
      pipeline.Add(next);
      Append(pipeline.Process(), &records);
      ASSERT_TRUE(CheckState(pipeline.state(), conn, limits_)) << what;
      const DirectionState& direction =
          type == message_type_t::kRequest ? pipeline.state().send : pipeline.state().recv;
      EXPECT_FALSE(direction.partial.has_value()) << what;
      EXPECT_EQ(direction.keep, 0U) << what;
      EXPECT_EQ(direction.skip, 0U) << what;
      Append(pipeline.Close(), &records);

      Record long_message = FrameRecord(
          OneFrame(type, kOpText, payload.substr(0, kept), kTimestampStepNs), conn, limits_);
      long_message.msg.payload_size = kDeclared;
      if (!all_that_is_kept) {
        long_message.msg.payload = std::string(kRemovedIncomplete);
        long_message.msg.removed = true;
      }
      EXPECT_TRUE(SameRecords(records, {long_message, FrameRecord(after, conn, limits_)})) << what;
    }
  }
}

// Every other message of a side was not captured, 200 times and 2000 times between two
// iterations of the tracer. The stream of the side remembers no more ranges of such bytes than
// kMaxUncapturedRanges, and nothing is shown that was not sent.
TEST_P(HeldStateTest, ManyRangesOfBytesThatWereNotCaptured) {
  const Connection conn = PlainConn();
  for (const size_t ranges : {size_t{200}, size_t{2000}}) {
    for (const message_type_t type : kSides) {
      const std::string what =
          absl::StrCat(ranges, " ranges on the ", magic_enum::enum_name(type), " side");
      Session session(conn);
      for (size_t i = 0; i < 2 * ranges + 1; ++i) {
        session.Send(type, kOpText, TextOf(100 + i % 7));
      }
      const std::vector<Sent>& sent = session.sent();
      // A message is one event, which has zeros for its bytes if it was not captured.
      std::vector<Chunk> chunks = WholeWrites(sent);
      ASSERT_EQ(chunks.size(), sent.size());
      for (size_t i = 1; i < chunks.size(); i += 2) {
        chunks[i].bytes.assign(chunks[i].bytes.size(), '\0');
        chunks[i].filler = true;
      }

      Pipeline pipeline(conn);
      for (const Chunk& chunk : chunks) {
        pipeline.Add(chunk);
      }
      std::vector<Record> records = pipeline.Process();
      EXPECT_TRUE(CheckState(pipeline.state(), conn, limits_)) << what;
      EXPECT_LE(HeldBytes(pipeline.state()), MaxHeldBytes(conn, limits_)) << what;
      Append(pipeline.Close(), &records);

      const std::vector<Record> expected = FrameRecords(sent, conn, limits_);
      size_t shown = 0;
      EXPECT_TRUE(SoundRecords(records, expected, &shown)) << what;
      // The first message arrived whole, ahead of all that was lost.
      ASSERT_FALSE(records.empty()) << what;
      EXPECT_EQ(Describe(records.front()), Describe(expected.front())) << what;
      LOG(INFO) << "WebSocket messages between bytes that were not captured: side="
                << magic_enum::enum_name(type) << " reconstruct=" << GetParam()
                << " ranges=" << ranges << " messages_that_arrived=" << ranges + 1
                << " messages_shown=" << shown;
    }
  }
}

// A response whose request has not been seen can have a request that arrives late. It waits for
// that for one iteration of the tracer and no longer, so that responses without requests are not
// held, however many they are.
TEST_P(HeldStateTest, ResponsesWithoutRequests) {
  constexpr size_t kResponses = 10000;
  const Connection conn = PlainConn();
  Session session(conn);
  for (size_t i = 0; i < kResponses; ++i) {
    session.Response(kOpText, absl::StrCat("{\"id\":", i, ",\"result\":\"", TextOf(50), "\"}"));
  }
  const std::vector<Sent>& sent = session.sent();

  Pipeline pipeline(conn);
  for (const Chunk& chunk : WholeWrites(sent)) {
    pipeline.Add(chunk);
  }
  std::vector<Record> records = pipeline.Process();
  Append(pipeline.Process(), &records);
  EXPECT_TRUE(SameRecords(records, FrameRecords(sent, conn, limits_)));
  EXPECT_TRUE(CheckState(pipeline.state(), conn, limits_));
  EXPECT_TRUE(pipeline.Close().empty());
}

std::string ReconstructionName(const ::testing::TestParamInfo<bool>& info) {
  return info.param ? "reconstructed" : "as_frames";
}

INSTANTIATE_TEST_SUITE_P(Reconstruction, HeldStateTest, ::testing::Bool(), ReconstructionName);

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
// Inflation
//-----------------------------------------------------------------------------

class InflationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = true;
    limits_ = CurrentLimits();
  }

  // Gives the tracer the messages in events as the BPF program sends them, one in an iteration,
  // holds its state against the bounds each time, and compares the records with the expected
  // ones.
  ::testing::AssertionResult Shows(const Connection& conn, const std::vector<Sent>& sent,
                                   const std::vector<Record>& expected) {
    Pipeline pipeline(conn);
    std::vector<Record> records;
    for (const Chunk& chunk : CutEvery(WholeWrites(sent), kMaxEventSize)) {
      pipeline.Add(chunk);
      Append(pipeline.Process(), &records);
      ::testing::AssertionResult result = CheckState(pipeline.state(), conn, limits_);
      if (!result) {
        return result;
      }
    }
    Append(pipeline.Close(), &records);
    return SameRecords(records, expected);
  }

  gflags::FlagSaver flag_saver_;
  Limits limits_;
};

// A compressed message that inflates to as much as a message may: zeros, which deflate to a
// small part of their size. Its beginning is shown, with the size that it inflates to, and the
// tracer holds no more of it on the way than of any message.
TEST_F(InflationTest, AMessageOfTheLargestSize) {
  for (const Connection& conn : {DeflateConn(), NoTakeoverConn()}) {
    for (const message_type_t type : kSides) {
      Session session(conn);
      session.Send(type, kOpBinary, std::string(kMaxInflatedSize, '\0'), Compressed());
      session.Send(type, kOpText, TextOf(200), Compressed());
      const std::vector<Sent>& sent = session.sent();
      EXPECT_TRUE(Shows(conn, sent, FrameRecords(sent, conn, limits_)))
          << magic_enum::enum_name(type) << " side, extensions \"" << conn.extensions << "\"";
      LOG(INFO) << "WebSocket inflation of one message: side=" << magic_enum::enum_name(type)
                << " wire_bytes=" << sent.front().wire_payload_size
                << " inflated_bytes=" << sent.front().payload.size();
    }
  }
}

// A compressed message that inflates to a byte more is not inflated to its end, and is shown
// like one that is not inflated at all. With context takeover, the compressed messages after
// it refer to what was not inflated, and are not shown either.
TEST_F(InflationTest, AMessageThatIsTooLarge) {
  Limits as_frames = limits_;
  as_frames.reconstruct = false;
  for (const bool takeover : {true, false}) {
    const Connection conn = takeover ? DeflateConn() : NoTakeoverConn();
    Session session(conn);
    session.Response(kOpBinary, std::string(kMaxInflatedSize + 1, '\0'), Compressed());
    session.Response(kOpText, TextOf(200), Compressed());
    session.Response(kOpText, TextOf(300));
    const std::vector<Sent>& sent = session.sent();
    const std::vector<Record> expected = {
        FrameRecord(sent[0], conn, as_frames),
        FrameRecord(sent[1], conn, takeover ? as_frames : limits_),
        FrameRecord(sent[2], conn, limits_),
    };
    EXPECT_TRUE(Shows(conn, sent, expected)) << "extensions \"" << conn.extensions << "\"";
  }
}

// The same bound holds for content that an application compressed itself: what inflates to as
// much as is allowed is shown up to what is kept of a message, and what inflates to a byte more
// is shown as it was sent.
TEST_F(InflationTest, ContentOfTheLargestSize) {
  const Connection conn = PlainConn();
  Session session(conn);
  session.Response(kOpBinary, ZlibStream(std::string(kMaxInflatedSize, '\0')));
  session.Response(kOpBinary, ZlibStream(std::string(kMaxInflatedSize + 1, '\0')));
  const std::vector<Sent>& sent = session.sent();
  // Content is only inflated if all of it was kept.
  ASSERT_LE(sent[0].payload.size(), limits_.kept());
  ASSERT_LE(sent[1].payload.size(), limits_.kept());

  std::vector<Record> expected = FrameRecords(sent, conn, limits_);
  expected[0].msg.payload = std::string(limits_.kept(), '\0');
  expected[0].msg.payload_size = kMaxInflatedSize;
  expected[0].msg.compressed = true;
  EXPECT_TRUE(Shows(conn, sent, expected));
  LOG(INFO) << "WebSocket inflation of compressed content: wire_bytes=" << sent[0].payload.size()
            << " inflated_bytes=" << kMaxInflatedSize;
}

// A peer that sends a few small messages could have the tracer inflate many times
// kMaxInflatedSize before it makes a record. What the messages of a side inflate to together is
// bounded for that reason. A message beyond the bound is still a record, of a message that was not
// inflated.
TEST_F(InflationTest, OneIterationInflatesNoMoreThanABudget) {
  constexpr size_t kMessages = 8;
  constexpr size_t kBudget = 2 * kMaxInflatedSize;
  const Connection conn = NoTakeoverConn();
  // Without context takeover, the same message is the same bytes each time that a server sends
  // it.
  std::string wire;
  {
    Session session(conn);
    session.Response(kOpBinary, std::string(kMaxInflatedSize, '\0'), Compressed());
    wire = session.sent().back().wire;
  }

  Pipeline pipeline(conn);
  for (size_t i = 0; i < kMessages; ++i) {
    Chunk chunk;
    chunk.type = message_type_t::kResponse;
    chunk.timestamp_ns = kTimestampStepNs * (i + 1);
    chunk.pos = i * wire.size();
    chunk.bytes = wire;
    pipeline.Add(chunk);
  }
  const std::vector<Record> records = pipeline.Process();

  size_t inflated = 0;
  for (const Record& record : records) {
    if (record.msg.compressed && !record.msg.removed) {
      inflated += record.msg.payload_size;
    }
  }
  LOG(INFO) << "WebSocket inflation in one iteration: messages=" << kMessages
            << " wire_bytes=" << kMessages * wire.size() << " inflated_bytes=" << inflated;
  RecordProperty("wire_bytes", static_cast<int>(kMessages * wire.size()));
  RecordProperty("inflated_mebibytes", static_cast<int>(inflated / kMiB));
  EXPECT_EQ(records.size(), kMessages);
  EXPECT_LE(inflated, kBudget) << kMessages << " messages of " << wire.size()
                               << " bytes each were inflated in one iteration";
}

// Messages that are inflated each on its own: by a connection without context takeover, or since
// the application compressed them itself.
class AllowanceTest : public InflationTest, public ::testing::WithParamInterface<bool> {
 protected:
  struct Timed {
    message_type_t type;
    uint64_t seconds;
    // The payload as it is sent.
    std::string body;
  };

  static bool ByTheApplication() { return GetParam(); }

  static std::string Body(std::string_view plain) {
    if (ByTheApplication()) {
      return ZlibStream(plain);
    }
    Deflater::Options options;
    options.context_takeover = false;
    return Deflater(options).Deflate(plain);
  }

  static std::string Largest() { return Body(std::string(kMaxInflatedSize, '\0')); }

  // Says which of the messages were inflated.
  static std::vector<bool> Inflated(const std::vector<Timed>& messages) {
    constexpr uint64_t kSecond = 1000ULL * 1000 * 1000;
    std::vector<Chunk> chunks;
    for (const Timed& message : messages) {
      WireFrame frame;
      frame.rsv = ByTheApplication() ? 0 : kRsv1;
      frame.opcode = kOpBinary;
      if (message.type == message_type_t::kRequest) {
        frame.masking_key = "\x01\x02\x03\x04";
      }
      frame.payload = message.body;
      Chunk chunk;
      chunk.type = message.type;
      chunk.timestamp_ns = message.seconds * kSecond + chunks.size();
      chunk.pos = StreamSize(chunks, message.type);
      chunk.bytes = Encode(frame);
      chunks.push_back(std::move(chunk));
    }

    Pipeline pipeline(ByTheApplication() ? PlainConn() : NoTakeoverConn());
    std::vector<bool> inflated;
    for (const Chunk& chunk : CutEvery(chunks, kMaxEventSize)) {
      pipeline.Add(chunk);
      for (const Record& record : pipeline.Process()) {
        inflated.push_back(record.msg.compressed && !record.msg.removed);
      }
    }
    return inflated;
  }
};

TEST_P(AllowanceTest, IsSpentAndGrowsWithTheTime) {
  constexpr message_type_t kServer = message_type_t::kResponse;
  const std::string largest = Largest();
  // The allowance is worth two messages of the largest size, and it takes more than eight seconds
  // until it is worth another one.
  EXPECT_EQ(Inflated({{kServer, 100, largest},
                      {kServer, 100, largest},
                      {kServer, 100, largest},
                      {kServer, 101, largest},
                      {kServer, 112, largest},
                      {kServer, 112, largest},
                      {kServer, 200, largest},
                      {kServer, 200, largest},
                      {kServer, 200, largest}}),
            (std::vector<bool>{true, true, false, false, true, false, true, true, false}));
}

TEST_P(AllowanceTest, IsTheOneOfASide) {
  constexpr message_type_t kClient = message_type_t::kRequest;
  constexpr message_type_t kServer = message_type_t::kResponse;
  const std::string largest = Largest();
  EXPECT_EQ(Inflated({{kServer, 100, largest},
                      {kServer, 100, largest},
                      {kServer, 100, largest},
                      {kClient, 100, largest},
                      {kClient, 100, largest},
                      {kClient, 100, largest}}),
            (std::vector<bool>{true, true, false, true, true, false}));
}

// Messages that shrink as far as text does are inflated whatever came before them: they pay for
// themselves.
TEST_P(AllowanceTest, DoesNotMatterToMessagesThatShrinkAsTextDoes) {
  constexpr message_type_t kServer = message_type_t::kResponse;
  constexpr size_t kMessages = 100;
  std::vector<Timed> messages(4, Timed{kServer, 100, Largest()});
  std::vector<bool> expected = {true, true, false, false};
  Rng rng(1);
  for (size_t i = 0; i < kMessages; ++i) {
    messages.push_back(Timed{kServer, 100, Body(rng.Text(rng.Between(1, 20000)))});
    expected.push_back(true);
  }
  EXPECT_EQ(Inflated(messages), expected);
}

INSTANTIATE_TEST_SUITE_P(Compression, AllowanceTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                           return info.param ? "ByTheApplication" : "ByTheConnection";
                         });

// What was inflated of a message counts, also if the message turns out not to be a valid one.
TEST_F(InflationTest, WhatIsInflatedOfABrokenMessageCounts) {
  constexpr message_type_t kServer = message_type_t::kResponse;
  constexpr size_t kMessages = 4;
  const Connection conn = NoTakeoverConn();
  // An invalid block (its type is 3) follows the zeros.
  Deflater::Options options;
  options.context_takeover = false;
  Deflater deflater(options);
  const std::string zeros = deflater.Deflate(std::string(kMaxInflatedSize - 1, '\0'));
  const std::string broken = zeros + std::string("\x00\x00\xff\xff\xff", 5);

  Pipeline pipeline(conn);
  Chunk chunk;
  chunk.type = kServer;
  const auto send = [&](const std::string& body) {
    WireFrame frame;
    frame.rsv = kRsv1;
    frame.opcode = kOpBinary;
    frame.payload = body;
    chunk.pos += chunk.bytes.size();
    chunk.bytes = Encode(frame);
    ++chunk.timestamp_ns;
    pipeline.Add(chunk);
    const std::vector<Record> records = pipeline.Process();
    EXPECT_EQ(records.size(), 1U);
    return !records.empty() && !records[0].msg.removed;
  };
  EXPECT_TRUE(send(zeros));
  for (size_t i = 0; i < kMessages; ++i) {
    EXPECT_FALSE(send(broken));
  }
  EXPECT_LT(pipeline.state().recv.inflation_allowance.left(), kMaxInflatedSize);
  EXPECT_FALSE(send(zeros));
}

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
