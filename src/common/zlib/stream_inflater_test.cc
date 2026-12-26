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

#include <limits>
#include <string>

#include "src/common/testing/testing.h"

namespace px {
namespace zlib {

namespace {

constexpr size_t kNoLimit = std::numeric_limits<size_t>::max();

// "Hello" as the first and as the second message of a raw stream, and as a block that is marked
// as the last one of its stream (RFC 7692, sections 7.2.3.1, 7.2.3.2 and 7.2.3.4).
constexpr std::string_view kHello("\xf2\x48\xcd\xc9\xc9\x07\x00", 7);
constexpr std::string_view kHelloAgain("\xf2\x00\x11\x00\x00", 5);
constexpr std::string_view kHelloInLastBlock("\xf3\x48\xcd\xc9\xc9\x07\x00\x00", 8);

// What the sender of a compressed WebSocket message removes from the end of the message.
constexpr std::string_view kTail("\x00\x00\xff\xff", 4);

std::string WithTail(std::string_view deflated) {
  return std::string(deflated) + std::string(kTail);
}

// Deflates the pieces of one stream.
class Deflater {
 public:
  explicit Deflater(int window_bits, std::string_view dictionary = {}) {
    CHECK_EQ(
        deflateInit2(&zs_, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY),
        Z_OK);
    if (!dictionary.empty()) {
      CHECK_EQ(deflateSetDictionary(&zs_, reinterpret_cast<const Bytef*>(dictionary.data()),
                                    dictionary.size()),
               Z_OK);
    }
  }

  ~Deflater() { deflateEnd(&zs_); }

  // Deflates a piece of the stream, and ends the stream with it if asked to.
  std::string Deflate(std::string_view in, int flush = Z_SYNC_FLUSH) {
    zs_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs_.avail_in = in.size();

    std::string out;
    char block[4096];
    do {
      zs_.next_out = reinterpret_cast<Bytef*>(block);
      zs_.avail_out = sizeof(block);
      deflate(&zs_, flush);
      out.append(block, sizeof(block) - zs_.avail_out);
    } while (zs_.avail_out == 0);
    return out;
  }

