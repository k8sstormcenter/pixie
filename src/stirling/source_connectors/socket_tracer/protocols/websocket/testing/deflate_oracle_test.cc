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

#include <zlib.h>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>

#include "src/common/base/base.h"
#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/loss_model.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/scenarios.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Sends compressed messages every way in which a peer may deflate them (RFC 7692), and expects
// the records that follow from what was sent. Where the bytes are not what a sender writes, the
// records are compared with what a receiver makes of the bytes that is written on zlib alone:
// bytes that were changed on the way, messages that are written bit by bit, and headers that say
// how each side is inflated. What is expected after a loss of bytes is what loss_model.h says.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr message_type_t kSides[] = {message_type_t::kRequest, message_type_t::kResponse};
constexpr Pipeline::Processing kProcessings[] = {Pipeline::Processing::kAtTheEnd,
                                                 Pipeline::Processing::kAfterEachEvent};

// What a sender takes off the end of a compressed message, and what a receiver puts back there
// (RFC 7692, sections 7.2.1 and 7.2.2).
constexpr std::string_view kDeflateTail("\x00\x00\xff\xff", 4);

// How far back a match of a deflate stream can reach, and how many bytes it can stand for (RFC
// 1951, section 3.2.5).
constexpr size_t kWindowSize = 32768;
constexpr size_t kMaxMatch = 258;

// The size beyond which the tracer does not inflate a message.
constexpr size_t kMaxInflatedSize = 64 * 1024 * 1024;

// MAX_MSG_SIZE of the BPF program: the bytes of one event.
constexpr size_t kMaxEventSize = 30720;

constexpr uint64_t kTimestampStepNs = 1000;

// What zlib can be told about how to deflate: the level, the strategy, and the size of the
// window as a power of two. zlib does not deflate a raw stream with a window of 256 bytes.
constexpr int kLevels[] = {Z_DEFAULT_COMPRESSION, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
constexpr int kStrategies[] = {Z_DEFAULT_STRATEGY, Z_FILTERED, Z_HUFFMAN_ONLY, Z_RLE, Z_FIXED};
constexpr int kMinWindowBits = 9;
constexpr int kMaxWindowBits = 15;

// Whether the client, and whether the server, keeps its window from one message to the next.
constexpr std::pair<bool, bool> kTakeovers[] = {
    {true, true}, {true, false}, {false, true}, {false, false}};

message_type_t Other(message_type_t type) {
  return type == message_type_t::kRequest ? message_type_t::kResponse : message_type_t::kRequest;
}

// How the two sides of a connection deflate their messages.
struct Cell {
  int level = Z_DEFAULT_COMPRESSION;
  int strategy = Z_DEFAULT_STRATEGY;
  int window_bits = kMaxWindowBits;
  // Whether the last block of each message is marked as the last one of a stream (RFC 7692,
  // section 7.2.3.4).
  bool final_blocks = false;
  // Whether a message of the client, and one of the server, can refer to the ones before it
  // (sections 7.1.1.1 and 7.1.1.2).
  bool client_takeover = true;
  bool server_takeover = true;

  bool takeover(message_type_t type) const {
    return type == message_type_t::kRequest ? client_takeover : server_takeover;
  }
};

Cell TakeoverCell(bool client_takeover, bool server_takeover) {
  Cell cell;
  cell.client_takeover = client_takeover;
  cell.server_takeover = server_takeover;
  return cell;
}

std::string Name(const Cell& cell) {
  return absl::Substitute(
      "level $0, strategy $1, window bits $2, final blocks $3, context takeover of the client $4 "
      "and of the server $5",
      cell.level, cell.strategy, cell.window_bits, cell.final_blocks, cell.client_takeover,
      cell.server_takeover);
}

// The connection of two sides that agreed on what the cell says: the Sec-WebSocket-Extensions
// header of the server names the parameters (RFC 7692, section 7.1).
Connection ConnectionOf(const Cell& cell) {
  Connection conn;
  conn.extensions = "permessage-deflate";
  if (!cell.client_takeover) {
    conn.extensions.append("; client_no_context_takeover");
  }
  if (!cell.server_takeover) {
    conn.extensions.append("; server_no_context_takeover");
  }
  if (cell.window_bits < kMaxWindowBits) {
    absl::StrAppend(&conn.extensions, "; client_max_window_bits=", cell.window_bits,
                    "; server_max_window_bits=", cell.window_bits);
  }
  return conn;
}

Deflater::Options OptionsOf(const Cell& cell, message_type_t type) {
  Deflater::Options options;
  options.level = cell.level;
  options.strategy = cell.strategy;
  options.window_bits = cell.window_bits;
  options.context_takeover = cell.takeover(type);
  options.final_blocks = cell.final_blocks;
  return options;
}

// A few cells, for what is tried in many ways with each of them.
constexpr size_t kFewCells = 6;
constexpr std::string_view kFewCellNames[kFewCells] = {
    "as_zlib_does_it",   "no_context_takeover",  "final_blocks",
    "final_blocks_only", "blocks_without_codes", "fixed_codes_and_a_small_window"};

std::vector<Cell> FewCells() {
  std::vector<Cell> cells(kFewCells);
  cells[1] = TakeoverCell(false, false);
  cells[2].final_blocks = true;
  cells[3] = TakeoverCell(false, false);
  cells[3].final_blocks = true;
  // Level 0 makes blocks without compression. Only the server keeps its window.
  cells[4] = TakeoverCell(false, true);
  cells[4].level = 0;
  // Only the client keeps its window.
  cells[5] = TakeoverCell(true, false);
  cells[5].strategy = Z_FIXED;
  cells[5].window_bits = kMinWindowBits;
  return cells;
}

// A way to put the payload of a message into frames.
struct Framing {
  std::string name;
  // The sizes of the payloads of the frames before the last one, which holds the rest.
  std::vector<size_t> sizes;
};

// The ways in which a payload of the given size is put into frames. The end of the payload of a
// compressed message is where its sender took the tail off, so that the last frames of one to
// four bytes cut the message where a receiver has to join it with the tail.
std::vector<Framing> Framings(size_t size) {
  constexpr size_t kMaxSizeForAFramePerByte = 400;

  std::vector<Framing> framings;
  framings.push_back({"one frame", {}});
  framings.push_back({"an empty first frame", {0}});
  framings.push_back({"an empty last frame", {size}});
  framings.push_back({"an empty frame in the middle", {size / 2, 0}});
  framings.push_back({"two empty frames first, and an empty last one", {0, 0, size}});
  framings.push_back({"three frames", {size / 3, size / 3}});
  for (size_t last = 1; last <= kDeflateTail.size() && last < size; ++last) {
    framings.push_back({absl::StrCat("a last frame of ", last, " bytes"), {size - last}});
  }
  if (size > 1 && size <= kMaxSizeForAFramePerByte) {
    framings.push_back({"a frame for each byte", std::vector<size_t>(size - 1, 1)});
  }
  return framings;
}

// Sets RSV1 of a frame of a message. On the first frame it says that the message is compressed,
// and no other frame may have it (RFC 7692, section 6.1).
void SetRsv1(size_t frame, Sent* sent) {
  char& first_byte = sent->wire[sent->frame_spans[frame].begin];
  first_byte = static_cast<char>(static_cast<uint8_t>(first_byte) | (kRsv1 << 4));
}

// Writes the messages of a connection whose two sides deflate as a cell says, and keeps what a
// receiver inflates: the payloads of the frames of each message.
class Writer {
 public:
  explicit Writer(const Cell& cell, uint64_t seed = 1)
      : conn_(ConnectionOf(cell)),
        client_(message_type_t::kRequest, Deflater::Options(), seed),
        server_(message_type_t::kResponse, Deflater::Options(), seed + 1),
        client_deflater_(OptionsOf(cell, message_type_t::kRequest)),
        server_deflater_(OptionsOf(cell, message_type_t::kResponse)) {}

  const Connection& conn() const { return conn_; }
  const std::vector<Sent>& sent() const { return sent_; }
  // The payloads of the frames of each message, joined.
  const std::vector<std::string>& bodies() const { return bodies_; }

  // The payload of a compressed message that the side deflates next from the given bytes. A
  // message that the side flushes in the middle is the results for its parts, with the tail
  // between them (RFC 7692, section 7.2.3.5).
  std::string Deflate(message_type_t type, std::string_view plain) {
    Deflater& deflater = type == message_type_t::kRequest ? client_deflater_ : server_deflater_;
    return deflater.Deflate(plain);
  }

  // Sends a message that is not compressed, or a control frame.
  void Send(message_type_t type, uint8_t opcode, std::string_view payload,
            const std::vector<size_t>& sizes = {}) {
    Add(type, opcode, payload, payload, false, sizes);
  }

  // Sends a compressed message that the side deflates from the given payload.
  void SendDeflated(message_type_t type, uint8_t opcode, std::string_view plain,
                    const std::vector<size_t>& sizes = {}) {
    const std::string body = Deflate(type, plain);
    Add(type, opcode, plain, body, true, sizes);
  }

  // Sends a compressed message whose frames hold the given bytes. The payload is what the
  // sender means by them.
  void SendBody(message_type_t type, uint8_t opcode, std::string_view plain, std::string_view body,
                const std::vector<size_t>& sizes = {}) {
    Add(type, opcode, plain, body, true, sizes);
  }

  // Changes a message on its way: its frames hold the given bytes in the place of the ones that
  // its sender wrote.
  void ChangeOnTheWay(size_t index, std::string_view body) {
    const Sent& was = sent_[index];
    Sent sent = Frames(was.type, was.opcode, was.payload, body, was.compressed, sizes_[index]);
    sent.timestamp_ns = was.timestamp_ns;
    sent_[index] = std::move(sent);
    bodies_[index] = std::string(body);
  }

  // Sets RSV1 of a frame of a message on its way.
  void SetRsv1OnTheWay(size_t index, size_t frame) { SetRsv1(frame, &sent_[index]); }

 private:
  Sent Frames(message_type_t type, uint8_t opcode, std::string_view plain, std::string_view body,
              bool compressed, const std::vector<size_t>& sizes) {
    Endpoint& endpoint = type == message_type_t::kRequest ? client_ : server_;
    Shape shape;
    shape.frame_sizes = sizes;
    // The endpoint puts the bytes into frames as they are.
    Sent sent = endpoint.Message(opcode, body, shape);
    if (compressed) {
      SetRsv1(0, &sent);
      sent.compressed = true;
    }
    sent.payload = std::string(plain);
    return sent;
  }

  void Add(message_type_t type, uint8_t opcode, std::string_view plain, std::string_view body,
           bool compressed, const std::vector<size_t>& sizes) {
    sent_.push_back(Frames(type, opcode, plain, body, compressed, sizes));
    sent_.back().timestamp_ns = kTimestampStepNs * sent_.size();
    bodies_.emplace_back(body);
    sizes_.push_back(sizes);
  }

  const Connection conn_;
  // The endpoints put payloads into frames, and the client masks them. They deflate nothing.
  Endpoint client_;
  Endpoint server_;
  Deflater client_deflater_;
  Deflater server_deflater_;
  std::vector<Sent> sent_;
  std::vector<std::string> bodies_;
  std::vector<std::vector<size_t>> sizes_;
};

// The first distance of each of the codes for the distance of a match, and how many bits follow
// the code to say which of its distances is meant (RFC 1951, section 3.2.5).
constexpr size_t kDistanceBase[] = {1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                                    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                                    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr int kDistanceExtraBits[] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                      6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

// Writes the payload of a compressed message bit by bit (RFC 1951), with nothing of zlib, and
// keeps what it inflates to. It writes what zlib does not: a match from as far back as the
// window reaches, and a match with bytes that its stream never held.
class BlockWriter {
 public:
  BlockWriter() = default;

  // A writer for a message that follows the given bytes in its stream, which its matches can
  // reach.
  explicit BlockWriter(std::string_view history) : text_(history), history_size_(history.size()) {}

  const std::string& bytes() const { return bytes_; }
  std::string plain() const { return text_.substr(history_size_); }

  // Blocks without compression, each of which holds up to 65535 bytes (RFC 1951, section
  // 3.2.4).
  void Stored(std::string_view data) {
    constexpr size_t kMaxStoredSize = 65535;
    for (size_t pos = 0; pos < data.size(); pos += kMaxStoredSize) {
      const std::string_view block = data.substr(pos, kMaxStoredSize);
      BlockHeader(kStoredBlock);
      bit_ = 0;
      Bits(block.size(), 16);
      Bits(~block.size() & 0xffff, 16);
      bytes_.append(block);
      text_.append(block);
    }
  }

  // Begins a block with the fixed codes (RFC 1951, section 3.2.6).
  void BeginFixed() { BlockHeader(kFixedBlock); }

  void Literals(std::string_view data) {
    for (const char value : data) {
      LiteralOrLength(static_cast<uint8_t>(value));
      text_.push_back(value);
    }
  }

  // A match of 258 bytes, the longest that there is, with the bytes that begin the given
  // distance back. A match that reaches back beyond the beginning of its stream stands for
  // nothing: "a distance cannot refer past the beginning of the output stream" (RFC 1951,
  // section 3.2.3).
  void Match(size_t distance) {
    constexpr uint32_t kLongestLengthCode = 285;
    constexpr int kDistanceCodeBits = 5;
    CHECK_GE(distance, 1U);
    CHECK_LE(distance, kWindowSize);
    LiteralOrLength(kLongestLengthCode);
    size_t code = std::size(kDistanceBase) - 1;
    while (kDistanceBase[code] > distance) {
      --code;
    }
    Code(code, kDistanceCodeBits);
    Bits(distance - kDistanceBase[code], kDistanceExtraBits[code]);
    if (distance > text_.size()) {
      return;
    }
    for (size_t i = 0; i < kMaxMatch; ++i) {
      text_.push_back(text_[text_.size() - distance]);
    }
  }

  // Ends a block with codes.
  void EndBlock() { LiteralOrLength(kEndOfBlock); }

  // Ends the message as its sender does: with a block without compression and without bytes,
  // of which the last four bytes are left out (RFC 7692, section 7.2.1).
  void Flush() {
    BlockHeader(kStoredBlock);
    bit_ = 0;
  }

 private:
  // The types of blocks (RFC 1951, section 3.2.3), and the code that ends a block.
  static constexpr uint32_t kStoredBlock = 0;
  static constexpr uint32_t kFixedBlock = 1;
  static constexpr uint32_t kEndOfBlock = 256;

  void PutBit(uint32_t bit) {
    if (bit_ == 0) {
      bytes_.push_back('\0');
    }
    if (bit != 0) {
      bytes_.back() = static_cast<char>(static_cast<uint8_t>(bytes_.back()) | (1U << bit_));
    }
    bit_ = (bit_ + 1) % 8;
  }

  // Bits of a value, the lowest one first, which is how all but the codes are written (RFC
  // 1951, section 3.1.1).
  void Bits(uint64_t value, int count) {
    for (int i = 0; i < count; ++i) {
      PutBit((value >> i) & 1);
    }
  }

  // A Huffman code, the highest bit first.
  void Code(uint64_t code, int count) {
    for (int i = count - 1; i >= 0; --i) {
      PutBit((code >> i) & 1);
    }
  }

  // The three bits that a block begins with. None of the blocks is marked as the last one.
  void BlockHeader(uint32_t type) {
    Bits(0, 1);
    Bits(type, 2);
  }

  // The fixed code of a literal, of the end of a block, or of the length of a match.
  void LiteralOrLength(uint32_t value) {
    if (value <= 143) {
      Code(0x30 + value, 8);
    } else if (value <= 255) {
      Code(0x190 + value - 144, 9);
    } else if (value <= 279) {
      Code(value - 256, 7);
    } else {
      Code(0xc0 + value - 280, 8);
    }
  }

  std::string bytes_;
  // The bytes before the message, and what the message inflates to.
  std::string text_;
  size_t history_size_ = 0;
  // How many bits of the last byte are written.
  int bit_ = 0;
};

// The payload of a compressed message of the given number of zeros, which is about a thousandth
// of that number of bytes. zlib is given the zeros piece by piece.
std::string DeflatedZeros(size_t size) {
  constexpr size_t kPieceSize = 65536;
  constexpr size_t kBlockSize = 16384;
  constexpr int kMemLevel = 8;

  z_stream zs = {};
  CHECK_EQ(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, kMemLevel,
                        Z_DEFAULT_STRATEGY),
           Z_OK);
  const std::string zeros(kPieceSize, '\0');
  std::string out;
  char block[kBlockSize];
  size_t left = size;
  do {
    const size_t piece = std::min(left, kPieceSize);
    left -= piece;
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(zeros.data()));
    zs.avail_in = piece;
    const int flush = left == 0 ? Z_SYNC_FLUSH : Z_NO_FLUSH;
    do {
      zs.next_out = reinterpret_cast<Bytef*>(block);
      zs.avail_out = kBlockSize;
      const int ret = deflate(&zs, flush);
      // Z_BUF_ERROR says that there was nothing to do.
      CHECK(ret == Z_OK || ret == Z_BUF_ERROR) << "deflate: " << ret;
      out.append(block, kBlockSize - zs.avail_out);
    } while (zs.avail_out == 0);
  } while (left > 0);
  deflateEnd(&zs);

  CHECK(absl::EndsWith(out, kDeflateTail));
  out.resize(out.size() - kDeflateTail.size());
  return out;
}

