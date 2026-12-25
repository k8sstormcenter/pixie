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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/content_inflater.h"

#include <string>

#include <absl/strings/str_cat.h>

#include "src/common/testing/testing.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

constexpr size_t kLimit = 1024;

// {"op":1,"d":"Hello"} as a gzip member.
constexpr std::string_view kGzip(
    "\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\x03\xab\x56\xca\x2f\x50\xb2\x32\xd4\x51\x4a"
    "\x51\xb2\x52\xf2\x48\xcd\xc9\xc9\x57\xaa\x05\x00\x9d\xb0\xfe\x66\x14\x00\x00\x00",
    40);

// {"op":2,"d":"Hello"} as a zlib stream.
constexpr std::string_view kZlib(
    "\x78\x9c\xab\x56\xca\x2f\x50\xb2\x32\xd2\x51\x4a\x51\xb2\x52\xf2\x48\xcd\xc9\xc9"
    "\x57\xaa\x05\x00\x3a\x74\x05\xce",
    28);

// Two messages that are one zlib stream, which is flushed after each of them.
constexpr char kStreamFirstText[] = R"({"op":10,"d":{"heartbeat_interval":41250}})";
constexpr char kStreamSecondText[] = R"({"op":0,"t":"READY","d":{"heartbeat_interval":41250}})";
constexpr std::string_view kStreamFirst(
    "\x78\x9c\xaa\x56\xca\x2f\x50\xb2\x32\x34\xd0\x51\x4a\x51\xb2\xaa\x56\xca\x48\x4d"
    "\x2c\x2a\x49\x4a\x4d\x2c\x89\xcf\xcc\x2b\x49\x2d\x2a\x4b\xcc\x51\xb2\x32\x31\x34"
    "\x32\x35\xa8\xad\x05\x00\x00\x00\xff\xff",
    50);
constexpr std::string_view kStreamSecond(
    "\xaa\x06\xab\x04\x2a\x2c\x51\xb2\x52\x0a\x72\x75\x74\x89\x54\x22\xac\x09\x00\x00"
    "\x00\xff\xff",
    23);

Message Binary(std::string_view payload) {
  Message msg;
  msg.type = message_type_t::kResponse;
  msg.opcode = Opcode::kBinary;
  msg.fragments = 1;
  msg.payload = std::string(payload);
  msg.payload_size = payload.size();
  return msg;
}

}  // namespace

TEST(ContentInflaterTest, GzipMemberPerMessage) {
  ContentInflater inflater;
  for (int i = 0; i < 2; ++i) {
    Message msg = Binary(kGzip);
    ASSERT_TRUE(inflater.Inflate(kLimit, &msg));
    EXPECT_EQ(msg.payload, R"({"op":1,"d":"Hello"})");
    EXPECT_EQ(msg.payload_size, 20U);
    EXPECT_TRUE(msg.compressed);
  }
}

TEST(ContentInflaterTest, ZlibStreamPerMessage) {
  ContentInflater inflater;
  for (int i = 0; i < 2; ++i) {
    Message msg = Binary(kZlib);
    ASSERT_TRUE(inflater.Inflate(kLimit, &msg));
    EXPECT_EQ(msg.payload, R"({"op":2,"d":"Hello"})");
    EXPECT_EQ(msg.payload_size, 20U);
    EXPECT_TRUE(msg.compressed);
  }
}

TEST(ContentInflaterTest, OneZlibStreamOverTheMessages) {
  ContentInflater inflater;

  Message first = Binary(kStreamFirst);
  ASSERT_TRUE(inflater.Inflate(kLimit, &first));
  EXPECT_EQ(first.payload, kStreamFirstText);

  // The second message has no header of its own, and refers to the first.
  Message second = Binary(kStreamSecond);
  ASSERT_TRUE(inflater.Inflate(kLimit, &second));
  EXPECT_EQ(second.payload, kStreamSecondText);
  EXPECT_EQ(second.payload_size, sizeof(kStreamSecondText) - 1);

  ContentInflater other;
  Message alone = Binary(kStreamSecond);
  EXPECT_FALSE(other.Inflate(kLimit, &alone));
  EXPECT_EQ(alone.payload, kStreamSecond);
}

