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
#include <limits>
#include <string>

#include "src/common/base/base.h"
#include "src/common/zlib/zlib_wrapper.h"

namespace px {
namespace zlib {

namespace {

StatusOr<std::string> InflateImpl(std::string_view in, size_t output_block_size,
                                  size_t max_output_bytes, bool accept_truncated_input) {
  z_stream zs = {};

  if (inflateInit2(&zs, MAX_WBITS + 16) != Z_OK) {
    return error::Internal("inflateInit2 failed while decompressing.");
  }

  // Setup input buffer.
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  zs.avail_in = in.size();

  int ret;
  std::string out;

  // Get the decompressed bytes blockwise using repeated calls to inflate.
  do {
    out.resize(zs.total_out + std::min(output_block_size, max_output_bytes - zs.total_out));
    zs.next_out = reinterpret_cast<Bytef*>(out.data() + zs.total_out);
    zs.avail_out = out.size() - zs.total_out;

    ret = inflate(&zs, 0);
  } while (ret == Z_OK && zs.total_out < max_output_bytes);

  out.resize(zs.total_out);

  inflateEnd(&zs);

  // The output limit was reached.
  if (ret == Z_OK) {
    return out;
  }

  // The input ended before the stream did, and was valid up to there.
  if (accept_truncated_input && ret == Z_BUF_ERROR && zs.avail_in == 0 && !out.empty()) {
    return out;
  }

  if (ret != Z_STREAM_END) {
    // An error occurred that was not EOF.
    return error::Internal("Exception during zlib decompression: $0",
                           zs.msg != nullptr ? zs.msg : zError(ret));
  }

  return out;
}

}  // namespace

StatusOr<std::string> Inflate(std::string_view in, size_t output_block_size) {
  return InflateImpl(in, output_block_size, std::numeric_limits<size_t>::max(),
                     /*accept_truncated_input*/ false);
}

StatusOr<std::string> InflateBounded(std::string_view in, size_t max_output_bytes,
                                     bool accept_truncated_input) {
  constexpr size_t kOutputBlockSize = 16384;
  if (max_output_bytes == 0) {
    return error::InvalidArgument("max_output_bytes must be positive.");
  }
  return InflateImpl(in, kOutputBlockSize, max_output_bytes, accept_truncated_input);
}

}  // namespace zlib
}  // namespace px
