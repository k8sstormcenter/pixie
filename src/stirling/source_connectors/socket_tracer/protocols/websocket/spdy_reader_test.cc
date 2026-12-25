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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_reader.h"

#include <map>
#include <string>
#include <vector>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_test_utils.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

using ::testing::ElementsAre;
using ::testing::IsEmpty;
using testing::kDataStreamHeaders;
using testing::kErrorStreamHeaders;
using testing::kHeadersThatEndEarly;
using testing::kReplyHeaders;
using testing::kSpdyFlagFin;
using testing::kSpdyFlagUnidirectional;
using ::testing::Pair;
using testing::SpdyControlFrame;
using testing::SpdyDataFrame;
using testing::SpdyPing;
using testing::SpdyRstStream;
using testing::SpdySynReply;
using testing::SpdySynStream;
using testing::SpdyWord;

namespace {

// What a reader found, with a copy of the bytes.
struct Found {
  SpdyEvent::Type type;
  uint32_t stream_id;
  bool fin;
  bool first;
  std::string data;
  size_t lost;
  bool unidirectional;
  bool has_headers;
  std::map<std::string, std::string> headers;
};

}  // namespace

class SpdyReaderTest : public ::testing::Test {
 protected:
  void Read(std::string_view bytes) { reader_.Read(bytes, callback_); }
  void Lose(size_t size) { reader_.Lose(size, callback_); }

  SpdyReader reader_;
  std::vector<Found> found_;
  const SpdyReader::Callback callback_ = [this](const SpdyEvent& event) {
    found_.push_back(Found{event.type, event.stream_id, event.fin, event.first,
                           std::string(event.data), event.lost, event.unidirectional,
                           event.has_headers, event.headers});
  };
};

TEST_F(SpdyReaderTest, StreamIsOpenedWithItsHeaders) {
  Read(SpdySynStream(1, kErrorStreamHeaders));

  ASSERT_EQ(found_.size(), 1U);
  EXPECT_EQ(found_[0].type, SpdyEvent::Type::kOpen);
  EXPECT_EQ(found_[0].stream_id, 1U);
  EXPECT_FALSE(found_[0].fin);
  EXPECT_FALSE(found_[0].unidirectional);
  EXPECT_TRUE(found_[0].has_headers);
  EXPECT_THAT(found_[0].headers,
              ElementsAre(Pair("port", "80"), Pair("requestid", "0"), Pair("streamtype", "error")));
  EXPECT_TRUE(reader_.synced());
}

TEST_F(SpdyReaderTest, HeadersOfAStreamBuildOnTheHeadersBeforeThem) {
  Read(SpdySynStream(1, kErrorStreamHeaders));
  Read(SpdySynStream(3, kDataStreamHeaders));

  ASSERT_EQ(found_.size(), 2U);
  EXPECT_EQ(found_[1].type, SpdyEvent::Type::kOpen);
  EXPECT_EQ(found_[1].stream_id, 3U);
  EXPECT_TRUE(found_[1].has_headers);
  EXPECT_THAT(found_[1].headers,
              ElementsAre(Pair("port", "80"), Pair("requestid", "0"), Pair("streamtype", "data")));
}

TEST_F(SpdyReaderTest, HeadersThatEndEarlyAreNotShownInPart) {
  Read(SpdySynStream(1, kHeadersThatEndEarly));

  ASSERT_EQ(found_.size(), 1U);
  EXPECT_EQ(found_[0].type, SpdyEvent::Type::kOpen);
  EXPECT_EQ(found_[0].stream_id, 1U);
  EXPECT_FALSE(found_[0].has_headers);
  EXPECT_THAT(found_[0].headers, IsEmpty());
  EXPECT_TRUE(reader_.synced());
}