TEST(ContentInflaterTest, TextBetweenTheMessagesOfAStreamIsLeftAlone) {
  ContentInflater inflater;
  Message first = Binary(kStreamFirst);
  ASSERT_TRUE(inflater.Inflate(kLimit, &first));

  Message text = Binary("ping");
  text.opcode = Opcode::kText;
  EXPECT_FALSE(inflater.Inflate(kLimit, &text));
  EXPECT_EQ(text.payload, "ping");

  Message second = Binary(kStreamSecond);
  ASSERT_TRUE(inflater.Inflate(kLimit, &second));
  EXPECT_EQ(second.payload, kStreamSecondText);
}

TEST(ContentInflaterTest, EmptyMessageLeavesAStreamWhereItIs) {
  ContentInflater inflater;
  Message first = Binary(kStreamFirst);
  ASSERT_TRUE(inflater.Inflate(kLimit, &first));

  Message empty = Binary("");
  EXPECT_FALSE(inflater.Inflate(kLimit, &empty));
  EXPECT_FALSE(empty.compressed);

  Message second = Binary(kStreamSecond);
  ASSERT_TRUE(inflater.Inflate(kLimit, &second));
  EXPECT_EQ(second.payload, kStreamSecondText);
}

TEST(ContentInflaterTest, BytesAfterTheEndOfTheContentAreNotDropped) {
  ContentInflater inflater;
  for (const std::string& payload :
       {absl::StrCat(kGzip, "more"), absl::StrCat(kGzip, kGzip), absl::StrCat(kZlib, "more")}) {
    Message msg = Binary(payload);
    EXPECT_FALSE(inflater.Inflate(kLimit, &msg));
    EXPECT_EQ(msg.payload, payload);
    EXPECT_FALSE(msg.compressed);
  }
}

// The bytes that are left can be whole content although the message was longer.
TEST(ContentInflaterTest, PayloadThatWasCutIsLeftAlone) {
  ContentInflater inflater;
  for (const std::string_view payload : {kGzip, kZlib, kStreamFirst}) {
    Message msg = Binary(payload);
    msg.payload_size += 1;
    EXPECT_FALSE(inflater.Inflate(kLimit, &msg));
    EXPECT_EQ(msg.payload, payload);
    EXPECT_FALSE(msg.compressed);
  }
}

// A message can end like a part of a stream that was flushed without being one.
TEST(ContentInflaterTest, BytesThatOnlyBeginAndEndLikeAStreamAreLeftAlone) {
  constexpr std::string_view kBegin("\x78\x9c", 2);
  constexpr std::string_view kEnd("\x00\x00\xff\xff", 4);
  ContentInflater inflater;
  const std::string payload = absl::StrCat(kBegin, "\xff\xff\xff\xff", kEnd);
  Message msg = Binary(payload);
  EXPECT_FALSE(inflater.Inflate(kLimit, &msg));
  EXPECT_EQ(msg.payload, payload);
  EXPECT_FALSE(msg.compressed);

  Message next = Binary(kStreamFirst);
  ASSERT_TRUE(inflater.Inflate(kLimit, &next));
  EXPECT_EQ(next.payload, kStreamFirstText);
}

TEST(ContentInflaterTest, StreamEndsWithAMessageThatDoesNotContinueIt) {
  ContentInflater inflater;
  Message first = Binary(kStreamFirst);
  ASSERT_TRUE(inflater.Inflate(kLimit, &first));

  Message other = Binary("not a part of the stream");
  EXPECT_FALSE(inflater.Inflate(kLimit, &other));
  EXPECT_EQ(other.payload, "not a part of the stream");
  EXPECT_FALSE(other.compressed);

  Message second = Binary(kStreamSecond);
  EXPECT_FALSE(inflater.Inflate(kLimit, &second));
  EXPECT_EQ(second.payload, kStreamSecond);

  // A new stream starts with a header.
  Message again = Binary(kStreamFirst);
  ASSERT_TRUE(inflater.Inflate(kLimit, &again));
  EXPECT_EQ(again.payload, kStreamFirstText);
}

