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
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "src/common/base/base.h"
#include "src/common/zlib/stream_inflater.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/common/event_parser.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/inflation_allowance.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

using stream_id_t = uint16_t;

enum class Opcode : uint8_t {
  kContinuation = 0x0,
  kText = 0x1,
  kBinary = 0x2,
  kClose = 0x8,
  kPing = 0x9,
  kPong = 0xa,
};

inline bool IsControl(Opcode opcode) { return static_cast<uint8_t>(opcode) & 0x8; }

struct Frame : public FrameBase {
  bool fin = false;
  uint8_t rsv = 0;
  Opcode opcode = Opcode::kContinuation;
  bool masked = false;
  uint64_t payload_length = 0;
  // The size of the header of the frame, in the object that the frame starts with.
  size_t header_size = 0;
  std::string payload;
  // The payload of a frame is parsed as it arrives, so that a frame can come as several objects
  // with the same header fields: whether this is the object that the frame starts with, and
  // whether it is the one that the kept part of the payload ends with.
  bool first = true;
  bool last = true;
  // Whether bytes of the stream were lost between the frame before this one and this one.
  bool after_gap = false;
  // Whether some of the bytes of the object were not captured, or bytes of the frame were lost
  // just before the ones of the object.
  bool incomplete = false;

  size_t ByteSize() const override { return sizeof(Frame) + payload.size(); }

  std::string ToString() const override {
    return absl::Substitute("Frame: {fin: $0, rsv: $1, opcode: $2, masked: $3, len: $4}", fin, rsv,
                            magic_enum::enum_name(opcode), masked, payload_length);
  }
};

struct Message {
  // When the message began, and when all had arrived that is kept of it. In a record that is about
  // several messages: when the first of them began, and when the last one had arrived. A record of
  // an exec session has the time of the command, the input or the status for both.
  uint64_t timestamp_ns = 0;
  uint64_t end_timestamp_ns = 0;
  message_type_t type = message_type_t::kUnknown;
  Opcode opcode = Opcode::kContinuation;
  bool compressed = false;
  size_t fragments = 0;
  std::string payload;
  size_t payload_size = 0;
  // Whether the payload was removed. It then says why, in the place of the bytes that were sent.
  bool removed = false;
  // Whether bytes of the side were lost between the message before this one and the end of this
  // one, without it being known how many, or belong to a message that is not shown.
  bool after_gap = false;

  std::string ToString() const {
    return absl::Substitute(
        "Message: {type: $0, opcode: $1, compressed: $2, fragments: $3, len: $4}",
        magic_enum::enum_name(type), magic_enum::enum_name(opcode), compressed, fragments,
        payload_size);
  }
};

// A message whose last frame has not arrived.
struct PartialMessage {
  Message msg;
  // The size of the payloads of the frames of the message, as their headers give it.
  size_t wire_size = 0;
  // How much of the payload of the last of these frames arrived.
  size_t frame_size = 0;
  // Whether bytes of the message were not captured.
  bool incomplete = false;
  // Whether the payloads of the frames are inflated as they arrive, and the size of the result.
  bool inflating = false;
  size_t inflated_size = 0;
};

enum class RecordKind : uint8_t {
  kFrame,
  kExec,
  kInput,
  kExit,
  kCall,
  kStream,
  kData,
};

inline std::string_view RecordKindName(RecordKind kind) {
  switch (kind) {
    case RecordKind::kFrame:
      return "frame";
    case RecordKind::kExec:
      return "exec";
    case RecordKind::kInput:
      return "input";
    case RecordKind::kExit:
      return "exit";
    case RecordKind::kCall:
      return "call";
    case RecordKind::kStream:
      return "stream";
    case RecordKind::kData:
      return "data";
  }
  return "unknown";
}

struct Record {
  Message msg;
  RecordKind kind = RecordKind::kFrame;
  std::string subprotocol;
  std::string req_path;
  std::string output;
  size_t output_size = 0;

  std::string ToString() const {
    return absl::Substitute("[kind=$0 subprotocol=$1 msg=$2 output_size=$3]", RecordKindName(kind),
                            subprotocol, msg.ToString(), output_size);
  }
};

struct TarEntryInfo {
  std::string name;
  uint64_t mode = 0;
  uint64_t size = 0;
  std::string head;
};

struct TarStream {
  bool checked = false;
  bool is_tar = false;
  bool done = false;
  bool truncated = false;
  bool long_name = false;
  std::string held;
  uint64_t skip = 0;
  uint64_t capture_left = 0;
  std::string next_name;
  std::optional<TarEntryInfo> entry;
  std::string manifest;
};

struct PendingInput {
  uint64_t timestamp_ns = 0;
  std::string line;
  bool echoed = false;
};

