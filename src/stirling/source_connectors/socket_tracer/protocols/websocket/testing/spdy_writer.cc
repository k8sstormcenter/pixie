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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/spdy_writer.h"

#include <zlib.h>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_dictionary.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {
namespace spdy {

namespace {

// The first bit of a frame says that it is a control frame (section 2.2).
constexpr uint32_t kControlBit = 0x80000000;
constexpr uint32_t kStreamIdBits = 0x7fffffff;
// The level at which the headers are deflated unless another one is asked for.
constexpr int kDefaultLevel = 9;

}  // namespace

std::string Word(uint32_t value) {
  std::string bytes;
  for (int shift = 24; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<char>((value >> shift) & 0xff));
  }
  return bytes;
}

std::string ControlHeader(uint16_t type, uint8_t flags, uint32_t length, uint16_t version) {
  return Word(kControlBit | (static_cast<uint32_t>(version & 0x7fff) << 16) | type) +
         Word((static_cast<uint32_t>(flags) << 24) | (length & kMaxFrameLength));
}

std::string ControlFrame(uint16_t type, uint8_t flags, std::string_view body, uint16_t version) {
  return ControlHeader(type, flags, static_cast<uint32_t>(body.size()), version) +
         std::string(body);
}

std::string DataHeader(uint32_t stream_id, uint8_t flags, uint32_t length) {
  return Word(stream_id & kStreamIdBits) +
         Word((static_cast<uint32_t>(flags) << 24) | (length & kMaxFrameLength));
}

std::string DataFrame(uint32_t stream_id, std::string_view data, uint8_t flags) {
  return DataHeader(stream_id, flags, static_cast<uint32_t>(data.size())) + std::string(data);
}

std::string HeaderBlock(const HeaderList& headers) {
  std::string block = Word(static_cast<uint32_t>(headers.size()));
  for (const auto& [name, value] : headers) {
    block.append(Word(static_cast<uint32_t>(name.size())));
    block.append(name);
    block.append(Word(static_cast<uint32_t>(value.size())));
    block.append(value);
  }
  return block;
}

std::string SynStreamFrame(uint32_t stream_id, std::string_view block, uint8_t flags,
                           uint32_t associated_stream_id, uint8_t priority) {
  // The id of the stream, the id of the stream that it is associated to, three bits of priority
  // with five that are not used, and a byte for a slot.
  std::string body = Word(stream_id & kStreamIdBits) + Word(associated_stream_id & kStreamIdBits);
  body.push_back(static_cast<char>((priority & 0x7) << 5));
  body.push_back('\0');
  body.append(block);
  return ControlFrame(kSynStream, flags, body);
}

std::string SynReplyFrame(uint32_t stream_id, std::string_view block, uint8_t flags) {
  return ControlFrame(kSynReply, flags, Word(stream_id & kStreamIdBits) + std::string(block));
}

std::string HeadersFrame(uint32_t stream_id, std::string_view block, uint8_t flags) {
  return ControlFrame(kHeaders, flags, Word(stream_id & kStreamIdBits) + std::string(block));
}

std::string RstStreamFrame(uint32_t stream_id, uint32_t status) {
  return ControlFrame(kRstStream, 0, Word(stream_id & kStreamIdBits) + Word(status));
}

std::string SettingsFrame(const std::vector<std::pair<uint32_t, uint32_t>>& ids_and_values,
                          uint8_t flags) {
  // How many settings there are, and for each one a byte of flags, an id of 24 bits and a value.
  std::string body = Word(static_cast<uint32_t>(ids_and_values.size()));
  for (const auto& [id, value] : ids_and_values) {
    body.append(Word(id & 0xffffff));
    body.append(Word(value));
  }
  return ControlFrame(kSettings, flags, body);
}

std::string PingFrame(uint32_t id) { return ControlFrame(kPing, 0, Word(id)); }

std::string GoAwayFrame(uint32_t last_good_stream_id, uint32_t status) {
  return ControlFrame(kGoAway, 0, Word(last_good_stream_id & kStreamIdBits) + Word(status));
}

std::string WindowUpdateFrame(uint32_t stream_id, uint32_t delta) {
  return ControlFrame(kWindowUpdate, 0,
                      Word(stream_id & kStreamIdBits) + Word(delta & kStreamIdBits));
}

std::string_view Dictionary() {
  return std::string_view(reinterpret_cast<const char*>(kSpdyHeaderDictionary),
                          sizeof(kSpdyHeaderDictionary));
}

HeaderDeflater::HeaderDeflater() : HeaderDeflater(Dictionary(), kDefaultLevel) {}

HeaderDeflater::HeaderDeflater(std::string_view dictionary, int level)
    : stream_(std::make_unique<z_stream_s>()) {
  CHECK_EQ(deflateInit(stream_.get(), level), Z_OK);
  if (!dictionary.empty()) {
    CHECK_EQ(deflateSetDictionary(stream_.get(), reinterpret_cast<const Bytef*>(dictionary.data()),
                                  dictionary.size()),
             Z_OK);
  }
}

HeaderDeflater::~HeaderDeflater() { deflateEnd(stream_.get()); }

std::string HeaderDeflater::Deflate(std::string_view block) {
  constexpr size_t kBufferSize = 16384;
  z_stream_s* zs = stream_.get();
  zs->next_in = reinterpret_cast<Bytef*>(const_cast<char*>(block.data()));
  zs->avail_in = block.size();

  std::string out;
  char buffer[kBufferSize];
  while (true) {
    zs->next_out = reinterpret_cast<Bytef*>(buffer);
    zs->avail_out = kBufferSize;
    const int ret = deflate(zs, Z_SYNC_FLUSH);
    // Z_BUF_ERROR says that there was nothing left to do, which is how the last round ends if the
    // round before it filled the buffer.
    CHECK(ret == Z_OK || ret == Z_BUF_ERROR) << "deflate: " << ret;
    out.append(buffer, kBufferSize - zs->avail_out);
    if (zs->avail_out != 0) {
      break;
    }
  }
  return out;
}

}  // namespace spdy
}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
