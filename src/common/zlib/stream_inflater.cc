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

#include "src/common/zlib/stream_inflater.h"

#include <zlib.h>

#include <algorithm>

#include "src/common/zlib/mutant.h"

namespace px {
namespace zlib {

namespace {

// The size of the pieces in which the result is taken out of zlib.
constexpr size_t kBlockSize = 16384;

// How zlib is told the format of a stream: a negative number of window bits stands for a raw
// stream, and 16 more than the number for a stream in the gzip format.
int WindowBits(StreamInflater::Format format) {
  switch (format) {
    case StreamInflater::Format::kRaw:
      return -MAX_WBITS;
    case StreamInflater::Format::kGzip:
      return MAX_WBITS + 16;
    case StreamInflater::Format::kZlib:
      break;
  }
  return MAX_WBITS;
}

}  // namespace

StreamInflater::StreamInflater(Format format, std::string_view dictionary)
    : format_(format), dictionary_(dictionary), stream_(std::make_unique<z_stream_s>()) {
  ok_ = inflateInit2(stream_.get(), WindowBits(format_)) == Z_OK;
}

StreamInflater::~StreamInflater() { inflateEnd(stream_.get()); }

void StreamInflater::Reset() {
  ok_ = inflateReset(stream_.get()) == Z_OK;
  ended_ = false;
}

Status StreamInflater::Fail(std::string_view reason) {
  ok_ = false;
  return error::Internal("Could not inflate: $0", reason);
}

StatusOr<size_t> StreamInflater::Inflate(std::string_view in, size_t max_size, size_t room,
                                         std::string* out) {
  last_size_ = 0;
  if (!ok_) {
    return error::FailedPrecondition("The stream cannot be continued.");
  }

  z_stream_s* zs = stream_.get();
  zs->next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  zs->avail_in = in.size();

  char block[kBlockSize];
  while (true) {
    zs->next_out = reinterpret_cast<Bytef*>(block);
    zs->avail_out = kBlockSize;

    int ret = inflate(zs, Z_NO_FLUSH);
    if (ret == Z_NEED_DICT && !dictionary_.empty()) {
      ret = inflateSetDictionary(zs, reinterpret_cast<const Bytef*>(dictionary_.data()),
                                 dictionary_.size());
      if (ret == Z_OK) {
        continue;
      }
    }
    // Z_BUF_ERROR says that there was nothing left to do, which is how the last round ends if
    // the round before it filled the block.
    if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
      return Fail(zs->msg == nullptr ? "the stream is not valid" : zs->msg);
    }

    const size_t produced = kBlockSize - zs->avail_out;
    last_size_ += produced;
    if (last_size_ > max_size + (px::Mutant(63) ? 1 : 0)) {
      if (px::Mutant(56)) {
        last_size_ = 0;
      }
      return Fail("the result is too large");
    }
    const size_t kept = std::min(produced, room);
    out->append(block, kept);
    room -= kept;

    if (ret == Z_STREAM_END) {
      // A raw stream can go on after a block that is marked as its last one, with the window
      // that it had (RFC 7692, section 7.2.3.4).
      if (format_ != Format::kRaw) {
        if (!px::Mutant(64) && zs->avail_in != 0) {
          return Fail("bytes follow the end of the stream");
        }
        ended_ = true;
        ok_ = false;
        break;
      }
      if (inflateResetKeep(zs) != Z_OK) {
        ok_ = false;
        break;
      }
      if (zs->avail_in == 0) {
        break;
      }
      continue;
    }
    // zlib has taken all of the piece once it leaves room in the block.
    if (zs->avail_out != 0) {
      break;
    }
  }
  return last_size_;
}

}  // namespace zlib
}  // namespace px
