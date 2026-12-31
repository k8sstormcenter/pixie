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

// Tests that when body-size is 0, the message body won't be rewritten.
TEST(PreProcessRespRecordTest, ZeroSizedBodyNotRewritten) {
  Message message;
  message.type = message_type_t::kResponse;
  message.body_size = 0;
  EXPECT_THAT(message.body, StrEq("-"));
  PreProcessRespMessage(&message);
  EXPECT_THAT(message.body, StrEq("-"));
}

// The request for an upgrade stays open until a response to that very request refuses it.
TEST(StitchFramesTest, UpgradeIsRefusedByTheResponseToItsRequestOnly) {
  const auto request = [](uint64_t timestamp_ns, bool upgrade) {
    Message message;
    message.type = message_type_t::kRequest;
    message.timestamp_ns = timestamp_ns;
    if (upgrade) {
      message.headers = {{"Upgrade", "websocket"}};
    }
    return message;
  };
  const auto response = [](uint64_t timestamp_ns, int status) {
    Message message;
    message.type = message_type_t::kResponse;
    message.timestamp_ns = timestamp_ns;
    message.resp_status = status;
    // A response can name the protocols that a client could ask for.
    message.headers = {{"Upgrade", "websocket"}};
    return message;
  };

  const struct {
    std::string_view name;
    std::deque<Message> requests;
    std::deque<Message> responses;
    bool open;
  } kCases[] = {
      {"no response yet", {request(1, true)}, {}, true},
      {"refused", {request(1, true)}, {response(2, 400)}, false},
      {"refused with the first final status", {request(1, true)}, {response(2, 200)}, false},
      {"a response that is not final", {request(1, true)}, {response(2, 100)}, true},
      {"accepted", {request(1, true)}, {response(2, 101)}, true},
      {"a response from before the request", {request(2, true)}, {response(1, 200)}, true},
      {"the response to the request before",
       {request(1, false), request(3, true)},
       {response(2, 200)},
       true},
      {"the responses to both requests",
       {request(1, false), request(3, true)},
       {response(2, 200), response(4, 426)},
       false},
      {"the response to another request, while the request for it is not held any more",
       {request(1, false)},
       {response(2, 200)},
       true},
      {"refused, and asked for again",
       {request(1, true), request(3, true)},
       {response(2, 401)},
       true},
      {"refused two times",
       {request(1, true), request(3, true)},
       {response(2, 401), response(4, 401)},
       false},
      {"refused, and another request after that",
       {request(1, true), request(3, false)},
       {response(2, 401)},
       false},
  };
  for (const auto& c : kCases) {
    SCOPED_TRACE(c.name);
    std::deque<Message> requests = c.requests;
    std::deque<Message> responses = c.responses;
    StateWrapper state;
    state.global.websocket_upgrade_requested = true;

    StitchFrames<Record, Message, StateWrapper>(&requests, &responses, &state);

    EXPECT_EQ(state.global.websocket_upgrade_requested, c.open);
  }
}

TEST(PreProcessRespRecordTest, K8sProtobufResponseIsDecodedInsteadOfDropped) {
  std::string type_meta(
      "\x0a\x16"
      "coordination.k8s.io/v1"
      "\x12\x05"
      "Lease",
      31);
  std::string body("k8s\0", 4);
  body.push_back('\x0a');
  body.push_back(static_cast<char>(type_meta.size()));
  body.append(type_meta);

  Message message;
  message.type = message_type_t::kResponse;
  message.headers.insert({kContentType, "application/vnd.kubernetes.protobuf"});
  message.body = body;
  message.body_size = body.size();
  PreProcessRespMessage(&message);
  EXPECT_THAT(message.body, ::testing::HasSubstr(R"(kind: "Lease")"));
  EXPECT_EQ(message.body.find('\0'), std::string::npos);
}

TEST(PreProcessReqRecordTest, K8sProtobufRequestIsDecoded) {
  std::string type_meta(
      "\x0a\x02"
      "v1"
      "\x12\x06"
      "Secret",
      12);
  std::string body("k8s\0", 4);
  body.push_back('\x0a');
  body.push_back(static_cast<char>(type_meta.size()));
  body.append(type_meta);

  Message message;
  message.type = message_type_t::kRequest;
  message.headers.insert({kContentType, "application/vnd.kubernetes.protobuf"});
  message.body = body;
  message.body_size = body.size();
  PreProcessReqMessage(&message);
  EXPECT_EQ(message.body, "<redacted: k8s Secret protobuf>");
}

}  // namespace http
}  // namespace protocols
}  // namespace stirling
}  // namespace px
