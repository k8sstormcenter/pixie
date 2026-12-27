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

TEST_F(ZlibTest, truncated_input) {
  // Without the 8 bytes of the gzip trailer.
  std::string truncated = GetCompressedString();
  truncated.resize(truncated.size() - 8);
  EXPECT_NOT_OK(px::zlib::Inflate(truncated));
  EXPECT_OK_AND_EQ(px::zlib::InflateTruncated(truncated), GetExpectedResult());

  // Only a part of the gzip header.
  truncated.resize(6);
  EXPECT_NOT_OK(px::zlib::InflateTruncated(truncated));
}

TEST_F(ZlibTest, inflate_truncated_accepts_only_valid_data) {
  EXPECT_OK_AND_EQ(px::zlib::InflateTruncated(GetCompressedString()), GetExpectedResult());

  std::string corrupt = GetCompressedString();
  corrupt[corrupt.size() - 8] ^= 0x01;
  EXPECT_NOT_OK(px::zlib::InflateTruncated(corrupt));
}

}  // namespace px