TEST_F(SpdyReaderTest, HeadersThatDoNotFollowTheOnesBeforeThemAreNotRead) {
  Read(SpdySynStream(3, kDataStreamHeaders));

  ASSERT_EQ(found_.size(), 1U);
  EXPECT_EQ(found_[0].type, SpdyEvent::Type::kOpen);
  EXPECT_EQ(found_[0].stream_id, 3U);
  EXPECT_FALSE(found_[0].has_headers);
  EXPECT_THAT(found_[0].headers, IsEmpty());
  EXPECT_TRUE(reader_.synced());
}

TEST_F(SpdyReaderTest, StreamCanBeOpenedForOneSideOnly) {
  Read(SpdySynStream(1, kErrorStreamHeaders, kSpdyFlagUnidirectional | kSpdyFlagFin));

  ASSERT_EQ(found_.size(), 1U);
  EXPECT_TRUE(found_[0].unidirectional);
  EXPECT_TRUE(found_[0].fin);
}

TEST_F(SpdyReaderTest, DataFrameIsPassedOn) {
  Read(SpdyDataFrame(3, "Hello"));

  ASSERT_EQ(found_.size(), 1U);
  EXPECT_EQ(found_[0].type, SpdyEvent::Type::kData);
  EXPECT_EQ(found_[0].stream_id, 3U);
  EXPECT_TRUE(found_[0].first);
  EXPECT_FALSE(found_[0].fin);
  EXPECT_EQ(found_[0].data, "Hello");
  EXPECT_EQ(found_[0].lost, 0U);
}

TEST_F(SpdyReaderTest, PayloadOfADataFrameIsPassedOnAsItArrives) {
  const std::string frame = SpdyDataFrame(3, "HelloWorld", kSpdyFlagFin);
  Read(std::string_view(frame).substr(0, 11));
  Read(std::string_view(frame).substr(11));

  ASSERT_EQ(found_.size(), 2U);
  EXPECT_EQ(found_[0].data, "Hel");
  EXPECT_TRUE(found_[0].first);
  // The frame is the last one of its side, which shows when the frame ends.
  EXPECT_FALSE(found_[0].fin);
  EXPECT_EQ(found_[1].data, "loWorld");
  EXPECT_FALSE(found_[1].first);
  EXPECT_TRUE(found_[1].fin);
}

TEST_F(SpdyReaderTest, FramesCanComeInPiecesOfAnySize) {
  const std::string frames =
      SpdySynStream(1, kErrorStreamHeaders) + SpdyDataFrame(1, "Hello", kSpdyFlagFin) + SpdyPing(1);
  for (size_t i = 0; i < frames.size(); ++i) {
    Read(std::string_view(frames).substr(i, 1));
  }

  ASSERT_EQ(found_.size(), 6U);
  EXPECT_EQ(found_[0].type, SpdyEvent::Type::kOpen);
  EXPECT_TRUE(found_[0].has_headers);
  std::string data;
  for (size_t i = 1; i < found_.size(); ++i) {
    EXPECT_EQ(found_[i].type, SpdyEvent::Type::kData);
    EXPECT_EQ(found_[i].first, i == 1);
    EXPECT_EQ(found_[i].fin, i == 5);
    data += found_[i].data;
  }
  EXPECT_EQ(data, "Hello");
  EXPECT_TRUE(reader_.synced());
}

TEST_F(SpdyReaderTest, SeveralFramesCanComeInOnePiece) {
  Read(SpdyDataFrame(1, "a") + SpdyPing(1) + SpdyDataFrame(3, "b"));

  ASSERT_EQ(found_.size(), 2U);
  EXPECT_EQ(found_[0].stream_id, 1U);
  EXPECT_EQ(found_[0].data, "a");
  EXPECT_EQ(found_[1].stream_id, 3U);
  EXPECT_EQ(found_[1].data, "b");
}

TEST_F(SpdyReaderTest, DataFrameWithoutBytesCanEndAStream) {
  Read(SpdyDataFrame(3, "", kSpdyFlagFin));

  ASSERT_EQ(found_.size(), 1U);
  EXPECT_EQ(found_[0].type, SpdyEvent::Type::kData);
  EXPECT_TRUE(found_[0].first);
  EXPECT_TRUE(found_[0].fin);
  EXPECT_EQ(found_[0].data, "");
}

