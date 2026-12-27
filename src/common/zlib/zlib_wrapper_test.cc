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
#include <string>
#include <string_view>

#include "src/common/testing/testing.h"

namespace px {

class ZlibTest : public ::testing::Test {
 private:
  inline static const uint8_t compressed_str_bytes_[] = {
      0x1f, 0x8b, 0x08, 0x00, 0x37, 0xf0, 0xbf, 0x5c, 0x00, 0x03, 0x0b,
      0xc9, 0xc8, 0x2c, 0x56, 0x00, 0xa2, 0x44, 0x85, 0x92, 0xd4, 0xe2,
      0x12, 0x2e, 0x00, 0x8c, 0x2d, 0xc0, 0xfa, 0x0f, 0x00, 0x00, 0x00};
  inline static const std::string expected_result_ = "This is a test\n";

 public:
  std::string GetCompressedString() {
    return std::string(reinterpret_cast<const char*>(compressed_str_bytes_),
                       sizeof(compressed_str_bytes_));
  }

  std::string GetExpectedResult() { return expected_result_; }
};

TEST_F(ZlibTest, inflate_test) {
  auto result = px::zlib::Inflate(GetCompressedString());
  EXPECT_OK_AND_EQ(result, GetExpectedResult());
}

TEST_F(ZlibTest, bounded_truncated_input) {
  // Without the 8 bytes of the gzip trailer.
  std::string truncated = GetCompressedString();
  truncated.resize(truncated.size() - 8);
  EXPECT_NOT_OK(px::zlib::Inflate(truncated));
  EXPECT_NOT_OK(px::zlib::InflateBounded(truncated, 1024, /*accept_truncated_input*/ false));
  EXPECT_OK_AND_EQ(px::zlib::InflateBounded(truncated, 1024, /*accept_truncated_input*/ true),
                   GetExpectedResult());

  // Only a part of the gzip header.
  truncated.resize(6);
  EXPECT_NOT_OK(px::zlib::InflateBounded(truncated, 1024, /*accept_truncated_input*/ true));
}

TEST_F(ZlibTest, bounded_rejects_corrupt_input) {
  EXPECT_OK_AND_EQ(
      px::zlib::InflateBounded(GetCompressedString(), 1024, /*accept_truncated_input*/ true),
      GetExpectedResult());

  std::string corrupt = GetCompressedString();
  corrupt[corrupt.size() - 8] ^= 0x01;
  EXPECT_NOT_OK(px::zlib::InflateBounded(corrupt, 1024, /*accept_truncated_input*/ true));
}

TEST_F(ZlibTest, bounded_output) {
  // 16 MiB of zeros, which gzip shrinks about a thousandfold.
  const std::string zeros(16 * 1024 * 1024, '\0');
  z_stream zs = {};
  ASSERT_EQ(deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, MAX_WBITS + 16, /*memLevel*/ 8,
                         Z_DEFAULT_STRATEGY),
            Z_OK);
  std::string compressed(deflateBound(&zs, zeros.size()), '\0');
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(zeros.data()));
  zs.avail_in = zeros.size();
  zs.next_out = reinterpret_cast<Bytef*>(compressed.data());
  zs.avail_out = compressed.size();
  ASSERT_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
  compressed.resize(zs.total_out);
  deflateEnd(&zs);
  ASSERT_LT(compressed.size(), 32 * 1024U);

  // Limits around the size of an output block, for the complete stream and for a part of it.
  const std::string_view complete = compressed;
  for (const std::string_view in : {complete, complete.substr(0, complete.size() / 2)}) {
    for (const size_t limit : {1, 16383, 16384, 16385, 1024 * 1024}) {
      for (const bool accept_truncated_input : {false, true}) {
        auto result = px::zlib::InflateBounded(in, limit, accept_truncated_input);
        ASSERT_OK(result);
        EXPECT_EQ(result.ValueOrDie(), std::string(limit, '\0'));
      }
    }
  }
  EXPECT_OK_AND_EQ(px::zlib::InflateBounded(complete, zeros.size() + 1, false), zeros);
}

}  // namespace px
