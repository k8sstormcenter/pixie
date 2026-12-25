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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

#include <zlib.h>

#include <algorithm>
#include <utility>

#include <absl/strings/ascii.h>
#include <absl/strings/match.h>

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr uint8_t kFinBit = 0x80;
constexpr uint8_t kMaskBit = 0x80;
constexpr uint8_t kLength16 = 126;
constexpr uint8_t kLength64 = 127;
constexpr uint64_t kMaxLength7 = 125;
constexpr uint64_t kMaxLength16 = 0xffff;

// What a sender takes off the end of a compressed message (RFC 7692, section 7.2.1).
constexpr std::string_view kDeflateTail("\x00\x00\xff\xff", 4);
// A deflate block without compression and without bytes, before its tail.
constexpr std::string_view kEmptyBlock("\x00", 1);

constexpr uint64_t kTimestampStepNs = 1000;

void AppendBigEndian(uint64_t value, size_t size, std::string* out) {
  for (size_t i = 0; i < size; ++i) {
    out->push_back(static_cast<char>((value >> (8 * (size - 1 - i))) & 0xff));
  }
}

}  // namespace

std::string EncodeHeader(const WireFrame& frame, uint64_t payload_length) {
  std::string header;
  header.push_back(static_cast<char>((frame.fin ? kFinBit : 0) | ((frame.rsv & 0x7) << 4) |
                                     (frame.opcode & 0xf)));

  const uint8_t mask_bit = frame.masking_key.empty() ? 0 : kMaskBit;
  WireFrame::Length length = frame.length;
  if (length == WireFrame::Length::kShortest && payload_length > kMaxLength7) {
    length =
        payload_length > kMaxLength16 ? WireFrame::Length::k64Bits : WireFrame::Length::k16Bits;
  }
  switch (length) {
    case WireFrame::Length::kShortest:
      header.push_back(static_cast<char>(mask_bit | payload_length));
      break;
    case WireFrame::Length::k16Bits:
      header.push_back(static_cast<char>(mask_bit | kLength16));
      AppendBigEndian(payload_length, sizeof(uint16_t), &header);
      break;
    case WireFrame::Length::k64Bits:
      header.push_back(static_cast<char>(mask_bit | kLength64));
      AppendBigEndian(payload_length, sizeof(uint64_t), &header);
      break;
  }
  header.append(frame.masking_key);
  return header;
}

std::string Mask(std::string_view payload, std::string_view masking_key) {
  std::string masked(payload);
  if (masking_key.empty()) {
    return masked;
  }
  for (size_t i = 0; i < masked.size(); ++i) {
    masked[i] ^= masking_key[i % masking_key.size()];
  }
  return masked;
}

std::string Encode(const WireFrame& frame) {
  return EncodeHeader(frame, frame.payload.size()) + Mask(frame.payload, frame.masking_key);
}

Deflater::Deflater(const Options& options)
    : options_(options), stream_(std::make_unique<z_stream_s>()) {
  constexpr int kMemLevel = 8;
  // A negative number of window bits asks zlib for a stream without a header and a checksum.
  CHECK_EQ(deflateInit2(stream_.get(), options_.level, Z_DEFLATED, -options_.window_bits, kMemLevel,
                        options_.strategy),
           Z_OK);
}

Deflater::~Deflater() { deflateEnd(stream_.get()); }

