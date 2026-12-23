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

#include "src/common/zlib/zlib_wrapper.h"

#include <zlib.h>

#include <algorithm>
#include <string>

#include "src/common/base/base.h"

namespace px {
namespace zlib {

StatusOr<std::string> Inflate(std::string_view in, size_t output_block_size,
                              size_t max_output_bytes) {
  if (output_block_size == 0) {
    output_block_size = 16384;
  }

  z_stream zs = {};

  if (inflateInit2(&zs, MAX_WBITS + 16) != Z_OK) {
    return error::Internal("inflateInit2 failed while decompressing.");
  }

  // Setup input buffer.
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  zs.avail_in = in.size();

  int ret = Z_OK;
  std::string out;

  // Get the decompressed bytes blockwise using repeated calls to inflate.
  do {
    if (max_output_bytes > 0 && zs.total_out > max_output_bytes) {
      inflateEnd(&zs);
      return error::ResourceUnavailable("Inflated output exceeded max_output_bytes ($0)",
                                        max_output_bytes);
    }
    size_t grow = output_block_size;
    if (max_output_bytes > 0) {
      size_t cap_plus_one = max_output_bytes + 1;
      if (zs.total_out >= cap_plus_one) {
        inflateEnd(&zs);
        return error::ResourceUnavailable("Inflated output exceeded max_output_bytes ($0)",
                                          max_output_bytes);
      }
      grow = std::min(output_block_size, cap_plus_one - zs.total_out);
    }
    out.resize(zs.total_out + grow);
    zs.next_out = reinterpret_cast<Bytef*>(out.data() + zs.total_out);
    zs.avail_out = out.size() - zs.total_out;

    ret = inflate(&zs, 0);
  } while (ret == Z_OK);

  if (max_output_bytes > 0 && zs.total_out > max_output_bytes) {
    inflateEnd(&zs);
    return error::ResourceUnavailable("Inflated output exceeded max_output_bytes ($0)",
                                      max_output_bytes);
  }

  out.resize(zs.total_out);

  const char* err_msg = zs.msg != nullptr ? zs.msg : "corrupt or truncated deflate stream";
  inflateEnd(&zs);

  if (ret != Z_STREAM_END) {
    // An error occurred that was not EOF.
    return error::Internal("Exception during zlib decompression: $0", err_msg);
  }

  return out;
}

}  // namespace zlib
}  // namespace px