std::string FlipBit(std::string_view bytes, size_t bit) {
  std::string flipped(bytes);
  flipped[bit / 8] = static_cast<char>(static_cast<uint8_t>(flipped[bit / 8]) ^ (1U << (bit % 8)));
  return flipped;
}

// Inflates the compressed messages of one side as a receiver does that follows RFC 7692,
// section 7.2.2. It is written on zlib alone, and shares nothing with the tracer.
class Receiver : public NotCopyMoveable {
 public:
  Receiver() { CHECK_EQ(inflateInit2(&zs_, -MAX_WBITS), Z_OK); }
  ~Receiver() { inflateEnd(&zs_); }

  // Starts with an empty window, as the receiver of a side does for each message if the side
  // does not keep its window.
  void StartAnew() {
    CHECK_EQ(inflateReset(&zs_), Z_OK);
    window_.clear();
  }

  // Inflates the payload of a message, with the tail after it. Returns false if the bytes are
  // not what a deflate stream holds there, or if they inflate to more than the tracer inflates.
  bool Inflate(std::string_view body, std::string* plain) {
    constexpr size_t kBlockSize = 16384;
    const std::string in = absl::StrCat(body, kDeflateTail);
    zs_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs_.avail_in = in.size();

    char block[kBlockSize];
    while (true) {
      zs_.next_out = reinterpret_cast<Bytef*>(block);
      zs_.avail_out = kBlockSize;
      const int ret = inflate(&zs_, Z_NO_FLUSH);
      // Z_BUF_ERROR says that there was nothing to do.
      if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
        return false;
      }
      const size_t produced = kBlockSize - zs_.avail_out;
      plain->append(block, produced);
      if (plain->size() > kMaxInflatedSize) {
        return false;
      }
      window_.append(block, produced);
      if (window_.size() > kWindowSize) {
        window_.erase(0, window_.size() - kWindowSize);
      }

      if (ret == Z_STREAM_END) {
        // zlib stops at a block that is marked as the last one. The next block follows at the
        // next byte, and can refer to what came before (RFC 7692, section 7.2.1): for zlib that
        // is a new stream, with what came before as its dictionary.
        CHECK_EQ(inflateReset(&zs_), Z_OK);
        if (!window_.empty()) {
          CHECK_EQ(inflateSetDictionary(&zs_, reinterpret_cast<const Bytef*>(window_.data()),
                                        window_.size()),
                   Z_OK);
        }
        if (zs_.avail_in == 0) {
          break;
        }
        continue;
      }
      // zlib has taken all of the bytes once it leaves room in the block.
      if (zs_.avail_out != 0) {
        break;
      }
    }
    return true;
  }

 private:
  z_stream zs_ = {};
  // The end of what the stream inflated to: what a match can reach.
  std::string window_;
};

// How the compressed messages of a side are inflated.
enum class Mode {
  // Not at all.
  kNotInflated,
  // Each message with an empty window (RFC 7692, sections 7.1.1.1 and 7.1.1.2).
  kEachMessage,
  // The messages as one stream.
  kOneStream,
};

struct Modes {
  Mode client = Mode::kNotInflated;
  Mode server = Mode::kNotInflated;
};

Mode ModeOf(bool negotiated, bool takeover) {
  if (!negotiated) {
    return Mode::kNotInflated;
  }
  return takeover ? Mode::kOneStream : Mode::kEachMessage;
}

Modes ModesOf(const Cell& cell) {
  Modes modes;
  modes.client = ModeOf(true, cell.client_takeover);
  modes.server = ModeOf(true, cell.server_takeover);
  return modes;
}

// The record of a compressed message that is not inflated: its payload is removed, and its size
// is the one that it has on the wire.
Record Removed(const Sent& sent, const Connection& conn, const Limits& limits) {
  Record record = FrameRecord(sent, conn, limits);
  record.msg.payload = std::string(kRemovedCompressed);
  record.msg.payload_size = sent.wire_payload_size;
  record.msg.removed = true;
  return record;
}

// The records that are expected of the messages if their sides are inflated the given ways:
// what a receiver makes of the bytes of each compressed message. Once a message of a side that
// keeps its window cannot be inflated, no later message of that side is inflated: the window
// that it would need is not known.
std::vector<Record> Received(const Writer& writer, const Limits& limits, const Modes& modes) {
  Receiver client;
  Receiver server;
  bool client_broken = false;
  bool server_broken = false;

  std::vector<Record> records;
  for (size_t i = 0; i < writer.sent().size(); ++i) {
    const Sent& sent = writer.sent()[i];
    if (!sent.compressed) {
      records.push_back(FrameRecord(sent, writer.conn(), limits));
      continue;
    }
    const bool request = sent.type == message_type_t::kRequest;
    const Mode mode = request ? modes.client : modes.server;
    Receiver* receiver = request ? &client : &server;
    bool* broken = request ? &client_broken : &server_broken;

    std::string plain;
    bool inflated = false;
    if (mode == Mode::kEachMessage) {
      receiver->StartAnew();
      inflated = receiver->Inflate(writer.bodies()[i], &plain);
    } else if (mode == Mode::kOneStream && !*broken) {
      inflated = receiver->Inflate(writer.bodies()[i], &plain);
      *broken = !inflated;
    }

    Record record = Removed(sent, writer.conn(), limits);
    if (inflated) {
      record.msg.payload = plain.substr(0, limits.kept());
      record.msg.payload_size = plain.size();
      record.msg.removed = false;
    }
    records.push_back(std::move(record));
  }
  return records;
}