 private:
  z_stream zs_ = {};
};

}  // namespace

TEST(StreamInflaterTest, InflatesTheMessagesOfOneStream) {
  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;

  EXPECT_OK_AND_EQ(inflater.Inflate(WithTail(kHello), kNoLimit, kNoLimit, &out), 5U);
  EXPECT_EQ(out, "Hello");

  EXPECT_OK_AND_EQ(inflater.Inflate(WithTail(kHelloAgain), kNoLimit, kNoLimit, &out), 5U);
  EXPECT_EQ(out, "HelloHello");
}

TEST(StreamInflaterTest, APieceCanEndAnywhere) {
  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;

  EXPECT_OK_AND_EQ(inflater.Inflate(kHello.substr(0, 3), kNoLimit, kNoLimit, &out), 2U);
  EXPECT_EQ(out, "He");

  EXPECT_OK_AND_EQ(inflater.Inflate(WithTail(kHello.substr(3)), kNoLimit, kNoLimit, &out), 3U);
  EXPECT_EQ(out, "Hello");

  EXPECT_OK_AND_EQ(inflater.Inflate("", kNoLimit, kNoLimit, &out), 0U);
  EXPECT_EQ(out, "Hello");
}

TEST(StreamInflaterTest, FailsWithoutWhatCameBefore) {
  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;

  EXPECT_NOT_OK(inflater.Inflate(WithTail(kHelloAgain), kNoLimit, kNoLimit, &out));
  EXPECT_NOT_OK(inflater.Inflate(WithTail(kHello), kNoLimit, kNoLimit, &out));

  inflater.Reset();
  out.clear();
  EXPECT_OK_AND_EQ(inflater.Inflate(WithTail(kHello), kNoLimit, kNoLimit, &out), 5U);
  EXPECT_EQ(out, "Hello");
}

TEST(StreamInflaterTest, ResetStartsANewStream) {
  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;

  ASSERT_OK(inflater.Inflate(WithTail(kHello), kNoLimit, kNoLimit, &out));
  inflater.Reset();

  EXPECT_NOT_OK(inflater.Inflate(WithTail(kHelloAgain), kNoLimit, kNoLimit, &out));
}

TEST(StreamInflaterTest, KeepsOnlyWhatThereIsRoomFor) {
  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out = "x";

  EXPECT_OK_AND_EQ(inflater.Inflate(WithTail(kHello), kNoLimit, 2, &out), 5U);
  EXPECT_EQ(out, "xHe");

  // What was dropped is still part of the stream.
  EXPECT_OK_AND_EQ(inflater.Inflate(WithTail(kHelloAgain), kNoLimit, kNoLimit, &out), 5U);
  EXPECT_EQ(out, "xHeHello");

  EXPECT_OK_AND_EQ(inflater.Inflate(WithTail(kHelloAgain), kNoLimit, 0, &out), 5U);
  EXPECT_EQ(out, "xHeHello");
}

TEST(StreamInflaterTest, GoesOnAfterABlockThatIsMarkedAsTheLast) {
  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;

  EXPECT_OK_AND_EQ(inflater.Inflate(WithTail(kHelloInLastBlock), kNoLimit, kNoLimit, &out), 5U);
  EXPECT_EQ(out, "Hello");

  EXPECT_OK_AND_EQ(inflater.Inflate(WithTail(kHelloAgain), kNoLimit, kNoLimit, &out), 5U);
  EXPECT_EQ(out, "HelloHello");
}

TEST(StreamInflaterTest, GoesOnInTheSamePieceAfterABlockThatIsMarkedAsTheLast) {
  // The last block without the byte that begins the empty block of the tail.
  const std::string_view last_block = kHelloInLastBlock.substr(0, kHelloInLastBlock.size() - 1);
  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;

  EXPECT_OK_AND_EQ(
      inflater.Inflate(std::string(last_block) + WithTail(kHelloAgain), kNoLimit, kNoLimit, &out),
      10U);
  EXPECT_EQ(out, "HelloHello");
}

TEST(StreamInflaterTest, InflatesAResultThatIsLargerThanOneBlock) {
  std::string text;
  for (int i = 0; i < 20000; ++i) {
    text += std::to_string(i);
    text += ' ';
  }
  Deflater deflater(-MAX_WBITS);
  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;

  EXPECT_OK_AND_EQ(inflater.Inflate(deflater.Deflate(text), kNoLimit, kNoLimit, &out), text.size());
  EXPECT_EQ(out, text);

  out.clear();
  EXPECT_OK_AND_EQ(inflater.Inflate(deflater.Deflate(text), kNoLimit, 100, &out), text.size());
  EXPECT_EQ(out, text.substr(0, 100));
}

TEST(StreamInflaterTest, FailsIfThePieceInflatesToMoreThanAllowed) {
  const std::string text(100000, 'a');
  Deflater deflater(-MAX_WBITS);
  const std::string deflated = deflater.Deflate(text);
  ASSERT_LT(deflated.size(), 1000U);

  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;
  EXPECT_NOT_OK(inflater.Inflate(deflated, 50000, kNoLimit, &out));
  EXPECT_LE(out.size(), 50000U);
  // The rest of the result does not come with the next piece.
  EXPECT_NOT_OK(inflater.Inflate("", kNoLimit, kNoLimit, &out));

  StreamInflater other(StreamInflater::Format::kRaw);
  out.clear();
  EXPECT_OK_AND_EQ(other.Inflate(deflated, 100000, kNoLimit, &out), 100000U);
  EXPECT_EQ(out, text);
}

TEST(StreamInflaterTest, SaysWhatALastPieceInflatedToAlsoIfItFailed) {
  constexpr size_t kSize = 100000;
  // zlib gives its result in blocks of this size.
  constexpr size_t kBlockSize = 16384;
  Deflater deflater(-MAX_WBITS);
  const std::string deflated = deflater.Deflate(std::string(kSize, 'x'));

  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;
  EXPECT_EQ(inflater.last_size(), 0U);
  EXPECT_OK_AND_EQ(inflater.Inflate(deflated, kNoLimit, /*room=*/0, &out), kSize);
  EXPECT_EQ(inflater.last_size(), kSize);

  inflater.Reset();
  EXPECT_NOT_OK(inflater.Inflate(deflated, kSize / 2, /*room=*/0, &out));
  EXPECT_GT(inflater.last_size(), kSize / 2);
  EXPECT_LE(inflater.last_size(), kSize / 2 + kBlockSize);

  // Nothing is inflated after an error.
  EXPECT_NOT_OK(inflater.Inflate(deflated, kNoLimit, /*room=*/0, &out));
  EXPECT_EQ(inflater.last_size(), 0U);
}

TEST(StreamInflaterTest, FailsOnBytesThatAreNotAStream) {
  StreamInflater inflater(StreamInflater::Format::kRaw);
  std::string out;

  EXPECT_NOT_OK(inflater.Inflate(std::string(16, '\0'), kNoLimit, kNoLimit, &out));
  EXPECT_TRUE(out.empty());
}

TEST(StreamInflaterTest, InflatesAZlibStreamWithADictionary) {
  const std::string dictionary = "content-type accept-encoding";
  Deflater deflater(MAX_WBITS, dictionary);
  const std::string first = deflater.Deflate("accept-encoding: gzip");
  const std::string second = deflater.Deflate("content-type: text/plain");

  StreamInflater inflater(StreamInflater::Format::kZlib, dictionary);
  std::string out;
  EXPECT_OK_AND_EQ(inflater.Inflate(first, kNoLimit, kNoLimit, &out), 21U);
  EXPECT_OK_AND_EQ(inflater.Inflate(second, kNoLimit, kNoLimit, &out), 24U);
  EXPECT_EQ(out, "accept-encoding: gzipcontent-type: text/plain");

  StreamInflater without_dictionary(StreamInflater::Format::kZlib);
  EXPECT_NOT_OK(without_dictionary.Inflate(first, kNoLimit, kNoLimit, &out));

  StreamInflater with_another_dictionary(StreamInflater::Format::kZlib, "accept-language");
  EXPECT_NOT_OK(with_another_dictionary.Inflate(first, kNoLimit, kNoLimit, &out));
}

TEST(StreamInflaterTest, AStreamInTheZlibFormatEnds) {
  Deflater deflater(MAX_WBITS);
  const std::string deflated = deflater.Deflate("Hello", Z_FINISH);

  StreamInflater inflater(StreamInflater::Format::kZlib);
  std::string out;
  EXPECT_OK_AND_EQ(inflater.Inflate(deflated, kNoLimit, kNoLimit, &out), 5U);
  EXPECT_TRUE(inflater.ended());
  // Not even a piece without bytes goes on after the end.
  EXPECT_NOT_OK(inflater.Inflate("", kNoLimit, kNoLimit, &out));
  EXPECT_NOT_OK(inflater.Inflate(deflated, kNoLimit, kNoLimit, &out));

  inflater.Reset();
  EXPECT_FALSE(inflater.ended());
  EXPECT_OK_AND_EQ(inflater.Inflate(deflated, kNoLimit, kNoLimit, &out), 5U);
  EXPECT_EQ(out, "HelloHello");
}

TEST(StreamInflaterTest, BytesAfterTheEndOfAStreamAreAnError) {
  Deflater deflater(MAX_WBITS);
  const std::string deflated = deflater.Deflate("Hello", Z_FINISH);

  StreamInflater inflater(StreamInflater::Format::kZlib);
  std::string out;
  EXPECT_NOT_OK(inflater.Inflate(deflated + "x", kNoLimit, kNoLimit, &out));
  EXPECT_FALSE(inflater.ended());

  inflater.Reset();
  EXPECT_OK_AND_EQ(inflater.Inflate(deflated, kNoLimit, kNoLimit, &out), 5U);
  EXPECT_TRUE(inflater.ended());
}

TEST(StreamInflaterTest, AStreamThatIsFlushedDoesNotEnd) {
  Deflater deflater(MAX_WBITS);
  const std::string deflated = deflater.Deflate("Hello");

  StreamInflater inflater(StreamInflater::Format::kZlib);
  std::string out;
  EXPECT_OK_AND_EQ(inflater.Inflate(deflated, kNoLimit, kNoLimit, &out), 5U);
  EXPECT_FALSE(inflater.ended());
}

TEST(StreamInflaterTest, InflatesAStreamInTheGzipFormat) {
  // To zlib, 16 more than the number of window bits stands for the gzip format.
  Deflater deflater(MAX_WBITS + 16);
  const std::string deflated = deflater.Deflate("Hello", Z_FINISH);

  StreamInflater inflater(StreamInflater::Format::kGzip);
  std::string out;
  EXPECT_OK_AND_EQ(inflater.Inflate(deflated, kNoLimit, kNoLimit, &out), 5U);
  EXPECT_EQ(out, "Hello");
  EXPECT_TRUE(inflater.ended());

  StreamInflater zlib_inflater(StreamInflater::Format::kZlib);
  EXPECT_NOT_OK(zlib_inflater.Inflate(deflated, kNoLimit, kNoLimit, &out));
}

}  // namespace zlib
}  // namespace px