TEST_F(SpdyReaderTest, ReplyIsNotPassedOn) {
  Read(SpdySynReply(1, kReplyHeaders));

  EXPECT_THAT(found_, IsEmpty());
  EXPECT_TRUE(reader_.synced());
}

TEST_F(SpdyReaderTest, ReplyCanEndAStream) {
  Read(SpdySynReply(1, kReplyHeaders, kSpdyFlagFin));

  ASSERT_EQ(found_.size(), 1U);
  EXPECT_EQ(found_[0].type, SpdyEvent::Type::kData);
  EXPECT_EQ(found_[0].stream_id, 1U);
  EXPECT_TRUE(found_[0].fin);
  EXPECT_EQ(found_[0].data, "");
}

TEST_F(SpdyReaderTest, ResetEndsAStream) {
  Read(SpdyRstStream(3));

  ASSERT_EQ(found_.size(), 1U);
  EXPECT_EQ(found_[0].type, SpdyEvent::Type::kReset);
  EXPECT_EQ(found_[0].stream_id, 3U);
}

TEST_F(SpdyReaderTest, LostBytesOfADataFrameArePassedOver) {
  const std::string frame = SpdyDataFrame(3, "HelloWorld");
  Read(std::string_view(frame).substr(0, 10));
  Lose(3);
  Read(std::string_view(frame).substr(13));
  Read(SpdyDataFrame(3, "!"));

  ASSERT_EQ(found_.size(), 4U);
  EXPECT_EQ(found_[0].data, "He");
  EXPECT_EQ(found_[0].lost, 0U);
  EXPECT_EQ(found_[1].data, "");
  EXPECT_EQ(found_[1].lost, 3U);
  EXPECT_FALSE(found_[1].first);
  EXPECT_EQ(found_[2].data, "World");
  EXPECT_EQ(found_[3].data, "!");
  EXPECT_TRUE(found_[3].first);
  EXPECT_TRUE(reader_.synced());
}

TEST_F(SpdyReaderTest, LostBytesUpToTheEndOfADataFrameArePassedOver) {
  const std::string frame = SpdyDataFrame(3, "HelloWorld", kSpdyFlagFin);
  Read(std::string_view(frame).substr(0, 10));
  Lose(8);
  Read(SpdyDataFrame(5, "next"));

  ASSERT_EQ(found_.size(), 3U);
  EXPECT_EQ(found_[1].lost, 8U);
  EXPECT_TRUE(found_[1].fin);
  EXPECT_EQ(found_[2].stream_id, 5U);
  EXPECT_EQ(found_[2].data, "next");
}

TEST_F(SpdyReaderTest, LostBytesBetweenFramesLoseTheFrames) {
  Read(SpdyDataFrame(3, "a"));
  Lose(10);
  EXPECT_FALSE(reader_.synced());

  // There is no telling whether these bytes begin with a frame.
  Read(SpdyDataFrame(3, "b"));
  EXPECT_FALSE(reader_.synced());
  ASSERT_EQ(found_.size(), 1U);

  Read(SpdyPing(1) + SpdyDataFrame(3, "c"));
  EXPECT_TRUE(reader_.synced());
  ASSERT_EQ(found_.size(), 2U);
  EXPECT_EQ(found_[1].data, "c");
}

TEST_F(SpdyReaderTest, TellsHowOftenFramesThatItFollowedWereLost) {
  EXPECT_EQ(reader_.losses(), 0U);
  Lose(10);
  EXPECT_EQ(reader_.losses(), 1U);
  // Without a frame in between, no more frames are lost.
  Lose(10);
  reader_.LoseTrack();
  Read(SpdyDataFrame(3, "a"));
  EXPECT_EQ(reader_.losses(), 1U);

  // A frame, and bytes that are not one: the reader follows the frames and loses them again.
  const std::string unknown = SpdyControlFrame(/*type=*/5, /*flags=*/0, SpdyWord(1));
  Read(SpdyPing(1) + unknown);
  EXPECT_FALSE(reader_.synced());
  EXPECT_EQ(reader_.losses(), 2U);

  // The reader does not go on with bytes that turn out not to be a frame.
  Read(unknown);
  Read(std::string_view(unknown).substr(0, 4));
  EXPECT_TRUE(reader_.synced());
  Read(std::string_view(unknown).substr(4));
  EXPECT_FALSE(reader_.synced());
  EXPECT_EQ(reader_.losses(), 2U);
}