// Whether the records hold no more than the tracer may show: a payload up to the limit, a
// message that is inflated to no more than the tracer inflates, and nothing but the reason in
// the place of a payload that was removed.
::testing::AssertionResult WithinBounds(const std::vector<Record>& records, const Limits& limits) {
  for (const Record& record : records) {
    const Message& msg = record.msg;
    const bool reason = msg.payload == kRemovedCompressed || msg.payload == kRemovedIncomplete;
    const bool too_large = !msg.removed && msg.compressed && msg.payload_size > kMaxInflatedSize;
    if (msg.payload.size() > limits.kept() || (msg.removed && !reason) || too_large) {
      return ::testing::AssertionFailure()
             << "a record holds more than the tracer may show:\n  " << Describe(record);
    }
  }
  return ::testing::AssertionSuccess();
}

// Whether the tracer makes the expected records of events whose frames are all valid.
::testing::AssertionResult Makes(const Connection& conn, const std::vector<Chunk>& chunks,
                                 Pipeline::Processing processing,
                                 const std::vector<Record>& expected) {
  Pipeline pipeline(conn);
  const std::vector<Record> records = pipeline.Run(chunks, processing);
  if (pipeline.error_count() != 0 || pipeline.invalid_frames() != 0) {
    return ::testing::AssertionFailure() << pipeline.error_count() << " errors, and "
                                         << pipeline.invalid_frames() << " invalid frames";
  }
  const ::testing::AssertionResult within_bounds = WithinBounds(records, CurrentLimits());
  if (!within_bounds) {
    return within_bounds;
  }
  return SameRecords(records, expected);
}

// Whether the tracer makes the expected records of the messages whichever way their bytes
// arrive: each write in one event, and in events of each of the given sizes, with records made
// after each of them.
::testing::AssertionResult Delivered(const Connection& conn, const std::vector<Sent>& sent,
                                     const std::vector<Record>& expected,
                                     const std::vector<size_t>& event_sizes = {}) {
  const std::vector<Chunk> whole = WholeWrites(sent);
  for (const Pipeline::Processing processing : kProcessings) {
    const ::testing::AssertionResult made = Makes(conn, whole, processing, expected);
    if (!made) {
      return ::testing::AssertionFailure() << made.message() << "\n  with a write in one event, "
                                           << magic_enum::enum_name(processing);
    }
  }
  for (const size_t size : event_sizes) {
    const ::testing::AssertionResult made =
        Makes(conn, CutEvery(whole, size), Pipeline::Processing::kAfterEachEvent, expected);
    if (!made) {
      return ::testing::AssertionFailure()
             << made.message() << "\n  in events of " << size << " bytes";
    }
  }
  return ::testing::AssertionSuccess();
}

// Whether, without reconstruction, no compressed message is shown: each is a record with the
// size that the message has on the wire.
::testing::AssertionResult NotInflatedWithoutTheFlag(const Writer& writer) {
  PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, false);
  return Delivered(writer.conn(), writer.sent(),
                   FrameRecords(writer.sent(), writer.conn(), CurrentLimits()));
}

std::vector<Record> RecordsOf(const Connection& conn, const std::vector<Chunk>& chunks,
                              Pipeline::Processing processing) {
  Pipeline pipeline(conn);
  return pipeline.Run(chunks, processing);
}

// The messages of a writer as a scenario, each of them one write, for what the library says
// about scenarios.
Scenario ScenarioOf(const Writer& writer) {
  Scenario scenario;
  scenario.name = "deflate";
  scenario.conn = writer.conn();
  scenario.writes = writer.sent();
  scenario.messages = writer.sent();
  return scenario;
}

// Whether the records of a side start with the first of the expected ones and end with the last
// of them, as many of each as given. What is between them is not compared.
::testing::AssertionResult SameAtBothEnds(const std::vector<Record>& records,
                                          const std::vector<Record>& expected, message_type_t type,
                                          size_t first, size_t last) {
  const std::vector<std::string> actual_lines = DescribeSide(records, type);
  const std::vector<std::string> expected_lines = DescribeSide(expected, type);
  CHECK_LE(first + last, expected_lines.size());
  if (actual_lines.size() < first + last) {
    return ::testing::AssertionFailure()
           << magic_enum::enum_name(type) << " side: " << actual_lines.size()
           << " records, expected " << first + last << " or more";
  }
  for (size_t i = 0; i < first + last; ++i) {
    // The first ones are counted from the beginning, and the last ones from the end.
    const size_t from_end = first + last - i;
    const bool at_end = i >= first;
    const std::string& actual =
        at_end ? actual_lines[actual_lines.size() - from_end] : actual_lines[i];
    const std::string& wanted =
        at_end ? expected_lines[expected_lines.size() - from_end] : expected_lines[i];
    if (actual != wanted) {
      return ::testing::AssertionFailure()
             << magic_enum::enum_name(type) << " side, record "
             << (at_end ? absl::StrCat(from_end, " from the end") : absl::StrCat(i))
             << "\n  actual:   " << actual << "\n  expected: " << wanted;
    }
  }
  return ::testing::AssertionSuccess();
}

struct Payload {
  std::string name;
  std::string bytes;
};

// Payloads of each kind, a few bytes of each.
std::vector<Payload> ShortPayloads(Rng* rng) {
  std::vector<Payload> payloads;
  payloads.push_back({"nothing", ""});
  payloads.push_back({"one byte", "x"});
  payloads.push_back({"a few bytes", "Hello"});
  payloads.push_back({"text", rng->Text(120)});
  payloads.push_back({"bytes", rng->Bytes(120)});
  payloads.push_back({"a run", std::string(300, 'r')});
  return payloads;
}

// Payloads that are longer than the smallest window that a side can have.
std::vector<Payload> LongerPayloads(Rng* rng) {
  std::vector<Payload> payloads;
  payloads.push_back({"text beyond a small window", rng->Text(3000)});
  payloads.push_back({"bytes beyond a small window", rng->Bytes(2000)});
  payloads.push_back({"a run beyond a small window", std::string(5000, 'r')});
  return payloads;
}

// Has each side send each payload compressed, twice, in a framing that changes from one message
// to the next, with messages that are not compressed and control frames between them. A side
// that keeps its window deflates what it sends for the second time to references to the first.
void SendEach(const std::vector<Payload>& payloads, size_t first_framing, Writer* writer) {
  constexpr int kTimes = 2;
  size_t n = first_framing;
  for (int i = 0; i < kTimes; ++i) {
    for (const Payload& payload : payloads) {
      for (const message_type_t type : kSides) {
        const std::string body = writer->Deflate(type, payload.bytes);
        const std::vector<Framing> framings = Framings(body.size());
        writer->SendBody(type, n % 2 == 0 ? kOpText : kOpBinary, payload.bytes, body,
                         framings[n % framings.size()].sizes);
        ++n;
      }
      writer->Send(message_type_t::kRequest, kOpText, "not compressed");
      writer->Send(message_type_t::kResponse, kOpPing, "ping");
    }
  }
}

// What the two sides of a short connection send: compressed messages that repeat one another,
// in one frame and in several, with messages that are not compressed and control frames between
// them.
void SendConversation(Writer* writer) {
  constexpr std::string_view kRepeated = "a message that a side sends more than once";
  constexpr int kTimes = 2;
  for (int i = 0; i < kTimes; ++i) {
    for (const message_type_t type : kSides) {
      writer->SendDeflated(type, kOpText, kRepeated);
      writer->Send(type, kOpText, "a message that is not compressed");
      writer->SendDeflated(type, kOpText, kRepeated, {4, 7});
      writer->Send(type, kOpPing, "ping");
      writer->SendDeflated(type, kOpBinary, "and another one, which is sent once");
    }
  }
}

// Sends many small messages of both sides: most of them compressed, in any framing, one in
// three a message that was sent before, with messages that are not compressed and control
// frames among them.
void SendManySmall(size_t messages, Rng* rng, Writer* writer) {
  std::vector<std::string> said;
  for (size_t i = 0; i < messages; ++i) {
    const message_type_t type =
        rng->OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
    const uint64_t kind = rng->Below(10);
    if (kind == 0) {
      const uint8_t opcode = rng->OneIn(2) ? kOpPing : kOpPong;
      writer->Send(type, opcode, rng->Text(rng->Below(20)));
      continue;
    }
    std::string payload = rng->OneIn(2) ? rng->Text(rng->Below(200)) : rng->Bytes(rng->Below(60));
    if (!said.empty() && rng->OneIn(3)) {
      payload = rng->Pick(said);
    }
    said.push_back(payload);
    if (kind <= 2) {
      writer->Send(type, kOpText, payload);
      continue;
    }
    const uint8_t opcode = rng->OneIn(2) ? kOpText : kOpBinary;
    const std::string body = writer->Deflate(type, payload);
    const std::vector<Framing> framings = Framings(body.size());
    writer->SendBody(type, opcode, payload, body, rng->Pick(framings).sizes);
  }
}

// A cell that zlib is told at random.
Cell RandomCell(Rng* rng) {
  Cell cell;
  cell.level = kLevels[rng->Below(std::size(kLevels))];
  cell.strategy = kStrategies[rng->Below(std::size(kStrategies))];
  cell.window_bits = static_cast<int>(rng->Between(kMinWindowBits, kMaxWindowBits));
  cell.final_blocks = rng->OneIn(4);
  cell.client_takeover = rng->OneIn(2);
  cell.server_takeover = rng->OneIn(2);
  return cell;
}

// The compressed messages that RFC 7692 gives as examples, in the order of its sections 7.2.3.1
// to 7.2.3.6.
struct Example {
  std::string body;
  std::string_view plain;
  // Whether the message refers to the one before it.
  bool refers_back = false;
};

std::vector<Example> Examples() {
  return {
      // "Hello" in one block with the fixed codes.
      {std::string("\xf2\x48\xcd\xc9\xc9\x07\x00", 7), "Hello"},
      // "Hello" once more, as a match with the first one.
      {std::string("\xf2\x00\x11\x00\x00", 5), "Hello", true},
      // A block without compression.
      {std::string("\x00\x05\x00\xfa\xff\x48\x65\x6c\x6c\x6f\x00", 11), "Hello"},
      // A block that is marked as the last one of a stream.
      {std::string("\xf3\x48\xcd\xc9\xc9\x07\x00\x00", 8), "Hello"},
      // Two blocks, between which the sender flushed.
      {std::string("\xf2\x48\x05\x00\x00\x00\xff\xff\xca\xc9\xc9\x07\x00", 13), "Hello"},
      // A message without bytes.
      {std::string("\x00", 1), ""},
  };
}

class DeflateOracleTest : public ::testing::Test {
 protected:
  void SetUp() override { FLAGS_stirling_websocket_reconstruct_messages = true; }
  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }
};

// A test with parameters for which messages are reconstructed.
template <typename TParam>
class ReconstructedTest : public ::testing::TestWithParam<TParam> {
 protected:
  void SetUp() override { FLAGS_stirling_websocket_reconstruct_messages = true; }
  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }
};

