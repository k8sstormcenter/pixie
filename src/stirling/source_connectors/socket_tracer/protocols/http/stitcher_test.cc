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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "src/common/json/json.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http/stitcher.h"

namespace px {
namespace stirling {
namespace protocols {
namespace http {

using ::px::utils::ToJSONString;
using ::testing::Contains;
using ::testing::Pair;
using ::testing::StrEq;

TEST(PreProcessRespRecordTest, GzipCompressedContentIsDecompressed) {
  Message message;
  message.type = message_type_t::kResponse;
  message.headers.insert({kContentEncoding, "gzip"});
  // Not really json, but specify json so the content is not ignored.
  message.headers.insert({kContentType, "json"});
  const uint8_t compressed_bytes[] = {0x1f, 0x8b, 0x08, 0x00, 0x37, 0xf0, 0xbf, 0x5c, 0x00,
                                      0x03, 0x0b, 0xc9, 0xc8, 0x2c, 0x56, 0x00, 0xa2, 0x44,
                                      0x85, 0x92, 0xd4, 0xe2, 0x12, 0x2e, 0x00, 0x8c, 0x2d,
                                      0xc0, 0xfa, 0x0f, 0x00, 0x00, 0x00};
  message.body.assign(reinterpret_cast<const char*>(compressed_bytes), sizeof(compressed_bytes));
  PreProcessRespMessage(&message);
  EXPECT_EQ("This is a test\n", message.body);
}

// Determines if the character should be percent encoded accoridng to the URL
// encoding spec https://en.wikipedia.org/wiki/Percent-encoding
bool IsUnreservedChar(unsigned char c) {
  return (c >= 0x30 && c <= 0x39) || (c >= 0x41 && c <= 0x5A) || (c >= 0x61 && c <= 0x7A) ||
         c == '-' || c == '_' || c == '.' || c == '~';
}

constexpr unsigned char hex[] = "0123456789ABCDEF";

std::string HTTPUrlEncode(std::string_view input) {
  std::string encoded = "";
  for (auto c : input) {
    if (IsUnreservedChar(c)) {
      encoded.push_back(c);
    } else {
      encoded.push_back('%');
      encoded.push_back(hex[c >> 4]);
      encoded.push_back(hex[c & 0xf]);
    }
  }
  return encoded;
}

TEST(PreProcessRespRecordTest, ContentHeaderIsNotAdded) {
  Message message;
  message.type = message_type_t::kResponse;
  message.body = "test";
  message.headers.insert({kContentType, "text"});
  PreProcessRespMessage(&message);
  EXPECT_EQ("<removed: non-text content-type>", message.body);
  EXPECT_THAT(message.headers, Contains(Pair(kContentType, "text")));
}

TEST(PreProcessReqRecordTest, FormUrlEncodedDataIsDecoded) {
  std::map<std::string, std::vector<std::string>> payload = {
      {"commands", {"nested1", "nested2"}},
      {"params", {"name", "email"}},
  };
  auto json_str = ToJSONString(payload);
  Message message;
  message.type = message_type_t::kRequest;
  message.body = HTTPUrlEncode(json_str);
  message.headers.insert({kContentType, "application/x-www-form-urlencoded"});
  PreProcessReqMessage(&message);
  EXPECT_EQ(json_str, message.body);
  EXPECT_THAT(message.headers, Contains(Pair(kContentType, "application/x-www-form-urlencoded")));
}

TEST(PreProcessReqRecordTest, FormUrlEncodedWithCharsetIsDecoded) {
  Message message;
  message.type = message_type_t::kRequest;
  message.body = "key=hello+world%21";
  message.headers.insert({kContentType, "application/x-www-form-urlencoded; charset=UTF-8"});
  PreProcessReqMessage(&message);
  EXPECT_EQ("key=hello world!", message.body);
}

TEST(PreProcessReqRecordTest, UntypedBinaryPutRetainsForensicHeaderHashAndHexPreview) {
  Message message;
  message.type = message_type_t::kRequest;
  message.req_method = "PUT";
  message.req_path = "/upload/batch-1/note.bin";
  message.body = std::string("@7}BL\x0f\x04#6!@\x1e(tv\x03", 16);
  message.body_size = 400000;
  PreProcessReqMessage(&message);
  EXPECT_EQ(400000, message.body_size);
  EXPECT_THAT(message.body,
              ::testing::StartsWith("<binary: magic=octet-stream captured=16B sha256="));
  EXPECT_THAT(message.body, ::testing::HasSubstr(" hex=40377d424c0f04233621401e28747603>"));
}

TEST(PreProcessReqRecordTest, UploadedElfWithOctetStreamContentTypeIsNotStripped) {
  Message message;
  message.type = message_type_t::kRequest;
  message.headers.insert({kContentType, "application/octet-stream"});
  message.body = std::string(
      "\x7f"
      "ELF\x02\x01\x01\x00",
      8);
  message.body_size = 65536;
  PreProcessReqMessage(&message);
  EXPECT_THAT(message.body, ::testing::StartsWith("<binary: magic=elf captured=8B sha256="));
  EXPECT_THAT(message.body, ::testing::HasSubstr(" hex=7f454c4602010100>"));
}

TEST(PreProcessReqRecordTest, GzipRequestInflatesTextAndPreservesTruncatedStreamBytes) {
  const uint8_t compressed_bytes[] = {0x1f, 0x8b, 0x08, 0x00, 0x37, 0xf0, 0xbf, 0x5c, 0x00,
                                      0x03, 0x0b, 0xc9, 0xc8, 0x2c, 0x56, 0x00, 0xa2, 0x44,
                                      0x85, 0x92, 0xd4, 0xe2, 0x12, 0x2e, 0x00, 0x8c, 0x2d,
                                      0xc0, 0xfa, 0x0f, 0x00, 0x00, 0x00};
  {
    Message ok_msg;
    ok_msg.type = message_type_t::kRequest;
    ok_msg.headers.insert({kContentEncoding, "gzip"});
    ok_msg.headers.insert({kContentType, "application/json"});
    ok_msg.body.assign(reinterpret_cast<const char*>(compressed_bytes), sizeof(compressed_bytes));
    PreProcessReqMessage(&ok_msg);
    EXPECT_EQ("This is a test\n", ok_msg.body);
  }
  {
    // Truncated gzip capture: must NOT become "<Failed to gunzip body>"; raw gzip bytes stay.
    Message trunc_msg;
    trunc_msg.type = message_type_t::kRequest;
    trunc_msg.headers.insert({kContentEncoding, "gzip"});
    trunc_msg.body.assign(reinterpret_cast<const char*>(compressed_bytes), 12);
    PreProcessReqMessage(&trunc_msg);
    EXPECT_THAT(trunc_msg.body, ::testing::StartsWith("<binary: magic=gzip captured=12B sha256="));
    EXPECT_THAT(trunc_msg.body, ::testing::HasSubstr(" hex=1f8b080037f0bf5c00030bc9>"));
  }
}

TEST(PreProcessReqRecordTest, SendfileNulFillerPreserved) {
  Message message;
  message.type = message_type_t::kRequest;
  message.body = std::string(128, '\0');
  message.body_size = 128;
  PreProcessReqMessage(&message);
  EXPECT_EQ(std::string(128, '\0'), message.body);
}

// Tests that when body-size is 0, the message body won't be rewritten.
TEST(PreProcessRespRecordTest, ZeroSizedBodyNotRewritten) {
  Message message;
  message.type = message_type_t::kResponse;
  message.body_size = 0;
  EXPECT_THAT(message.body, StrEq("-"));
  PreProcessRespMessage(&message);
  EXPECT_THAT(message.body, StrEq("-"));
}

}  // namespace http
}  // namespace protocols
}  // namespace stirling
}  // namespace px