TEST_F(SpdyReaderTest, LongDataFrameIsNotReadOnceFramesWereLost) {
  constexpr uint32_t kMaxSizeAfterLoss = 1024 * 1024;
  const std::string longest = SpdyWord(3) + SpdyWord(kMaxSizeAfterLoss);
  const std::string too_long = SpdyWord(3) + SpdyWord(kMaxSizeAfterLoss + 1);

  Read(too_long);
  Lose(kMaxSizeAfterLoss + 1);
  EXPECT_TRUE(reader_.synced());
  EXPECT_EQ(reader_.losses(), 0U);

  reader_.LoseTrack();
  Read(SpdyPing(1) + longest);
  Lose(kMaxSizeAfterLoss);
  EXPECT_TRUE(reader_.synced());
  EXPECT_EQ(reader_.losses(), 1U);
  found_.clear();
  Read(too_long);
  EXPECT_FALSE(reader_.synced());
  EXPECT_EQ(reader_.losses(), 2U);
  EXPECT_TRUE(found_.empty());
}

TEST_F(SpdyReaderTest, MoreLostBytesThanAFrameHasLeftLoseTheFrames) {
  const std::string frame = SpdyDataFrame(3, "HelloWorld");
  Read(std::string_view(frame).substr(0, 10));
  Lose(9);

  EXPECT_FALSE(reader_.synced());
}

TEST_F(SpdyReaderTest, LostBytesAfterAPartOfAHeaderLoseTheFrames) {
  const std::string frame = SpdyDataFrame(3, "HelloWorld");
  Read(std::string_view(frame).substr(0, 4));
  Lose(4);

  EXPECT_FALSE(reader_.synced());
}

TEST_F(SpdyReaderTest, FirstFrameAfterLostFramesHasALengthThatItsTypeAllows) {
  struct Case {
    uint16_t type;
    size_t size;
    bool is_frame;
  };
  constexpr size_t kMaxSize = 64 * 1024;
  const Case cases[] = {
      // SYN_STREAM, SYN_REPLY and HEADERS.
      {1, 9, false},
      {1, 10, true},
      {1, kMaxSize, true},
      {1, kMaxSize + 1, false},
      {2, 3, false},
      {2, 4, true},
      {2, kMaxSize + 1, false},
      {8, 4, true},
      {8, kMaxSize + 1, false},
      // RST_STREAM.
      {3, 7, false},
      {3, 8, true},
      {3, 9, false},
      // SETTINGS: a number, and an id and a value for each setting.
      {4, 4, true},
      {4, 8, false},
      {4, 12, true},
      {4, 4 + 8 * 8191, true},
      {4, 4 + 8 * 8192, false},
      // PING.
      {6, 3, false},
      {6, 4, true},
      {6, 8, false},
      // GOAWAY and WINDOW_UPDATE.
      {7, 4, false},
      {7, 8, true},
      {7, 12, false},
      {9, 4, false},
      {9, 8, true},
      {9, 12, false},
      // There are no frames of these types.
      {0, 8, false},
      {5, 8, false},
      {10, 8, false},
  };
  for (const Case& c : cases) {
    const std::string frame = SpdyControlFrame(c.type, 0, std::string(c.size, '\0'));
    // The header can come in pieces.
    for (const size_t cut : {size_t{2}, size_t{4}, size_t{8}}) {
      SpdyReader reader;
      reader.LoseTrack();
      reader.Read(std::string_view(frame).substr(0, cut), [](const SpdyEvent&) {});
      reader.Read(std::string_view(frame).substr(cut), [](const SpdyEvent&) {});
      EXPECT_EQ(reader.synced(), c.is_frame)
          << "type " << c.type << ", " << c.size << " bytes, cut at " << cut;
    }
  }
}