TEST_F(DeflateOracleTest, TheFramesOfTheRfc) {
  const std::vector<Example> examples = Examples();
  const Cell cell;
  Writer writer(cell);

  // RFC 7692, section 7.2.3.1 gives the frames of "Hello" as they are without masking, in one
  // frame and in two, and section 7.2.3.3 those of a block without compression.
  writer.SendBody(message_type_t::kResponse, kOpText, "Hello", examples[0].body);
  EXPECT_EQ(writer.sent().back().wire, std::string("\xc1\x07\xf2\x48\xcd\xc9\xc9\x07\x00", 9));
  writer.SendBody(message_type_t::kResponse, kOpText, "Hello", examples[0].body, {3});
  EXPECT_EQ(writer.sent().back().wire,
            std::string("\x41\x03\xf2\x48\xcd\x80\x04\xc9\xc9\x07\x00", 11));
  writer.SendBody(message_type_t::kResponse, kOpText, "Hello", examples[2].body);
  EXPECT_EQ(writer.sent().back().wire,
            std::string("\xc1\x0b\x00\x05\x00\xfa\xff\x48\x65\x6c\x6c\x6f\x00", 13));

  EXPECT_TRUE(Delivered(writer.conn(), writer.sent(),
                        FrameRecords(writer.sent(), writer.conn(), CurrentLimits()), {1}));
}

TEST_F(DeflateOracleTest, TheExamplesOfTheRfc) {
  const std::vector<Example> examples = Examples();
  // The example that refers to the message before it comes after each of the others.
  constexpr size_t kOrder[] = {0, 1, 2, 1, 3, 1, 4, 1, 5, 1};
  // How many ways there are to put a payload of a few bytes into frames.
  const size_t framings = Framings(examples[0].body.size()).size();
  const Limits limits = CurrentLimits();

  for (const auto& [client_takeover, server_takeover] : kTakeovers) {
    const Cell cell = TakeoverCell(client_takeover, server_takeover);
    for (size_t f = 0; f < framings; ++f) {
      Writer writer(cell);
      std::vector<bool> refers_back;
      for (const message_type_t type : kSides) {
        for (const size_t e : kOrder) {
          const Example& example = examples[e];
          const std::vector<Framing> of_the_body = Framings(example.body.size());
          writer.SendBody(type, kOpText, example.plain, example.body,
                          of_the_body[f % of_the_body.size()].sizes);
          refers_back.push_back(example.refers_back);
          // A message that is not compressed is not part of the window (section 7.2.3.2).
          writer.Send(type, kOpText, "World");
          refers_back.push_back(false);
        }
      }

      std::vector<Record> expected = FrameRecords(writer.sent(), writer.conn(), limits);
      for (size_t i = 0; i < expected.size(); ++i) {
        const Sent& sent = writer.sent()[i];
        // Without the window that the message before it left, the bytes are no deflate stream.
        if (refers_back[i] && !cell.takeover(sent.type)) {
          expected[i] = Removed(sent, writer.conn(), limits);
        }
      }
      const std::string what = absl::Substitute("$0; framing $1", Name(cell), f);
      // The receiver that other tests take for their oracle makes the same of the examples.
      ASSERT_TRUE(SameRecords(Received(writer, limits, ModesOf(cell)), expected)) << what;
      ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {1, 3})) << what;
      ASSERT_TRUE(NotInflatedWithoutTheFlag(writer)) << what;
    }
  }
}

class DeflateMatrixTest : public ReconstructedTest<std::tuple<int, int>> {
 protected:
  // The cell of the test, with the rest of what a cell says left as it is.
  Cell BaseCell() const {
    Cell cell;
    cell.level = std::get<0>(GetParam());
    cell.strategy = std::get<1>(GetParam());
    return cell;
  }
};

TEST_P(DeflateMatrixTest, MessagesOfEveryShape) {
  uint64_t seed = 0;
  for (int window_bits = kMinWindowBits; window_bits <= kMaxWindowBits; ++window_bits) {
    for (const bool final_blocks : {false, true}) {
      for (const auto& [client_takeover, server_takeover] : kTakeovers) {
        Cell cell = BaseCell();
        cell.window_bits = window_bits;
        cell.final_blocks = final_blocks;
        cell.client_takeover = client_takeover;
        cell.server_takeover = server_takeover;

        ++seed;
        Rng rng(seed);
        std::vector<Payload> payloads = ShortPayloads(&rng);
        for (Payload& payload : LongerPayloads(&rng)) {
          payloads.push_back(std::move(payload));
        }
        Writer writer(cell, seed);
        SendEach(payloads, seed, &writer);

        const std::string what = absl::Substitute("$0; seed $1", Name(cell), seed);
        const std::vector<Record> expected =
            FrameRecords(writer.sent(), writer.conn(), CurrentLimits());
        ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {61})) << what;
        ASSERT_TRUE(NotInflatedWithoutTheFlag(writer)) << what;
      }
    }
  }
}

std::string LevelAndStrategyName(const ::testing::TestParamInfo<std::tuple<int, int>>& info) {
  constexpr std::string_view kStrategyNames[] = {"default_strategy", "filtered", "huffman_only",
                                                 "rle", "fixed"};
  const int level = std::get<0>(info.param);
  const int strategy = std::get<1>(info.param);
  return absl::StrCat(level < 0 ? "default_level" : absl::StrCat("level_", level), "_",
                      kStrategyNames[strategy]);
}

INSTANTIATE_TEST_SUITE_P(Deflate, DeflateMatrixTest,
                         ::testing::Combine(::testing::ValuesIn(kLevels),
                                            ::testing::ValuesIn(kStrategies)),
                         LevelAndStrategyName);

class DeflateLargeTest : public DeflateMatrixTest {};

TEST_P(DeflateLargeTest, MessagesAroundTheWindowAndBeyondTheLimit) {
  // Sizes around the one of the window, around twice that, and beyond the size up to which a
  // message is kept.
  constexpr size_t kSizes[] = {32767, 32768, 32769, 65535, 65536, 65537, 100000, 300000};
  constexpr size_t kKinds = 3;

  uint64_t seed = 0;
  for (const int window_bits : {kMinWindowBits, kMaxWindowBits}) {
    for (const bool final_blocks : {false, true}) {
      for (const bool takeover : {true, false}) {
        Cell cell = BaseCell();
        cell.window_bits = window_bits;
        cell.final_blocks = final_blocks;
        cell.client_takeover = takeover;
        cell.server_takeover = takeover;

        ++seed;
        Rng rng(seed);
        Writer writer(cell, seed);
        // One side sends the large messages. The kind of the payload and the framing change
        // from one message to the next, and from one cell to the next.
        const message_type_t type = kSides[seed % std::size(kSides)];
        size_t n = seed;
        for (const size_t size : kSizes) {
          std::string payload(size, 'r');
          if (n % kKinds == 0) {
            payload = rng.Text(size);
          } else if (n % kKinds == 1) {
            payload = rng.Bytes(size);
          }
          const std::string body = writer.Deflate(type, payload);
          const std::vector<Framing> framings = Framings(body.size());
          writer.SendBody(type, kOpBinary, payload, body, framings[n % framings.size()].sizes);
          writer.SendDeflated(Other(type), kOpText, rng.Text(100));
          writer.Send(type, kOpPing, "ping");
          ++n;
        }

        const std::string what = absl::Substitute("$0; seed $1", Name(cell), seed);
        const std::vector<Record> expected =
            FrameRecords(writer.sent(), writer.conn(), CurrentLimits());
        ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {kMaxEventSize})) << what;
        ASSERT_TRUE(NotInflatedWithoutTheFlag(writer)) << what;
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Deflate, DeflateLargeTest,
                         ::testing::Combine(::testing::Values(0, 1, 6, 9),
                                            ::testing::ValuesIn(kStrategies)),
                         LevelAndStrategyName);

class DeflateFramingTest : public ReconstructedTest<size_t> {
 protected:
  DeflateFramingTest() : cell_(FewCells()[GetParam()]) {}

  const Cell cell_;
};

TEST_P(DeflateFramingTest, EveryShapeInEveryFraming) {
  Rng rng(GetParam() + 1);
  const Limits limits = CurrentLimits();
  for (const Payload& payload : ShortPayloads(&rng)) {
    for (const message_type_t type : kSides) {
      // How many framings there are follows from what the payload deflates to.
      for (size_t f = 0;; ++f) {
        Writer writer(cell_);
        const std::string body = writer.Deflate(type, payload.bytes);
        const std::vector<Framing> framings = Framings(body.size());
        if (f == framings.size()) {
          break;
        }
        writer.SendBody(type, kOpBinary, payload.bytes, body, framings[f].sizes);
        writer.Send(Other(type), kOpText, "not compressed");
        // Once more, which a side that keeps its window deflates to a reference.
        const std::string again = writer.Deflate(type, payload.bytes);
        const std::vector<Framing> of_the_second = Framings(again.size());
        writer.SendBody(type, kOpText, payload.bytes, again,
                        of_the_second[f % of_the_second.size()].sizes);
        writer.SendDeflated(Other(type), kOpText, payload.bytes);
        writer.SendDeflated(type, kOpText, "and the stream goes on");

        const std::string what =
            absl::Substitute("$0; $1 side, $2, $3", Name(cell_), magic_enum::enum_name(type),
                             payload.name, framings[f].name);
        const std::vector<Record> expected = FrameRecords(writer.sent(), writer.conn(), limits);
        ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {1, 2, 3, 5})) << what;
        ASSERT_TRUE(NotInflatedWithoutTheFlag(writer)) << what;
      }
    }
  }
}

TEST_P(DeflateFramingTest, AMessageThatItsSenderFlushedInTheMiddle) {
  // The parts of a message between which its sender flushes: the tail stays where it does (RFC
  // 7692, section 7.2.3.5). One of the parts has no bytes.
  constexpr std::string_view kParts[] = {"Hello, ", "", "hello, hello"};
  const Limits limits = CurrentLimits();

  for (const message_type_t type : kSides) {
    // A cut at each byte of the message, among them the ones in and around the tails, and a
    // frame for each of its bytes.
    for (size_t cut = 0;; ++cut) {
      Writer writer(cell_);
      std::string plain;
      std::string body;
      std::vector<size_t> around_the_tails;
      for (const std::string_view part : kParts) {
        if (!body.empty()) {
          around_the_tails.push_back(body.size());
          body.append(kDeflateTail);
          around_the_tails.push_back(body.size());
        }
        body.append(writer.Deflate(type, part));
        plain.append(part);
      }
      if (cut > body.size() + 1) {
        break;
      }

      // The sizes of the frames before the last one.
      std::vector<size_t> sizes = {cut};
      if (cut == body.size()) {
        sizes.assign(body.size() - 1, 1);
      } else if (cut == body.size() + 1) {
        // Each tail in a frame of its own.
        sizes.clear();
        size_t begin = 0;
        for (const size_t end : around_the_tails) {
          sizes.push_back(end - begin);
          begin = end;
        }
      }
      writer.SendBody(type, kOpText, plain, body, sizes);
      writer.Send(Other(type), kOpText, "not compressed");
      writer.SendDeflated(type, kOpText, plain);

      const std::string what =
          absl::Substitute("$0; $1 side, framing $2 of a payload of $3 bytes", Name(cell_),
                           magic_enum::enum_name(type), cut, body.size());
      const std::vector<Record> expected = FrameRecords(writer.sent(), writer.conn(), limits);
      ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {1, 4})) << what;
    }
  }
}