std::string Deflater::Deflate(std::string_view plain) {
  constexpr size_t kBlockSize = 16384;
  z_stream_s* zs = stream_.get();
  zs->next_in = reinterpret_cast<Bytef*>(const_cast<char*>(plain.data()));
  zs->avail_in = plain.size();

  const int flush = options_.final_blocks ? Z_FINISH : Z_SYNC_FLUSH;
  std::string out;
  char block[kBlockSize];
  while (true) {
    zs->next_out = reinterpret_cast<Bytef*>(block);
    zs->avail_out = kBlockSize;
    const int ret = deflate(zs, flush);
    CHECK(ret == Z_OK || ret == Z_STREAM_END || ret == Z_BUF_ERROR) << "deflate: " << ret;
    out.append(block, kBlockSize - zs->avail_out);
    // zlib is done when it ends the stream, or when it leaves room in the block.
    if (flush == Z_FINISH ? ret == Z_STREAM_END : zs->avail_out != 0) {
      break;
    }
  }

  if (options_.final_blocks) {
    // After a block that is marked as the last one, the sender adds a block without bytes, and
    // then takes its tail off (RFC 7692, section 7.2.1).
    out.append(kEmptyBlock);
    CHECK_EQ(deflateReset(zs), Z_OK);
    return out;
  }
  // zlib writes nothing if it has nothing new to flush.
  if (out.empty()) {
    out.append(kEmptyBlock);
    out.append(kDeflateTail);
  }
  CHECK(absl::EndsWith(out, kDeflateTail));
  out.resize(out.size() - kDeflateTail.size());
  if (!options_.context_takeover) {
    CHECK_EQ(deflateReset(zs), Z_OK);
  }
  return out;
}

Deflater::Options DeflateOptions(const Connection& conn, message_type_t type) {
  const std::string extensions = absl::AsciiStrToLower(conn.extensions);
  const std::string_view param = type == message_type_t::kRequest ? "client_no_context_takeover"
                                                                  : "server_no_context_takeover";
  Deflater::Options options;
  options.context_takeover = !absl::StrContains(extensions, param);
  return options;
}

Endpoint::Endpoint(message_type_t type, const Deflater::Options& deflate, uint64_t seed)
    : type_(type), deflater_(deflate), rng_(seed) {}

Sent Endpoint::Message(uint8_t opcode, std::string_view payload, const Shape& shape) {
  Sent sent;
  sent.type = type_;
  sent.opcode = opcode;
  sent.payload = std::string(payload);
  sent.compressed = shape.compressed;

  const std::string body = shape.compressed ? deflater_.Deflate(payload) : std::string(payload);
  sent.wire_payload_size = body.size();
  std::string_view rest = body;
  for (size_t i = 0; i <= shape.frame_sizes.size(); ++i) {
    const bool last = i == shape.frame_sizes.size();
    const size_t size = last ? rest.size() : std::min(shape.frame_sizes[i], rest.size());

    WireFrame frame;
    frame.fin = last;
    frame.rsv = (i == 0 && shape.compressed) ? kRsv1 : 0;
    frame.opcode = i == 0 ? opcode : kOpContinuation;
    if (type_ == message_type_t::kRequest) {
      frame.masking_key = rng_.Bytes(kMaskingKeySize);
    }
    frame.payload = std::string(rest.substr(0, size));
    FrameSpan span;
    span.begin = sent.wire.size();
    sent.wire.append(Encode(frame));
    span.end = sent.wire.size();
    span.payload = span.end - size;
    sent.frame_spans.push_back(span);
    ++sent.frames;
    rest.remove_prefix(size);
  }
  return sent;
}

Session::Session(const Connection& conn, uint64_t seed)
    : conn_(conn),
      client_(message_type_t::kRequest, DeflateOptions(conn, message_type_t::kRequest), seed),
      server_(message_type_t::kResponse, DeflateOptions(conn, message_type_t::kResponse),
              seed + 1) {}

void Session::Send(message_type_t type, uint8_t opcode, std::string_view payload,
                   const Shape& shape) {
  Endpoint& endpoint = type == message_type_t::kRequest ? client_ : server_;
  sent_.push_back(endpoint.Message(opcode, payload, shape));
  sent_.back().timestamp_ns = kTimestampStepNs * sent_.size();
}

void Session::SendWire(message_type_t type, std::string_view wire) {
  Sent sent;
  sent.type = type;
  sent.wire = std::string(wire);
  sent.timestamp_ns = kTimestampStepNs * (sent_.size() + 1);
  sent_.push_back(std::move(sent));
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