TEST(ContentInflaterTest, StreamIsNotFollowedOverLostBytes) {
  ContentInflater inflater;
  Message first = Binary(kStreamFirst);
  ASSERT_TRUE(inflater.Inflate(kLimit, &first));

  // Messages of the stream were among the bytes that were lost before this one.
  Message second = Binary(kStreamSecond);
  second.after_gap = true;
  EXPECT_FALSE(inflater.Inflate(kLimit, &second));
  EXPECT_EQ(second.payload, kStreamSecond);
}

TEST(ContentInflaterTest, LostBytesBeforeATextMessageEndAStreamToo) {
  ContentInflater inflater;
  Message first = Binary(kStreamFirst);
  ASSERT_TRUE(inflater.Inflate(kLimit, &first));

  Message text = Binary("note");
  text.opcode = Opcode::kText;
  text.after_gap = true;
  EXPECT_FALSE(inflater.Inflate(kLimit, &text));
  Message second = Binary(kStreamSecond);
  EXPECT_FALSE(inflater.Inflate(kLimit, &second));
  EXPECT_EQ(second.payload, kStreamSecond);
}

TEST(ContentInflaterTest, RemovedMessageEndsAStream) {
  ContentInflater inflater;
  Message first = Binary(kStreamFirst);
  ASSERT_TRUE(inflater.Inflate(kLimit, &first));

  // A message of the stream of which not all bytes were captured, and that had as many bytes
  // as what stands in the place of its payload.
  Message removed = Binary("<removed: incomplete>");
  removed.removed = true;
  EXPECT_FALSE(inflater.Inflate(kLimit, &removed));
  EXPECT_EQ(removed.payload, "<removed: incomplete>");
  Message second = Binary(kStreamSecond);
  EXPECT_FALSE(inflater.Inflate(kLimit, &second));
}

TEST(ContentInflaterTest, KeepsAsMuchAsTheLimitAllows) {
  ContentInflater inflater;
  Message msg = Binary(kGzip);
  ASSERT_TRUE(inflater.Inflate(5, &msg));
  EXPECT_EQ(msg.payload, R"({"op")");
  EXPECT_EQ(msg.payload_size, 20U);
}

TEST(ContentInflaterTest, OtherMessagesAreLeftAlone) {
  ContentInflater inflater;

  Message plain = Binary("Hello");
  EXPECT_FALSE(inflater.Inflate(kLimit, &plain));
  EXPECT_EQ(plain.payload, "Hello");
  EXPECT_EQ(plain.payload_size, 5U);
  EXPECT_FALSE(plain.compressed);

  Message text = Binary(kGzip);
  text.opcode = Opcode::kText;
  EXPECT_FALSE(inflater.Inflate(kLimit, &text));
  EXPECT_EQ(text.payload, kGzip);

  // Compressed with permessage-deflate, and not inflated.
  Message removed = Binary(kGzip);
  removed.compressed = true;
  EXPECT_FALSE(inflater.Inflate(kLimit, &removed));
  EXPECT_EQ(removed.payload, kGzip);

  Message cut = Binary(kGzip.substr(0, 30));
  cut.payload_size = kGzip.size();
  EXPECT_FALSE(inflater.Inflate(kLimit, &cut));
  EXPECT_EQ(cut.payload, kGzip.substr(0, 30));
  EXPECT_EQ(cut.payload_size, kGzip.size());

  Message short_gzip = Binary(kGzip.substr(0, 30));
  EXPECT_FALSE(inflater.Inflate(kLimit, &short_gzip));
  EXPECT_EQ(short_gzip.payload, kGzip.substr(0, 30));

  Message header_only = Binary(std::string(kZlib.substr(0, 2)) + "and then something else");
  EXPECT_FALSE(inflater.Inflate(kLimit, &header_only));
  EXPECT_FALSE(header_only.compressed);

  // Inflates, but neither ends the stream nor was flushed.
  Message unflushed = Binary(kStreamFirst.substr(0, kStreamFirst.size() - 4));
  EXPECT_FALSE(inflater.Inflate(kLimit, &unflushed));
  EXPECT_EQ(unflushed.payload, kStreamFirst.substr(0, kStreamFirst.size() - 4));
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