std::string FewCellName(const ::testing::TestParamInfo<size_t>& info) {
  return std::string(kFewCellNames[info.param]);
}

INSTANTIATE_TEST_SUITE_P(Deflate, DeflateFramingTest, ::testing::Range<size_t>(0, kFewCells),
                         FewCellName);

TEST_F(DeflateOracleTest, AMessageRefersToOneThatWasSentLongBefore) {
  constexpr size_t kSize = 300;
  // zlib does not write a match from further back than the window less 262 bytes (MAX_DIST in
  // its deflate.h). A peer may: the test after this one writes such matches by hand.
  constexpr size_t kReachOfZlib = kWindowSize - 262;
  constexpr size_t kDistances[] = {kSize,
                                   kSize + 1,
                                   1000,
                                   32000,
                                   kReachOfZlib - 1,
                                   kReachOfZlib,
                                   kReachOfZlib + 1,
                                   kWindowSize - 1,
                                   kWindowSize,
                                   kWindowSize + 1,
                                   33000,
                                   2 * kWindowSize,
                                   100000};
  constexpr size_t kMaxSizeBetween = 7000;
  const Limits limits = CurrentLimits();
  const Cell cell;

  for (const size_t distance : kDistances) {
    for (const message_type_t type : kSides) {
      Rng rng(distance);
      Writer writer(cell);
      const std::string first = rng.Bytes(kSize);
      writer.SendDeflated(type, kOpBinary, first);

      // What the side sends compressed between the two: as many bytes as put the second that
      // far behind the first. What is not compressed is not part of the window (RFC 7692,
      // section 7.2.3.2), and neither is what the other side sends.
      size_t between = distance - kSize;
      while (between > 0) {
        const size_t size = std::min(between, kMaxSizeBetween);
        between -= size;
        writer.SendDeflated(type, kOpBinary, rng.Bytes(size));
        writer.Send(type, kOpText, rng.Text(50));
        writer.Send(type, kOpPing, "ping");
        writer.SendDeflated(Other(type), kOpBinary, rng.Bytes(100));
      }
      writer.SendDeflated(type, kOpBinary, first);

      const std::string what =
          absl::Substitute("$0 side, $1 bytes back", magic_enum::enum_name(type), distance);
      // The bytes do not deflate, so that the second message is short only as a reference.
      const size_t wire_size = writer.sent().back().wire_payload_size;
      if (distance <= 32000) {
        EXPECT_LT(wire_size, kSize / 2) << what;
      }
      if (distance > kWindowSize) {
        EXPECT_GE(wire_size, kSize) << what;
      }
      const std::vector<Record> expected = FrameRecords(writer.sent(), writer.conn(), limits);
      ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {1000})) << what;
    }
  }
}

TEST_F(DeflateOracleTest, AMatchReachesAsFarBackAsTheWindowOfItsSide) {
  // How many bytes the side sent compressed before a match, how far back the match reaches, and
  // whether a stream can hold it: it reaches 32768 bytes back at most, and not beyond the
  // beginning of its stream (RFC 1951, sections 3.2.3 and 3.2.5).
  struct Case {
    size_t history = 0;
    size_t distance = 0;
    bool valid = false;
  };
  constexpr Case kCases[] = {
      {300, 300, true},
      {300, 301, false},
      {kWindowSize - 1, kWindowSize - 1, true},
      {kWindowSize - 1, kWindowSize, false},
      {kWindowSize, kWindowSize, true},
      {kWindowSize + 1, kWindowSize, true},
      {100000, kWindowSize, true},
      {100000, 1, true},
  };
  const Limits limits = CurrentLimits();

  for (const Case& c : kCases) {
    for (const bool takeover : {true, false}) {
      for (const message_type_t type : kSides) {
        const Cell cell = TakeoverCell(takeover, takeover);
        Rng rng(c.history);
        Writer writer(cell);
        const std::string history = rng.Bytes(c.history);
        const std::string_view first_part = std::string_view(history).substr(0, c.history / 3);

        // What comes before the match, in two messages of blocks without compression. Between
        // them are a message that is not compressed, a control frame, and a compressed message
        // of the other side: none of these is part of the window.
        BlockWriter first;
        first.Stored(first_part);
        first.Flush();
        writer.SendBody(type, kOpBinary, first.plain(), first.bytes());
        writer.Send(type, kOpText, rng.Text(1000));
        writer.SendDeflated(Other(type), kOpBinary, rng.Bytes(500));
        writer.Send(type, kOpPing, "ping");
        BlockWriter second(first_part);
        second.Stored(std::string_view(history).substr(first_part.size()));
        second.Flush();
        writer.SendBody(type, kOpBinary, second.plain(), second.bytes(),
                        {second.bytes().size() / 2});

        BlockWriter match(history);
        match.BeginFixed();
        match.Match(c.distance);
        match.Literals("!");
        match.EndBlock();
        match.Flush();
        const size_t match_index = writer.sent().size();
        writer.SendBody(type, kOpBinary, match.plain(), match.bytes());

        // A message that needs nothing of the window.
        BlockWriter after;
        after.BeginFixed();
        after.Literals("after");
        after.EndBlock();
        after.Flush();
        writer.SendBody(type, kOpText, after.plain(), after.bytes());

        const std::string what =
            absl::Substitute("$0 side, context takeover $1: $2 bytes, distance $3",
                             magic_enum::enum_name(type), takeover, c.history, c.distance);
        // The receiver on zlib agrees with what the RFC says of the match. Without the window
        // of the messages before it, the match reaches beyond the beginning of its stream.
        const std::vector<Record> expected = Received(writer, limits, ModesOf(cell));
        const Message& shown = expected[match_index].msg;
        ASSERT_EQ(shown.removed, !(takeover && c.valid)) << what;
        if (!shown.removed) {
          ASSERT_EQ(shown.payload, match.plain()) << what;
          ASSERT_EQ(shown.payload.size(), kMaxMatch + 1) << what;
        }
        // The message after it is lost with the window of a side that keeps it.
        ASSERT_EQ(expected.back().msg.removed, takeover && !c.valid) << what;
        ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {1000})) << what;
      }
    }
  }
}

TEST_F(DeflateOracleTest, EachSideHasAWindowOfItsOwn) {
  constexpr size_t kSize = 300;
  const Limits limits = CurrentLimits();
  const Cell cell;

  for (const message_type_t type : kSides) {
    Rng rng(kSize);
    Writer writer(cell);
    const std::string said = rng.Bytes(kSize);
    BlockWriter first;
    first.Stored(said);
    first.Flush();
    writer.SendBody(type, kOpBinary, first.plain(), first.bytes());

    // The other side sends a match with what it never sent itself.
    BlockWriter of_the_other(said);
    of_the_other.BeginFixed();
    of_the_other.Match(kSize);
    of_the_other.EndBlock();
    of_the_other.Flush();
    const size_t index = writer.sent().size();
    writer.SendBody(Other(type), kOpBinary, of_the_other.plain(), of_the_other.bytes());

    // The side itself sends the same bytes, which are a match with what it sent.
    writer.SendBody(type, kOpBinary, of_the_other.plain(), of_the_other.bytes());

    const std::vector<Record> expected = Received(writer, limits, ModesOf(cell));
    ASSERT_TRUE(expected[index].msg.removed);
    ASSERT_EQ(expected.back().msg.payload, said.substr(0, kMaxMatch));
    ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {1}))
        << magic_enum::enum_name(type) << " side";
  }
}

TEST_F(DeflateOracleTest, ManySmallMessages) {
  constexpr uint64_t kSeeds = 3;
  constexpr size_t kMessages = 1500;
  constexpr size_t kMaxEventSizeHere = 64;
  constexpr uint64_t kMaxEventsBetweenRecords = 8;
  const Limits limits = CurrentLimits();

  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    for (const auto& [client_takeover, server_takeover] : kTakeovers) {
      Cell cell = TakeoverCell(client_takeover, server_takeover);
      cell.final_blocks = seed == kSeeds;
      Rng rng(seed);
      Writer writer(cell, seed);
      SendManySmall(kMessages, &rng, &writer);

      const std::string what = absl::Substitute("$0; seed $1", Name(cell), seed);
      const std::vector<Record> expected = FrameRecords(writer.sent(), writer.conn(), limits);
      ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected)) << what;

      // Events of any size, with records made after some of them.
      const std::vector<Chunk> chunks =
          CutAtRandom(WholeWrites(writer.sent()), kMaxEventSizeHere, &rng);
      const uint64_t times = rng.Between(1, kMaxEventsBetweenRecords);
      Pipeline pipeline(writer.conn());
      const std::vector<Record> records = pipeline.RunAtRandom(chunks, times, &rng);
      ASSERT_EQ(pipeline.error_count(), 0) << what;
      ASSERT_EQ(pipeline.invalid_frames(), 0) << what;
      ASSERT_TRUE(SameRecords(records, expected)) << what;
    }
  }
}

// What tells apart the ways in which a side can be inflated. A side that keeps its window
// deflates the message that it sends twice to a reference, which is no deflate stream on its
// own. If asked for, the side then sends bytes that are no deflate stream in any window: the
// messages after them are only inflated if each message starts with an empty window.
void SendTellingMessages(bool with_what_is_no_stream, Writer* writer) {
  constexpr std::string_view kText = "what a side sends twice, the second time as a reference";
  // A block of the type that RFC 1951, section 3.2.3 reserves.
  constexpr std::string_view kNoStream("\x06", 1);
  for (const message_type_t type : kSides) {
    writer->SendDeflated(type, kOpText, kText);
    writer->Send(type, kOpText, "not compressed");
    writer->SendDeflated(type, kOpText, kText, {3});
    if (with_what_is_no_stream) {
      writer->SendBody(type, kOpBinary, "", kNoStream);
    }
    writer->SendDeflated(type, kOpText, kText);
    writer->Send(type, kOpPing, "ping");
    writer->SendDeflated(type, kOpBinary, "and one more");
  }
}

Inflation InflationFor(Mode mode) {
  switch (mode) {
    case Mode::kNotInflated:
      return Inflation::kNone;
    case Mode::kEachMessage:
      return Inflation::kPerMessage;
    case Mode::kOneStream:
      break;
  }
  return Inflation::kStream;
}

