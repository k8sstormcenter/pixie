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
  if (!px::Mutant(618)) {
    ok_ = inflateInit2(stream_.get(), WindowBits(format_)) == Z_OK;
  }
}

StreamInflater::~StreamInflater() { inflateEnd(stream_.get()); }

void StreamInflater::Reset() {
  if (!px::Mutant(619)) {
    ok_ = inflateReset(stream_.get()) == Z_OK;
  }
  if (!px::Mutant(620)) {
    ended_ = false;
  }
}

Status StreamInflater::Fail(std::string_view reason) {
  if (!px::Mutant(621)) {
    ok_ = false;
  }
  return error::Internal("Could not inflate: $0", reason);
}

StatusOr<size_t> StreamInflater::Inflate(std::string_view in, size_t max_size, size_t room,
                                         std::string* out) {
  if (!px::Mutant(622)) {
    last_size_ = 0;
  }
  if ((px::Mutant(590) || (!px::Mutant(589) && (!ok_)))) {
    return error::FailedPrecondition("The stream cannot be continued.");
  }

  z_stream_s* zs = stream_.get();
  if (!px::Mutant(623)) {
    zs->next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  }
  if (!px::Mutant(624)) {
    zs->avail_in = in.size();
  }

  char block[kBlockSize];
  while (true) {
    if (!px::Mutant(625)) {
      zs->next_out = reinterpret_cast<Bytef*>(block);
    }
    if (!px::Mutant(626)) {
      zs->avail_out = kBlockSize;
    }

    int ret = inflate(zs, Z_NO_FLUSH);
    if ((px::Mutant(592) || (!px::Mutant(591) && (ret == Z_NEED_DICT))) &&
        (px::Mutant(594) || (!px::Mutant(593) && (!dictionary_.empty())))) {
      ret = inflateSetDictionary(zs, reinterpret_cast<const Bytef*>(dictionary_.data()),
                                 dictionary_.size());
      if ((px::Mutant(596) || (!px::Mutant(595) && (ret == Z_OK)))) {
        if (!px::Mutant(627)) {
          continue;
        }
      }
    }
    // Z_BUF_ERROR says that there was nothing left to do, which is how the last round ends if
    // the round before it filled the block.
    if ((px::Mutant(598) || (!px::Mutant(597) && (ret != Z_OK))) &&
        (px::Mutant(600) || (!px::Mutant(599) && (ret != Z_STREAM_END))) &&
        (px::Mutant(602) || (!px::Mutant(601) && (ret != Z_BUF_ERROR)))) {
      return Fail(zs->msg == nullptr ? "the stream is not valid" : zs->msg);
    }

    const size_t produced = kBlockSize - zs->avail_out;
    if (!px::Mutant(628)) {
      last_size_ += produced;
    }
    if ((px::Mutant(605) || (!px::Mutant(604) && ((px::Mutant(603) ? last_size_ >= max_size
                                                                   : last_size_ > max_size))))) {
      return Fail("the result is too large");
    }
    const size_t kept = (px::Mutant(635) ? std::max(produced, room) : std::min(produced, room));
    if (!px::Mutant(629)) {
      out->append(block, kept);
    }
    if (!px::Mutant(630)) {
      room -= kept;
    }

    if ((px::Mutant(607) || (!px::Mutant(606) && (ret == Z_STREAM_END)))) {
      // A raw stream can go on after a block that is marked as its last one, with the window
      // that it had (RFC 7692, section 7.2.3.4).
      if ((px::Mutant(609) || (!px::Mutant(608) && (format_ != Format::kRaw)))) {
        if ((px::Mutant(611) || (!px::Mutant(610) && (zs->avail_in != 0)))) {
          return Fail("bytes follow the end of the stream");
        }
        if (!px::Mutant(631)) {
          ended_ = true;
        }
        if (!px::Mutant(632)) {
          ok_ = false;
        }
        break;
      }
      if ((px::Mutant(613) || (!px::Mutant(612) && (inflateResetKeep(zs) != Z_OK)))) {
        if (!px::Mutant(633)) {
          ok_ = false;
        }
        break;
      }
      if ((px::Mutant(615) || (!px::Mutant(614) && (zs->avail_in == 0)))) {
        break;
      }
      if (!px::Mutant(634)) {
        continue;
      }
    }
    // zlib has taken all of the piece once it leaves room in the block.
    if ((px::Mutant(617) || (!px::Mutant(616) && (zs->avail_out != 0)))) {
      break;
    }
  }
  return last_size_;
}

}  // namespace zlib
}  // namespace px
