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

#include <zlib.h>

#include <string>
#include <string_view>

#include "src/common/base/base.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// zlib is told the format of a stream by its number of window bits: 16 more than the number
// stand for the gzip format.
constexpr int kZlibFormat = MAX_WBITS;
constexpr int kGzipFormat = MAX_WBITS + 16;

// Deflates content the way an application does it by itself: into a stream in the zlib format
// (RFC 1950) or in the gzip format (RFC 1952), which it can flush where a message ends.
class Packer : public NotCopyMoveable {
 public:
  explicit Packer(int window_bits, int level = Z_DEFAULT_COMPRESSION) {
    constexpr int kMemLevel = 8;
    CHECK_EQ(deflateInit2(&stream_, level, Z_DEFLATED, window_bits, kMemLevel, Z_DEFAULT_STRATEGY),
             Z_OK);
  }

  ~Packer() { deflateEnd(&stream_); }

  z_stream* stream() { return &stream_; }

  // The bytes that the content adds to the stream. After them the stream is flushed
  // (Z_SYNC_FLUSH or Z_FULL_FLUSH), or it is ended (Z_FINISH).
  std::string Pack(std::string_view content, int flush) {
    constexpr size_t kBlockSize = 16384;
    stream_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(content.data()));
    stream_.avail_in = content.size();

    std::string out;
    char block[kBlockSize];
    while (true) {
      stream_.next_out = reinterpret_cast<Bytef*>(block);
      stream_.avail_out = kBlockSize;
      const int ret = deflate(&stream_, flush);
      CHECK(ret == Z_OK || ret == Z_STREAM_END || ret == Z_BUF_ERROR) << "deflate: " << ret;
      out.append(block, kBlockSize - stream_.avail_out);
      // zlib is done when it ends the stream, or when it leaves room in the block.
      if (flush == Z_FINISH ? ret == Z_STREAM_END : stream_.avail_out != 0) {
        break;
      }
    }
    return out;
  }

 private:
  z_stream stream_ = {};
};

// The content as one gzip member.
inline std::string Gzip(std::string_view content, int level = Z_DEFAULT_COMPRESSION) {
  Packer packer(kGzipFormat, level);
  return packer.Pack(content, Z_FINISH);
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