TEST_F(DeflateOracleTest, TheExtensionsOfAConnectionSayHowEachSideIsInflated) {
  // A Sec-WebSocket-Extensions header, whether it says that the two sides agreed on
  // permessage-deflate, and whether the client and the server keep their windows.
  struct Header {
    std::string_view header;
    bool negotiated = false;
    bool client_takeover = true;
    bool server_takeover = true;
  };
  constexpr Header kHeaders[] = {
      // The parameters of RFC 7692, section 7.1, each alone and together, in any order.
      {"permessage-deflate", true, true, true},
      {"permessage-deflate; client_no_context_takeover", true, false, true},
      {"permessage-deflate; server_no_context_takeover", true, true, false},
      {"permessage-deflate; client_no_context_takeover; server_no_context_takeover", true, false,
       false},
      {"permessage-deflate; server_no_context_takeover; client_no_context_takeover", true, false,
       false},
      // The size of a window says nothing about how a side is inflated: a receiver with a
      // window of 32768 bytes inflates what was deflated with a smaller one. In an offer, the
      // parameter of the client has a value or none (section 7.1.2.2), and a value can be
      // quoted (section 5.2).
      {"permessage-deflate; client_max_window_bits", true, true, true},
      {"permessage-deflate; client_max_window_bits=10", true, true, true},
      {"permessage-deflate; server_max_window_bits=9", true, true, true},
      {"permessage-deflate; client_max_window_bits=\"10\"", true, true, true},
      {"permessage-deflate; server_max_window_bits=10; client_max_window_bits=12; "
       "server_no_context_takeover",
       true, true, false},
      {"permessage-deflate; client_no_context_takeover; client_max_window_bits=15; "
       "server_max_window_bits=15; server_no_context_takeover",
       true, false, false},
      {"permessage-deflate; client_max_window_bits; client_no_context_takeover", true, false, true},
      // Upper and lower case, and spaces and tabs or none around the names.
      {"Permessage-Deflate; Client_No_Context_Takeover", true, false, true},
      {"PERMESSAGE-DEFLATE;SERVER_NO_CONTEXT_TAKEOVER", true, true, false},
      {"permessage-deflate;client_no_context_takeover;server_no_context_takeover", true, false,
       false},
      {"  permessage-deflate  ;  client_no_context_takeover  ;  server_no_context_takeover  ", true,
       false, false},
      {"\tpermessage-deflate\t;\tserver_no_context_takeover\t", true, true, false},
      // Other extensions before and after it. Their parameters are not its own.
      {"x-first, permessage-deflate; client_no_context_takeover", true, false, true},
      {"permessage-deflate; server_no_context_takeover, x-second", true, true, false},
      {"x-first; client_no_context_takeover, permessage-deflate", true, true, true},
      {"permessage-deflate, x-second; server_no_context_takeover", true, true, true},
      {"x-first,permessage-deflate;server_no_context_takeover,x-second", true, true, false},
      // Two offers that say the same of the windows (the example of section 7.1.3).
      {"permessage-deflate; client_max_window_bits; server_max_window_bits=10, "
       "permessage-deflate; client_max_window_bits",
       true, true, true},
      // Names that only contain the ones of the extension and of its parameters.
      {"permessage-deflate; xclient_no_context_takeover; server_no_context_takeover_x", true, true,
       true},
      {"permessage-deflate-x; client_no_context_takeover", false},
      {"x-permessage-deflate", false},
      // Another extension alone. RSV1 has a meaning then (RFC 6455, section 5.2), which is not
      // that of permessage-deflate.
      {"x-first", false},
      {"x-first; client_no_context_takeover; server_no_context_takeover", false},
  };
  const Limits limits = CurrentLimits();

  for (const Header& header : kHeaders) {
    const Cell cell = TakeoverCell(header.client_takeover, header.server_takeover);
    Writer writer(cell);
    SendTellingMessages(true, &writer);
    Connection conn = writer.conn();
    conn.extensions = std::string(header.header);

    Modes modes;
    modes.client = ModeOf(header.negotiated, header.client_takeover);
    modes.server = ModeOf(header.negotiated, header.server_takeover);
    const std::string what = absl::Substitute("\"$0\"", header.header);
    {
      Pipeline pipeline(conn);
      EXPECT_EQ(websocket::InflationOf(message_type_t::kRequest, pipeline.state()),
                InflationFor(modes.client))
          << what;
      EXPECT_EQ(websocket::InflationOf(message_type_t::kResponse, pipeline.state()),
                InflationFor(modes.server))
          << what;
    }
    ASSERT_TRUE(Delivered(conn, writer.sent(), Received(writer, limits, modes), {7})) << what;
  }
}

TEST_F(DeflateOracleTest, WhatTellsApartHowASideIsInflated) {
  // What the test before this one relies on: a side that keeps its window sends its second
  // message as a reference, and a side that does not sends the same bytes again.
  for (const bool takeover : {true, false}) {
    Writer writer(TakeoverCell(takeover, takeover));
    SendTellingMessages(true, &writer);
    const size_t first = writer.bodies()[0].size();
    const size_t second = writer.bodies()[2].size();
    if (takeover) {
      EXPECT_LT(second, first / 2);
    } else {
      EXPECT_EQ(second, first);
    }
  }
}

TEST_F(DeflateOracleTest, AHeaderThatNamesTheExtensionTwiceShowsNothingThatWasNotSent) {
  // A server accepts one offer, so that a header with two that differ does not say how a side
  // deflates. Whichever of them the sides follow, no record may show what was not sent.
  constexpr std::string_view kHeaders[] = {
      "permessage-deflate; client_no_context_takeover, permessage-deflate",
      "permessage-deflate, permessage-deflate; server_no_context_takeover",
      "permessage-deflate; client_no_context_takeover, permessage-deflate; "
      "server_no_context_takeover",
  };
  const Limits limits = CurrentLimits();

  for (const std::string_view header : kHeaders) {
    for (const auto& [client_takeover, server_takeover] : kTakeovers) {
      const Cell cell = TakeoverCell(client_takeover, server_takeover);
      Writer writer(cell);
      SendTellingMessages(false, &writer);
      Connection conn = writer.conn();
      conn.extensions = std::string(header);

      const std::string what = absl::Substitute("\"$0\"; $1", header, Name(cell));
      Pipeline pipeline(conn);
      const std::vector<Record> records = pipeline.Run(WholeWrites(writer.sent()));
      ASSERT_EQ(pipeline.error_count(), 0) << what;
      ASSERT_EQ(pipeline.invalid_frames(), 0) << what;
      ASSERT_EQ(records.size(), writer.sent().size()) << what;
      ASSERT_TRUE(SoundRecords(records, FrameRecords(writer.sent(), writer.conn(), limits)))
          << what;
    }
  }
}

TEST_F(DeflateOracleTest, NoHeaderMakesTheTracerShowWhatWasNotSent) {
  constexpr uint64_t kSeeds = 300;
  constexpr uint64_t kMaxParts = 12;
  // What a header is put together from, in any order after a name. The names are the first ones.
  constexpr uint64_t kNames = 8;
  const std::vector<std::string> parts = {"permessage-deflate",
                                          "PERMESSAGE-DEFLATE",
                                          "permessage-deflate-x",
                                          "client_no_context_takeover",
                                          "server_no_context_takeover",
                                          "client_max_window_bits",
                                          "server_max_window_bits=10",
                                          "x-first",
                                          ";",
                                          "; ",
                                          ",",
                                          ", ",
                                          " ",
                                          "\t",
                                          "=",
                                          "\""};
  const Limits limits = CurrentLimits();

  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    std::string header = parts[rng.Below(kNames)];
    const uint64_t count = rng.Below(kMaxParts);
    for (uint64_t i = 0; i < count; ++i) {
      header.append(rng.Pick(parts));
    }
    // What the two sides do does not follow from the header.
    const bool client_takeover = rng.OneIn(2);
    const bool server_takeover = rng.OneIn(2);
    const Cell cell = TakeoverCell(client_takeover, server_takeover);
    Writer writer(cell, seed);
    SendTellingMessages(false, &writer);
    Connection conn = writer.conn();
    conn.extensions = header;

    const std::string what = absl::Substitute("seed $0: \"$1\"; $2", seed, header, Name(cell));
    Pipeline pipeline(conn);
    const std::vector<Record> records = pipeline.Run(WholeWrites(writer.sent()));
    // With any extension, a frame may have RSV1.
    ASSERT_EQ(pipeline.error_count(), 0) << what;
    ASSERT_EQ(pipeline.invalid_frames(), 0) << what;
    ASSERT_EQ(records.size(), writer.sent().size()) << what;
    ASSERT_TRUE(WithinBounds(records, limits)) << what;
    ASSERT_TRUE(SoundRecords(records, FrameRecords(writer.sent(), writer.conn(), limits))) << what;
  }
}

// What a test expects of a side after a frame of it that is none. The tracer no longer knows
// where the frames of the side start, and finds that from the frames that follow (see
// loss_model.h): the messages before the frame are shown, the last ones of the side are shown
// again, and no record shows what was not sent.
::testing::AssertionResult PassedOver(const Scenario& scenario, const std::vector<Record>& expected,
                                      message_type_t type, size_t shown_before) {
  constexpr size_t kShownAgain = 4;
  for (const Pipeline::Processing processing : kProcessings) {
    const std::string_view how = magic_enum::enum_name(processing);
    Pipeline pipeline(scenario.conn);
    const std::vector<Record> records = pipeline.Run(WholeWrites(scenario.writes), processing);
    if (pipeline.invalid_frames() == 0) {
      return ::testing::AssertionFailure() << "every frame was taken for a valid one, " << how;
    }
    if (DescribeSide(records, Other(type)) != DescribeSide(expected, Other(type))) {
      return ::testing::AssertionFailure() << "the other side is not shown as it was sent, " << how;
    }
    const ::testing::AssertionResult sound = SoundRecords(records, expected);
    if (!sound) {
      return ::testing::AssertionFailure() << sound.message() << "\n  " << how;
    }
    const ::testing::AssertionResult ends =
        SameAtBothEnds(records, expected, type, shown_before, kShownAgain);
    if (!ends) {
      return ::testing::AssertionFailure() << ends.message() << "\n  " << how;
    }
  }
  return ::testing::AssertionSuccess();
}

TEST_F(DeflateOracleTest, WithoutAnExtensionAFrameWithRsv1IsNotAFrame) {
  // RSV1 "MUST be 0 unless an extension is negotiated that defines meanings for non-zero
  // values" (RFC 6455, section 5.2). The frames are those of RFC 7692, section 7.2.3.1: "Hello"
  // in one frame, and in two.
  const std::string hello = Examples()[0].body;
  const std::vector<std::vector<size_t>> kSizes = {{}, {3}};
  const Limits limits = CurrentLimits();
  const Cell cell;

  for (const message_type_t type : kSides) {
    for (const std::vector<size_t>& sizes : kSizes) {
      Writer writer(cell);
      writer.Send(type, kOpText, "before");
      writer.Send(Other(type), kOpText, "the other side");
      const size_t index = writer.sent().size();
      writer.SendBody(type, kOpText, "Hello", hello, sizes);
      Scenario scenario = ScenarioOf(writer);
      scenario.conn.extensions.clear();
      scenario = WithMessagesAfter(scenario);

      std::vector<Record> expected = FrameRecords(scenario.messages, scenario.conn, limits);
      expected.erase(expected.begin() + index);
      ASSERT_TRUE(PassedOver(scenario, expected, type, 1))
          << magic_enum::enum_name(type) << " side, " << sizes.size() + 1 << " frames";
    }
  }
}