TEST_F(SpdyReaderTest, LengthOfALaterFrameIsNotAskedForMoreThanItsTypeNeeds) {
  reader_.LoseTrack();
  constexpr uint16_t kRstStream = 3;
  Read(SpdyPing(1) + SpdyControlFrame(kRstStream, 0, std::string(12, '\0')) +
       SpdyDataFrame(3, "a"));

  EXPECT_TRUE(reader_.synced());
  ASSERT_EQ(found_.size(), 2U);
  EXPECT_EQ(found_[1].data, "a");
}

TEST_F(SpdyReaderTest, BytesThatAreNoFrameAfterALossDoNotHideTheNextOne) {
  reader_.LoseTrack();
  // The payload of a data frame that begins like a control frame.
  Read(std::string("\x80\x03\x00\x06\x00\x00\x10\x00", 8));
  EXPECT_FALSE(reader_.synced());

  Read(SpdyPing(1) + SpdyDataFrame(3, "a"));
  EXPECT_TRUE(reader_.synced());
  ASSERT_EQ(found_.size(), 1U);
  EXPECT_EQ(found_[0].data, "a");
}

TEST_F(SpdyReaderTest, HeadersAfterLostFramesAreNotRead) {
  Read(SpdySynStream(1, kErrorStreamHeaders));
  reader_.LoseTrack();
  Read(SpdySynStream(3, kDataStreamHeaders));

  ASSERT_EQ(found_.size(), 2U);
  EXPECT_TRUE(reader_.synced());
  EXPECT_EQ(found_[1].type, SpdyEvent::Type::kOpen);
  EXPECT_EQ(found_[1].stream_id, 3U);
  EXPECT_FALSE(found_[1].has_headers);
}

TEST_F(SpdyReaderTest, HeadersAfterHeadersWithLostBytesAreNotRead) {
  const std::string first = SpdySynStream(1, kErrorStreamHeaders);
  Read(std::string_view(first).substr(0, 20));
  Lose(first.size() - 20);
  Read(SpdySynStream(3, kDataStreamHeaders));

  // The frame with the lost bytes is not passed on.
  ASSERT_EQ(found_.size(), 1U);
  EXPECT_TRUE(reader_.synced());
  EXPECT_EQ(found_[0].stream_id, 3U);
  EXPECT_FALSE(found_[0].has_headers);
}

TEST_F(SpdyReaderTest, LongControlFrameIsPassedOver) {
  const uint16_t settings = 4;
  Read(SpdyControlFrame(settings, 0, std::string(70000, 'x')) + SpdyDataFrame(3, "a"));
  Read(SpdySynStream(1, kErrorStreamHeaders));

  ASSERT_EQ(found_.size(), 2U);
  EXPECT_EQ(found_[0].data, "a");
  // The frame held no headers.
  EXPECT_TRUE(found_[1].has_headers);
}

TEST_F(SpdyReaderTest, FrameOfAnotherVersionLosesTheFrames) {
  const std::string frame("\x80\x02\x00\x06\x00\x00\x00\x04\x00\x00\x00\x01", 12);
  Read(frame);

  EXPECT_FALSE(reader_.synced());
  EXPECT_THAT(found_, IsEmpty());
}

TEST_F(SpdyReaderTest, FrameOfAnUnknownTypeLosesTheFrames) {
  const uint16_t unknown = 12;
  Read(SpdyControlFrame(unknown, 0, std::string(4, 'x')));

  EXPECT_FALSE(reader_.synced());
}

TEST_F(SpdyReaderTest, FrameThatIsTooShortForItsTypeLosesTheFrames) {
  const uint16_t rst_stream = 3;
  Read(SpdyControlFrame(rst_stream, 0, std::string(4, 'x')));

  EXPECT_FALSE(reader_.synced());
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