struct ExecState {
  bool started = false;
  bool exited = false;
  uint64_t last_timestamp_ns = 0;
  bool tty = false;
  bool last_cr = false;
  bool echoed = false;
  std::string line;
  uint64_t line_timestamp_ns = 0;
  std::optional<PendingInput> pending;
  std::string output;
  size_t output_size = 0;
  TarStream stdout_tar;
  uint64_t stdin_timestamp_ns = 0;
  std::string stdin_data;
  size_t stdin_size = 0;
  TarStream stdin_tar;
};

class Decoder;

struct State {
  std::string path;
  std::string subprotocol;
  // The Sec-WebSocket-Extensions header of the response that opened the connection.
  std::string extensions;
  bool conn_closed = false;
  uint32_t stitches_since_close = 0;
  ExecState exec;
  // What decodes the messages of the connection, once it was looked for. There may be none.
  bool decoder_selected = false;
  std::shared_ptr<Decoder> decoder;
};

// What the parser knows about the place of a direction that it is at.
struct ParserState {
  // The frame whose payload has not arrived in full: its header fields and its masking key, how
  // many bytes of its payload arrived, how many are still to come and kept, and how many are
  // still to come and not kept.
  Frame frame;
  std::string masking_key;
  uint64_t payload_pos = 0;
  uint64_t keep = 0;
  uint64_t skip = 0;
  // Whether bytes that are kept of that frame were lost, which the next part of it tells.
  bool lost = false;
  // Whether bytes of the stream were lost since the last frame was parsed.
  bool gap = false;
  // Whether the lost bytes held a header, so that it is not known where the next frame starts,
  // and whether the bytes to look for it in start where a data event does.
  bool searching = false;
  bool search_from_event = false;
  // During a search: how many of the bytes that the parser has were searched before, and the
  // places among them where a frame may start, which the bytes that follow will tell.
  size_t searched = 0;
  std::vector<size_t> undecided;
  // How many bytes the parser was last given, and where they have zeros in the place of bytes
  // that were not captured: the offsets from the first of the bytes at which these begin and end.
  // What is left of the bytes ends where they did, which tells the offset that the parser is at.
  size_t parse_size = 0;
  std::vector<std::pair<size_t, size_t>> uncaptured;
  // Whether the message that the last data frame is a part of is compressed.
  bool compressed = false;
};

struct DirectionState : public ParserState {
  // The message that the direction is in the middle of.
  std::optional<PartialMessage> partial;
  // The control frame that the direction is in the middle of, which can come between the frames
  // of a message, and whether bytes of it were lost.
  std::optional<Message> control;
  bool control_incomplete = false;
  // Whether the direction is in the middle of a message whose first frame was lost.
  bool message_start_lost = false;
  // Whether bytes of the stream were lost since the last message of the direction began, or were
  // passed over because they are not a part of a whole message.
  bool gap_before_message = false;
  // Inflates the compressed messages of the direction, if messages are reconstructed.
  std::shared_ptr<zlib::StreamInflater> inflater;
  InflationAllowance inflation_allowance;
  // Whether compressed bytes of the direction were lost. The messages that follow can then only
  // be inflated if each of them starts with an empty window.
  bool deflate_stream_broken = false;
};

struct StateWrapper {
  State global;
  DirectionState send;
  DirectionState recv;
};

struct ProtocolTraits : public BaseProtocolTraits<Record> {
  using frame_type = Frame;
  using record_type = Record;
  using state_type = StateWrapper;
  using key_type = stream_id_t;

  static void ConvertTimestamps(Record* record, ConvertTimestampsFuncType func) {
    record->msg.timestamp_ns = func(record->msg.timestamp_ns);
    record->msg.end_timestamp_ns = func(record->msg.end_timestamp_ns);
  }
};

// Overload protocols::HandleStreamGap(), protocols::ParserStateOf(),
// protocols::RestoreParserState(), protocols::HandleUncapturedBytes() and
// protocols::HandleUncapturedRanges().
void HandleStreamGap(message_type_t type, StateWrapper* state, size_t size);
ParserState ParserStateOf(message_type_t type, StateWrapper* state);
void RestoreParserState(message_type_t type, StateWrapper* state, ParserState parser_state);
void HandleUncapturedBytes(Frame* frame, size_t offset);
void HandleUncapturedRanges(message_type_t type, StateWrapper* state, size_t size,
                            const std::vector<std::pair<size_t, size_t>>& ranges);

// Overloads protocols::HandleStuckStream(). What the two sides of a connection agreed on when
// they opened it, and what its messages built up since, outlast the bytes that a stream drops:
// the stream tells the parser of the lost bytes when it goes on.
inline void HandleStuckStream(StateWrapper* /*state*/, DirectionState* /*direction*/) {}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