TEST_F(DeflateOracleTest, Rsv1IsOnTheFirstFrameOfADataMessageOnly) {
  // "An endpoint MUST NOT set the "Per-Message Compressed" bit of control frames and non-first
  // fragments of a data message" (RFC 7692, section 6.1). Such a frame is not one, and nothing
  // of it is shown.
  const Limits limits = CurrentLimits();

  for (const auto& [client_takeover, server_takeover] : kTakeovers) {
    for (const message_type_t type : kSides) {
      for (const bool control : {true, false}) {
        const Cell cell = TakeoverCell(client_takeover, server_takeover);
        Writer writer(cell);
        writer.SendDeflated(type, kOpText, "before");
        writer.SendDeflated(Other(type), kOpText, "the other side");
        const size_t index = writer.sent().size();
        if (control) {
          writer.Send(type, kOpPing, "a control frame");
          writer.SetRsv1OnTheWay(index, 0);
        } else {
          writer.Send(type, kOpText, "a message in two frames", {9});
          writer.SetRsv1OnTheWay(index, 1);
        }
        // What a side that keeps its window sends as references to its first messages.
        writer.SendDeflated(type, kOpText, "before");
        writer.SendDeflated(Other(type), kOpText, "the other side");
        const Scenario scenario = WithMessagesAfter(ScenarioOf(writer));

        std::vector<Record> expected = FrameRecords(scenario.messages, scenario.conn, limits);
        expected.erase(expected.begin() + index);
        ASSERT_TRUE(PassedOver(scenario, expected, type, 1))
            << Name(cell) << "; " << magic_enum::enum_name(type) << " side, "
            << (control ? "a control frame" : "a second frame");
      }
    }
  }
}

TEST_F(DeflateOracleTest, AMessageIsInflatedInFullAndKeptUpToTheLimit) {
  constexpr uint32_t kLimits[] = {100, 1024, 5000, 256 * 1024};
  constexpr size_t kMaxSizeBeyond = 1024 * 1024;

  for (const uint32_t limit : kLimits) {
    PX_SET_FOR_SCOPE(FLAGS_websocket_reconstruction_limit_bytes, limit);
    const Limits limits = CurrentLimits();
    const size_t kept = limits.kept();
    const size_t far_more = std::min(10 * kept, kept + kMaxSizeBeyond);

    for (const bool takeover : {true, false}) {
      for (const message_type_t type : kSides) {
        const Cell cell = TakeoverCell(takeover, takeover);
        Rng rng(limit);
        Writer writer(cell);
        for (const size_t size : {kept - 1, kept, kept + 1, 2 * kept, far_more}) {
          const std::string text = rng.Text(size);
          writer.SendDeflated(type, kOpText, text);
          // Once more: a side that keeps its window refers to what the tracer inflated, and
          // did not keep.
          writer.SendDeflated(type, kOpBinary, text, {size / 100});
          writer.Send(type, kOpText, "not compressed");
          writer.SendDeflated(Other(type), kOpText, "the other side");
        }

        const std::string what =
            absl::Substitute("a limit of $0 bytes; $1 side, context takeover $2", limit,
                             magic_enum::enum_name(type), takeover);
        // A record holds the payload up to the limit, and says how long the payload is.
        const std::vector<Record> expected = FrameRecords(writer.sent(), writer.conn(), limits);
        ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {kMaxEventSize})) << what;
      }
    }
  }
}

TEST_F(DeflateOracleTest, AMessageThatInflatesToAsMuchAsTheTracerInflates) {
  const Limits limits = CurrentLimits();
  const std::string zeros = DeflatedZeros(kMaxInflatedSize);
  // What deflate makes of zeros: a small message stands for a very large one.
  ASSERT_LT(zeros.size(), kMaxInflatedSize / 500);
  const std::string beginning(limits.kept(), '\0');
  const std::string window(kWindowSize, '\0');

  for (const bool takeover : {true, false}) {
    for (const message_type_t type : kSides) {
      const Cell cell = TakeoverCell(takeover, takeover);
      Writer writer(cell);
      writer.Send(type, kOpText, "before");
      const size_t index = writer.sent().size();
      writer.SendBody(type, kOpBinary, beginning, zeros);

      // A message that refers to the end of the zeros, which the tracer inflated and did not
      // keep.
      BlockWriter refers(window);
      refers.BeginFixed();
      refers.Match(kWindowSize);
      refers.Literals("after");
      refers.EndBlock();
      refers.Flush();
      const size_t refers_index = writer.sent().size();
      writer.SendBody(type, kOpBinary, refers.plain(), refers.bytes());
      writer.SendDeflated(type, kOpText, "and the stream goes on");
      writer.SendDeflated(Other(type), kOpText, "the other side");

      // The record holds the beginning of the message, and says how long the message is.
      std::vector<Record> expected = FrameRecords(writer.sent(), writer.conn(), limits);
      expected[index].msg.payload_size = kMaxInflatedSize;
      if (!takeover) {
        // With an empty window, the match reaches beyond the beginning of its stream.
        expected[refers_index] = Removed(writer.sent()[refers_index], writer.conn(), limits);
      }
      ASSERT_TRUE(Makes(writer.conn(), CutEvery(WholeWrites(writer.sent()), kMaxEventSize),
                        Pipeline::Processing::kAfterEachEvent, expected))
          << magic_enum::enum_name(type) << " side, context takeover " << takeover;
    }
  }
}

TEST_F(DeflateOracleTest, AMessageThatInflatesToMoreIsNotShown) {
  const Limits limits = CurrentLimits();

  // One byte more than the tracer inflates, and four times as much.
  for (const size_t size : {kMaxInflatedSize + 1, 4 * kMaxInflatedSize}) {
    const std::string zeros = DeflatedZeros(size);
    for (const bool takeover : {true, false}) {
      for (const message_type_t type : kSides) {
        const Cell cell = TakeoverCell(takeover, takeover);
        Writer writer(cell);
        writer.Send(type, kOpText, "before");
        const size_t index = writer.sent().size();
        writer.SendBody(type, kOpBinary, "", zeros);
        writer.SendDeflated(type, kOpText, "a compressed message after it");
        writer.Send(type, kOpText, "a message after it that is not compressed");
        writer.SendDeflated(Other(type), kOpText, "the other side");
        writer.SendDeflated(type, kOpBinary, "and one more");

        // The record says how many bytes the message has on the wire. A side that keeps its
        // window is not inflated after that: the tracer does not have the window that the
        // message left. A side that does not is.
        std::vector<Record> expected = FrameRecords(writer.sent(), writer.conn(), limits);
        for (size_t i = index; i < expected.size(); ++i) {
          const Sent& sent = writer.sent()[i];
          if (sent.type == type && sent.compressed && (i == index || takeover)) {
            expected[i] = Removed(sent, writer.conn(), limits);
          }
        }
        ASSERT_TRUE(Makes(writer.conn(), CutEvery(WholeWrites(writer.sent()), kMaxEventSize),
                          Pipeline::Processing::kAfterEachEvent, expected))
            << size << " zeros; " << magic_enum::enum_name(type) << " side, context takeover "
            << takeover;
      }
    }
  }
}

TEST_F(DeflateOracleTest, HowLongTheTracerTakesForMessagesThatInflateToTheMost) {
  // How many messages there are, and what each of them inflates to. This asserts nothing about
  // the time, and logs it for each of the times that the messages are given to the tracer.
  struct Run {
    size_t messages = 0;
    size_t size = 0;
  };
  constexpr Run kRuns[] = {
      {1, kMaxInflatedSize},
      {1, kMaxInflatedSize + 1},
      {50, kMaxInflatedSize + 1},
  };
  constexpr int kTimes = 3;
  const Limits limits = CurrentLimits();
  // No side keeps its window, so that the tracer inflates each message from its beginning.
  const Cell cell = TakeoverCell(false, false);

  for (const Run& run : kRuns) {
    const std::string zeros = DeflatedZeros(run.size);
    const bool shown = run.size <= kMaxInflatedSize;
    const std::string beginning(shown ? limits.kept() : 0, '\0');
    Writer writer(cell);
    for (size_t i = 0; i < run.messages; ++i) {
      writer.SendBody(message_type_t::kResponse, kOpBinary, beginning, zeros);
    }
    std::vector<Record> expected;
    for (const Sent& sent : writer.sent()) {
      Record record =
          shown ? FrameRecord(sent, writer.conn(), limits) : Removed(sent, writer.conn(), limits);
      if (shown) {
        record.msg.payload_size = run.size;
      }
      expected.push_back(std::move(record));
    }

    const std::vector<Chunk> chunks = CutEvery(WholeWrites(writer.sent()), kMaxEventSize);
    for (int i = 0; i < kTimes; ++i) {
      Pipeline pipeline(writer.conn());
      const auto start = std::chrono::steady_clock::now();
      const std::vector<Record> records =
          pipeline.Run(chunks, Pipeline::Processing::kAfterEachEvent);
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start);
      LOG(INFO) << absl::Substitute(
          "The tracer took $0 ms for $1 compressed messages of $2 bytes on the wire that each "
          "inflate to $3 bytes.",
          elapsed.count(), run.messages, zeros.size(), run.size);
      ASSERT_TRUE(SameRecords(records, expected)) << run.messages << " messages of " << run.size;
    }
  }
}

class DeflateCorruptionTest : public DeflateFramingTest {
 protected:
  // Whether the tracer makes of the messages what a receiver does, with a write in one event,
  // and with events of a few bytes if asked for.
  ::testing::AssertionResult SameAsAReceiver(const Writer& writer, bool small_events) {
    const std::vector<Record> expected = Received(writer, CurrentLimits(), ModesOf(cell_));
    const std::vector<Chunk> whole = WholeWrites(writer.sent());
    const ::testing::AssertionResult made =
        Makes(writer.conn(), whole, Pipeline::Processing::kAtTheEnd, expected);
    if (!made || !small_events) {
      return made;
    }
    constexpr size_t kSmallEventSize = 3;
    return Makes(writer.conn(), CutEvery(whole, kSmallEventSize),
                 Pipeline::Processing::kAfterEachEvent, expected);
  }
};

TEST_P(DeflateCorruptionTest, EverySingleBitFlipOfEachCompressedMessage) {
  // Deflate has no checksum: a flipped bit makes the bytes no stream, or a stream of other
  // bytes. The receiver on zlib says which, also for the messages that follow.
  constexpr size_t kSmallEventsEvery = 4;
  Writer original(cell_);
  SendConversation(&original);

  for (size_t index = 0; index < original.sent().size(); ++index) {
    if (!original.sent()[index].compressed) {
      continue;
    }
    const std::string& body = original.bodies()[index];
    for (size_t bit = 0; bit < 8 * body.size(); ++bit) {
      Writer writer(cell_);
      SendConversation(&writer);
      writer.ChangeOnTheWay(index, FlipBit(body, bit));

      const std::string what = absl::Substitute("$0; message $1, bit $2", Name(cell_), index, bit);
      const bool more = bit % kSmallEventsEvery == 0;
      ASSERT_TRUE(SameAsAReceiver(writer, more)) << what;
      if (more) {
        ASSERT_TRUE(NotInflatedWithoutTheFlag(writer)) << what;
      }
    }
  }
}

TEST_P(DeflateCorruptionTest, EveryTruncationOfEachCompressedMessage) {
  Writer original(cell_);
  SendConversation(&original);

  for (size_t index = 0; index < original.sent().size(); ++index) {
    if (!original.sent()[index].compressed) {
      continue;
    }
    const std::string& body = original.bodies()[index];
    // Every beginning of the message, and the message with bytes after it: the tail, which
    // its sender did not take off, and a block without bytes more.
    std::vector<std::string> changed;
    for (size_t size = 0; size < body.size(); ++size) {
      changed.push_back(body.substr(0, size));
    }
    changed.push_back(absl::StrCat(body, kDeflateTail));
    changed.push_back(absl::StrCat(body, kDeflateTail, std::string_view("\x00", 1)));

    for (size_t i = 0; i < changed.size(); ++i) {
      Writer writer(cell_);
      SendConversation(&writer);
      writer.ChangeOnTheWay(index, changed[i]);

      const std::string what = absl::Substitute("$0; message $1, $2 bytes of $3", Name(cell_),
                                                index, changed[i].size(), body.size());
      ASSERT_TRUE(SameAsAReceiver(writer, true)) << what;
      ASSERT_TRUE(NotInflatedWithoutTheFlag(writer)) << what;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Deflate, DeflateCorruptionTest, ::testing::Range<size_t>(0, kFewCells),
                         FewCellName);

TEST_F(DeflateOracleTest, RandomBitFlipsOfLongMessages) {
  constexpr uint64_t kSeeds = 120;
  constexpr int kMessages = 6;
  constexpr uint64_t kMaxFlips = 3;
  const Limits limits = CurrentLimits();

  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    const Cell cell = RandomCell(&rng);
    Writer writer(cell, seed);
    std::vector<size_t> compressed;
    for (int i = 0; i < kMessages; ++i) {
      const message_type_t type = kSides[i % std::size(kSides)];
      std::string payload = rng.Text(rng.Between(2000, 60000));
      payload.append(rng.Bytes(rng.Between(0, 2000)));
      compressed.push_back(writer.sent().size());
      writer.SendDeflated(type, kOpBinary, payload);
      writer.Send(type, kOpText, "not compressed");
    }

    const size_t index = rng.Pick(compressed);
    std::string body = writer.bodies()[index];
    const uint64_t flips = rng.Between(1, kMaxFlips);
    for (uint64_t i = 0; i < flips; ++i) {
      body = FlipBit(body, rng.Below(8 * body.size()));
    }
    writer.ChangeOnTheWay(index, body);

    const std::string what = absl::Substitute("seed $0: $1; message $2 of $3 bytes", seed,
                                              Name(cell), index, body.size());
    const std::vector<Record> expected = Received(writer, limits, ModesOf(cell));
    ASSERT_TRUE(Delivered(writer.conn(), writer.sent(), expected, {kMaxEventSize})) << what;
  }
}

// The cells for which bytes are lost: each of the ways in which the two sides keep their
// windows, without and with blocks that are marked as the last one.
constexpr size_t kLossCells = 2 * std::size(kTakeovers);

Cell LossCell(size_t index) {
  const std::pair<bool, bool>& takeover = kTakeovers[index % std::size(kTakeovers)];
  Cell cell = TakeoverCell(takeover.first, takeover.second);
  cell.final_blocks = index >= std::size(kTakeovers);
  return cell;
}

// Takes bytes away from compressed traffic. What is expected is what loss_model.h says of any
// traffic: a side that keeps its window is not inflated after bytes of it were lost, a side that
// does not is inflated again from its next message on, and the other side is shown as it was
// sent.
class DeflateLossTest : public ::testing::TestWithParam<std::tuple<size_t, bool, Loss>> {
 protected:
  DeflateLossTest()
      : cell_(LossCell(std::get<0>(GetParam()))),
        reconstruct_(std::get<1>(GetParam())),
        loss_(std::get<2>(GetParam())) {}

  void SetUp() override {
    FLAGS_stirling_websocket_reconstruct_messages = reconstruct_;
    limits_ = CurrentLimits();
  }

  void TearDown() override { FLAGS_stirling_websocket_reconstruct_messages = false; }

  // Whether the records are what is expected after a loss of the given bytes of a side that
  // begins and ends anywhere.
  ::testing::AssertionResult Check(const Scenario& scenario, const std::vector<Record>& records,
                                   message_type_t type, size_t begin, size_t end,
                                   Doubt doubt) const {
    const std::vector<Record> expected = FrameRecords(scenario.messages, scenario.conn, limits_);
    if (DescribeSide(records, Other(type)) != DescribeSide(expected, Other(type))) {
      return ::testing::AssertionFailure() << "the other side is not shown as it was sent";
    }
    const ::testing::AssertionResult within_bounds = WithinBounds(records, limits_);
    if (!within_bounds) {
      return within_bounds;
    }
    return RecordsAfterLoss(records, scenario, limits_, loss_, type, begin, end, doubt);
  }

  const Cell cell_;
  const bool reconstruct_;
  const Loss loss_;
  Limits limits_;
};

TEST_P(DeflateLossTest, BytesOfOnePayload) {
  constexpr size_t kSmallEventSize = 5;
  constexpr size_t kSmallEventsEvery = 3;
  Writer writer(cell_);
  SendConversation(&writer);
  const Scenario scenario = ScenarioOf(writer);
  const std::vector<Chunk> whole = WholeWrites(scenario.writes);

  for (const message_type_t type : kSides) {
    const std::vector<PlacedFrame> frames = FramesOf(scenario, type);
    for (size_t index = 0; index < frames.size(); ++index) {
      const PlacedFrame& frame = frames[index];
      const size_t size = frame.end - frame.payload;
      // Every byte of the payload, alone, with the one after it, and with all that follow.
      for (size_t offset = 0; offset < size; ++offset) {
        std::vector<size_t> lost_sizes = {size - offset};
        for (const size_t lost : {size_t{1}, size_t{2}}) {
          if (lost < size - offset) {
            lost_sizes.push_back(lost);
          }
        }
        for (const size_t lost : lost_sizes) {
          const size_t begin = frame.payload + offset;
          const std::vector<Chunk> chunks = Lose(whole, loss_, type, begin, begin + lost);
          const std::vector<Record> expected = ExpectedWithoutPayloadBytes(
              scenario, limits_, loss_, frames, index, begin, begin + lost);
          const std::string what = absl::Substitute(
              "$0; $1 side, message $2, frame $3, $4 bytes from $5 of the payload", Name(cell_),
              magic_enum::enum_name(type), frame.message, frame.index, lost, offset);
          for (const Pipeline::Processing processing : kProcessings) {
            ASSERT_TRUE(SameRecords(RecordsOf(scenario.conn, chunks, processing), expected))
                << what << ", " << magic_enum::enum_name(processing);
          }
          if (offset % kSmallEventsEvery != 0) {
            continue;
          }
          const std::vector<Record> records =
              RecordsOf(scenario.conn, CutEvery(chunks, kSmallEventSize),
                        Pipeline::Processing::kAfterEachEvent);
          ASSERT_TRUE(SameRecords(records, expected)) << what << ", in small events";
        }
      }
    }
  }
}

TEST_P(DeflateLossTest, WholeFrames) {
  Writer writer(cell_);
  SendConversation(&writer);
  const Scenario scenario = ScenarioOf(writer);
  const std::vector<Chunk> whole = WholeWrites(scenario.writes);

  for (const message_type_t type : kSides) {
    const std::vector<PlacedFrame> frames = FramesOf(scenario, type);
    for (size_t first = 0; first < frames.size(); ++first) {
      for (size_t last = first; last < frames.size(); ++last) {
        const std::vector<Chunk> chunks =
            Lose(whole, loss_, type, frames[first].begin, frames[last].end);
        const std::vector<Record> expected =
            ExpectedWithoutFrames(scenario, limits_, type, frames, first, last);
        for (const Pipeline::Processing processing : kProcessings) {
          ASSERT_TRUE(SameRecords(RecordsOf(scenario.conn, chunks, processing), expected))
              << Name(cell_) << "; " << magic_enum::enum_name(type) << " side, frames " << first
              << " to " << last << ", " << magic_enum::enum_name(processing);
        }
      }
    }
  }
}

TEST_P(DeflateLossTest, BytesAnywhere) {
  Writer writer(cell_);
  SendConversation(&writer);
  const std::vector<Chunk> conversation = WholeWrites(writer.sent());
  // With messages after it, a tracer that lost its place in a stream can find it again.
  const Scenario scenario = WithMessagesAfter(ScenarioOf(writer));
  const std::vector<Chunk> whole = WholeWrites(scenario.writes);

  for (const message_type_t type : kSides) {
    const size_t size = StreamSize(conversation, type);
    for (size_t begin = 0; begin < size; ++begin) {
      for (const size_t lost : {size_t{1}, size_t{3}, size_t{20}, size_t{150}, size - begin}) {
        const size_t end = std::min(begin + lost, size);
        const std::vector<Chunk> chunks = Lose(whole, loss_, type, begin, end);
        const Doubt doubt = DoubtAfterLoss(scenario, type, chunks, end);
        for (const Pipeline::Processing processing : kProcessings) {
          const std::vector<Record> records = RecordsOf(scenario.conn, chunks, processing);
          ASSERT_TRUE(Check(scenario, records, type, begin, end, doubt))
              << Name(cell_) << "; " << magic_enum::enum_name(type) << " side, bytes " << begin
              << " to " << end << ", " << magic_enum::enum_name(processing);
        }
      }
    }
  }
}

TEST_P(DeflateLossTest, BytesAnywhereInALongConnection) {
  constexpr uint64_t kSeeds = 40;
  constexpr size_t kMessages = 300;
  constexpr uint64_t kMaxLostSize = 300;
  constexpr uint64_t kMaxEventSizeHere = 64;
  constexpr uint64_t kMaxEventsBetweenRecords = 6;

  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    Writer writer(cell_, seed);
    SendManySmall(kMessages, &rng, &writer);
    const std::vector<Chunk> connection = WholeWrites(writer.sent());
    const Scenario scenario = WithMessagesAfter(ScenarioOf(writer));

    const message_type_t type = rng.OneIn(2) ? message_type_t::kRequest : message_type_t::kResponse;
    const size_t size = StreamSize(connection, type);
    ASSERT_GT(size, 0U) << "seed " << seed;
    const size_t begin = rng.Below(size);
    const size_t end = std::min(size, begin + rng.Between(1, kMaxLostSize));
    std::vector<Chunk> chunks = Lose(WholeWrites(scenario.writes), loss_, type, begin, end);
    chunks = CutAtRandom(chunks, rng.Between(1, kMaxEventSizeHere), &rng);
    const Doubt doubt = DoubtAfterLoss(scenario, type, chunks, end);
    const uint64_t times = rng.Between(1, kMaxEventsBetweenRecords);
    Pipeline pipeline(scenario.conn);
    const std::vector<Record> records = pipeline.RunAtRandom(chunks, times, &rng);

    ASSERT_TRUE(Check(scenario, records, type, begin, end, doubt))
        << Name(cell_) << "; seed " << seed << ": " << magic_enum::enum_name(type)
        << " side, bytes " << begin << " to " << end;
  }
}

std::string LossName(const ::testing::TestParamInfo<std::tuple<size_t, bool, Loss>>& info) {
  const Cell cell = LossCell(std::get<0>(info.param));
  return absl::StrCat(cell.client_takeover ? "client_keeps" : "client_resets",
                      cell.server_takeover ? "_server_keeps" : "_server_resets",
                      cell.final_blocks ? "_final_blocks" : "",
                      std::get<1>(info.param) ? "_reconstructed" : "_as_frames",
                      std::get<2>(info.param) == Loss::kNotCaptured ? "_not_captured" : "_missing");
}

INSTANTIATE_TEST_SUITE_P(Deflate, DeflateLossTest,
                         ::testing::Combine(::testing::Range<size_t>(0, kLossCells),
                                            ::testing::Bool(),
                                            ::testing::Values(Loss::kNotCaptured, Loss::kMissing)),
                         LossName);

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
