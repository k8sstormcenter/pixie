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
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/escaping.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_reader.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/spdy_writer.h"

// Gives a SpdyReader the frames of a writer that was written from the draft of SPDY/3.1 alone,
// and compares what the reader finds to what was written: for the frames whole, in every two and
// three pieces, with bytes lost at every place, and for frames that no well-behaved peer sends.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr uint32_t kCancel = 5;
// The limits of the reader: the longest control frame that it keeps, and the largest size that
// the headers of a frame may inflate to.
constexpr size_t kMaxControlFrameSize = 64 * 1024;
constexpr size_t kMaxHeadersSize = 64 * 1024;

spdy::HeaderList ErrorStream() {
  return {{"streamtype", "error"}, {"port", "8080"}, {"requestid", "0"}};
}

spdy::HeaderList DataStream() {
  return {{"streamtype", "data"}, {"port", "8080"}, {"requestid", "0"}};
}

std::map<std::string, std::string> AsMap(const spdy::HeaderList& headers) {
  std::map<std::string, std::string> map;
  for (const auto& [name, value] : headers) {
    map[name] = value;
  }
  return map;
}

std::string Shown(std::string_view bytes) {
  constexpr size_t kMaxWrittenSize = 64;
  if (bytes.size() <= kMaxWrittenSize) {
    return absl::StrCat("\"", absl::CHexEscape(bytes), "\"");
  }
  // FNV-1a, 64 bits.
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (const char byte : bytes) {
    hash ^= static_cast<uint8_t>(byte);
    hash *= 0x100000001b3ULL;
  }
  return absl::StrCat(bytes.size(), " bytes, hash ", absl::Hex(hash));
}

// What a reader found: a stream that was opened, a data frame or a part of one, the word that a
// side sends no more on a stream, or a reset.
struct Entry {
  SpdyEvent::Type type = SpdyEvent::Type::kData;
  uint32_t stream_id = 0;
  bool fin = false;
  bool unidirectional = false;
  bool has_headers = false;
  std::map<std::string, std::string> headers;
  // Whether a data frame begins with the entry, the bytes of the frame that arrived, and the
  // number of its bytes that were lost.
  bool frame = false;
  std::string data;
  size_t lost = 0;
};

std::string Line(const Entry& entry) {
  switch (entry.type) {
    case SpdyEvent::Type::kOpen: {
      std::string headers = "?";
      if (entry.has_headers) {
        headers = "{";
        for (const auto& [name, value] : entry.headers) {
          absl::StrAppend(&headers, Shown(name), ": ", Shown(value), ", ");
        }
        headers.push_back('}');
      }
      return absl::Substitute("open id=$0 fin=$1 unidirectional=$2 headers=$3", entry.stream_id,
                              entry.fin, entry.unidirectional, headers);
    }
    case SpdyEvent::Type::kData:
      return absl::Substitute("data id=$0 frame=$1 fin=$2 lost=$3 bytes=$4", entry.stream_id,
                              entry.frame, entry.fin, entry.lost, Shown(entry.data));
    case SpdyEvent::Type::kReset:
      return absl::Substitute("reset id=$0", entry.stream_id);
  }
  return "";
}

Entry OpenEntry(uint32_t id, const spdy::HeaderList& headers, uint8_t flags, bool readable = true) {
  Entry entry;
  entry.type = SpdyEvent::Type::kOpen;
  entry.stream_id = id;
  entry.fin = flags & spdy::kFlagFin;
  entry.unidirectional = flags & spdy::kFlagUnidirectional;
  entry.has_headers = readable;
  if (readable) {
    entry.headers = AsMap(headers);
  }
  return entry;
}

Entry DataEntry(uint32_t id, bool frame, std::string_view data, size_t lost, bool fin) {
  Entry entry;
  entry.type = SpdyEvent::Type::kData;
  entry.stream_id = id;
  entry.frame = frame;
  entry.data = std::string(data);
  entry.lost = lost;
  entry.fin = fin;
  return entry;
}

Entry FinEntry(uint32_t id) { return DataEntry(id, false, {}, 0, true); }

Entry ResetEntry(uint32_t id) {
  Entry entry;
  entry.type = SpdyEvent::Type::kReset;
  entry.stream_id = id;
  return entry;
}

// Keeps what a reader finds. The parts of a data frame become one entry, unless every event is
// asked for, so that what is kept does not depend on the pieces in which the bytes arrive.
class Collector {
 public:
  enum class Keep { kFrames, kEvents };

  explicit Collector(Keep keep = Keep::kFrames) : keep_(keep) {}

  SpdyReader::Callback callback() {
    return [this](const SpdyEvent& event) { Take(event); };
  }

  const std::vector<Entry>& entries() const { return entries_; }

  std::vector<std::string> Lines() const {
    std::vector<std::string> lines;
    for (const Entry& entry : entries_) {
      lines.push_back(Line(entry));
    }
    return lines;
  }

 private:
  void Take(const SpdyEvent& event) {
    const bool more_of_a_frame =
        event.type == SpdyEvent::Type::kData && !event.first && event.data.size() + event.lost > 0;
    if (keep_ == Keep::kFrames && more_of_a_frame && !entries_.empty()) {
      Entry& last = entries_.back();
      if (last.type == SpdyEvent::Type::kData && last.frame && !last.fin &&
          last.stream_id == event.stream_id) {
        last.data.append(event.data);
        last.lost += event.lost;
        last.fin = event.fin;
        return;
      }
    }
    Entry entry;
    entry.type = event.type;
    entry.stream_id = event.stream_id;
    entry.fin = event.fin;
    entry.unidirectional = event.unidirectional;
    entry.has_headers = event.has_headers;
    entry.headers = event.headers;
    entry.frame = event.first;
    entry.data = std::string(event.data);
    entry.lost = event.lost;
    entries_.push_back(std::move(entry));
  }

  const Keep keep_;
  std::vector<Entry> entries_;
};

// The frames that one side writes, and what a reader is expected to find in them.
class Script {
 public:
  const std::string& bytes() const { return bytes_; }
  const std::vector<std::string>& expected() const { return expected_; }
  // Where the frames end among the bytes.
  const std::vector<size_t>& ends() const { return ends_; }
  spdy::Writer* writer() { return &writer_; }

  // From now on, the reader is not expected to be able to read headers.
  void LoseHeaders() { readable_ = false; }

  void Open(uint32_t id, const spdy::HeaderList& headers, uint8_t flags = 0) {
    Append(writer_.SynStream(id, headers, flags));
    Expect(OpenEntry(id, headers, flags, readable_));
  }

  void Reply(uint32_t id, const spdy::HeaderList& headers, uint8_t flags = 0) {
    Append(writer_.SynReply(id, headers, flags));
    if (flags & spdy::kFlagFin) {
      Expect(FinEntry(id));
    }
  }

  void Headers(uint32_t id, const spdy::HeaderList& headers, uint8_t flags = 0) {
    Append(writer_.Headers(id, headers, flags));
    if (flags & spdy::kFlagFin) {
      Expect(FinEntry(id));
    }
  }

  void Data(uint32_t id, std::string_view data, bool fin = false) {
    Append(spdy::DataFrame(id, data, fin ? spdy::kFlagFin : 0));
    Expect(DataEntry(id, true, data, 0, fin));
  }

  void Reset(uint32_t id) {
    Append(spdy::RstStreamFrame(id, kCancel));
    Expect(ResetEntry(id));
  }

  // A frame in which a reader finds nothing for its caller.
  void Other(std::string_view frame) { Append(frame); }

  // Any frame, and what a reader finds in it.
  void Frame(std::string_view frame, const std::vector<Entry>& found) {
    Append(frame);
    for (const Entry& entry : found) {
      Expect(entry);
    }
  }

 private:
  void Append(std::string_view frame) {
    bytes_.append(frame);
    ends_.push_back(bytes_.size());
  }

  void Expect(const Entry& entry) { expected_.push_back(Line(entry)); }

  spdy::Writer writer_;
  bool readable_ = true;
  std::string bytes_;
  std::vector<size_t> ends_;
  std::vector<std::string> expected_;
};

// Gives a new reader the bytes in the pieces that begin at the given positions, and returns what
// it finds.
std::vector<std::string> Read(std::string_view bytes, const std::vector<size_t>& cuts = {}) {
  SpdyReader reader;
  Collector collector;
  size_t begin = 0;
  for (const size_t cut : cuts) {
    reader.Read(bytes.substr(begin, cut - begin), collector.callback());
    begin = cut;
  }
  reader.Read(bytes.substr(begin), collector.callback());
  EXPECT_TRUE(reader.synced());
  return collector.Lines();
}

std::vector<std::string> ReadAtRandom(std::string_view bytes, size_t max_size, Rng* rng) {
  std::vector<size_t> cuts;
  for (size_t pos = rng->Between(1, max_size); pos < bytes.size();
       pos += rng->Between(1, max_size)) {
    cuts.push_back(pos);
  }
  return Read(bytes, cuts);
}

//-----------------------------------------------------------------------------
// The dictionary
//-----------------------------------------------------------------------------

// The writer deflates the headers with the dictionary of the tracer. These are facts about the
// dictionary of the draft that do not come from there.
TEST(SpdyDictionaryTest, IsTheOneOfTheDraft) {
  constexpr size_t kDictionarySize = 1423;
  constexpr uint32_t kDictionaryId = 0xe3c6a7c2;

  const std::string_view dictionary = spdy::Dictionary();
  EXPECT_EQ(dictionary.size(), kDictionarySize);
  // The id of a dictionary is its Adler-32 checksum (RFC 1950, section 2.2).
  const uLong id = adler32(adler32(0L, Z_NULL, 0),
                           reinterpret_cast<const Bytef*>(dictionary.data()), dictionary.size());
  EXPECT_EQ(id, kDictionaryId);

  // A stream that was deflated with a dictionary says so in its second byte, and gives the id of
  // the dictionary in the four bytes after it, most significant byte first.
  spdy::HeaderDeflater deflater;
  const std::string plain = spdy::HeaderBlock(DataStream());
  const std::string block = deflater.Deflate(plain);
  constexpr uint8_t kPresetDictionary = 0x20;
  ASSERT_GE(block.size(), 6U);
  EXPECT_TRUE(static_cast<uint8_t>(block[1]) & kPresetDictionary);
  EXPECT_EQ(block.substr(2, 4), std::string("\xe3\xc6\xa7\xc2", 4));

  // zlib asks for that dictionary, and inflates the headers with it.
  z_stream zs = {};
  ASSERT_EQ(inflateInit(&zs), Z_OK);
  std::string inflated(plain.size() + 64, '\0');
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(block.data()));
  zs.avail_in = block.size();
  zs.next_out = reinterpret_cast<Bytef*>(&inflated[0]);
  zs.avail_out = inflated.size();
  ASSERT_EQ(inflate(&zs, Z_SYNC_FLUSH), Z_NEED_DICT);
  EXPECT_EQ(zs.adler, kDictionaryId);
  ASSERT_EQ(inflateSetDictionary(&zs, reinterpret_cast<const Bytef*>(dictionary.data()),
                                 dictionary.size()),
            Z_OK);
  EXPECT_EQ(inflate(&zs, Z_SYNC_FLUSH), Z_OK);
  inflated.resize(inflated.size() - zs.avail_out);
  EXPECT_EQ(inflated, plain);
  inflateEnd(&zs);
}

//-----------------------------------------------------------------------------
// Every kind of frame, in every two and three pieces
//-----------------------------------------------------------------------------

struct Case {
  std::string name;
  std::string bytes;
  std::vector<std::string> expected;
};

// A case of the frames that the given function writes, and a data frame after them that shows
// whether the reader is where the next frame begins.
Case MakeCase(std::string name, const std::function<void(Script*)>& write) {
  Script script;
  write(&script);
  script.Data(999, "end", true);

  Case c;
  c.name = std::move(name);
  c.bytes = script.bytes();
  c.expected = script.expected();
  return c;
}

std::vector<Case> MakeCases() {
  constexpr uint8_t kFin = spdy::kFlagFin;
  constexpr uint8_t kUnidirectional = spdy::kFlagUnidirectional;
  const std::string hundred_bytes = Rng(100).Bytes(100);

  std::vector<Case> cases;
  cases.push_back(MakeCase("syn_stream", [](Script* s) { s->Open(1, DataStream()); }));
  cases.push_back(MakeCase("syn_stream_fin", [](Script* s) { s->Open(1, DataStream(), kFin); }));
  cases.push_back(MakeCase("syn_stream_unidirectional",
                           [](Script* s) { s->Open(2, ErrorStream(), kUnidirectional); }));
  cases.push_back(MakeCase("syn_stream_fin_unidirectional",
                           [](Script* s) { s->Open(2, ErrorStream(), kFin | kUnidirectional); }));
  cases.push_back(MakeCase("syn_stream_without_headers", [](Script* s) { s->Open(1, {}); }));
  cases.push_back(
      MakeCase("syn_stream_highest_id", [](Script* s) { s->Open(0x7fffffff, DataStream()); }));
  cases.push_back(MakeCase("syn_reply", [](Script* s) { s->Reply(1, {{":status", "200"}}); }));
  cases.push_back(MakeCase("syn_reply_fin", [](Script* s) {
    s->Reply(1, {{":status", "200"}}, kFin);
  }));
  cases.push_back(MakeCase("headers", [](Script* s) { s->Headers(1, {{"trailer", "1"}}); }));
  cases.push_back(MakeCase("headers_fin", [](Script* s) {
    s->Headers(1, {{"trailer", "1"}}, kFin);
  }));
  cases.push_back(MakeCase("rst_stream", [](Script* s) { s->Reset(1); }));
  cases.push_back(MakeCase("settings_empty", [](Script* s) { s->Other(spdy::SettingsFrame({})); }));
  cases.push_back(MakeCase("settings", [](Script* s) {
    s->Other(spdy::SettingsFrame({{4, 100}, {7, 65536}}));
  }));
  cases.push_back(MakeCase("ping", [](Script* s) { s->Other(spdy::PingFrame(1)); }));
  cases.push_back(MakeCase("goaway", [](Script* s) { s->Other(spdy::GoAwayFrame(7, 0)); }));
  cases.push_back(
      MakeCase("window_update", [](Script* s) { s->Other(spdy::WindowUpdateFrame(1, 65536)); }));
  cases.push_back(MakeCase("data_empty", [](Script* s) { s->Data(1, ""); }));
  cases.push_back(MakeCase("data_empty_fin", [](Script* s) { s->Data(1, "", true); }));
  cases.push_back(MakeCase("data_one_byte", [](Script* s) { s->Data(1, "a"); }));
  cases.push_back(MakeCase("data_one_byte_fin", [](Script* s) { s->Data(1, "a", true); }));
  cases.push_back(MakeCase("data", [&](Script* s) { s->Data(3, hundred_bytes); }));
  cases.push_back(MakeCase("data_that_looks_like_a_control_frame",
                           [](Script* s) { s->Data(3, spdy::PingFrame(1) + spdy::PingFrame(2)); }));
  cases.push_back(MakeCase("frames_of_every_kind", [](Script* s) {
    s->Other(spdy::SettingsFrame({{4, 100}}));
    s->Open(1, ErrorStream());
    s->Open(3, DataStream());
    s->Data(3, "GET / HTTP/1.1\r\n\r\n");
    s->Other(spdy::PingFrame(1));
    s->Headers(3, {{"trailer", "1"}});
    s->Data(3, "", true);
    s->Other(spdy::WindowUpdateFrame(1, 1024));
    s->Reply(2, {{":status", "200"}}, kFin);
    s->Reset(1);
    s->Other(spdy::GoAwayFrame(3, 0));
  }));
  return cases;
}

const std::vector<Case>& Cases() {
  static const auto* cases = new std::vector<Case>(MakeCases());
  return *cases;
}

class SpdyReaderFramesTest : public ::testing::TestWithParam<size_t> {
 protected:
  SpdyReaderFramesTest() : case_(Cases()[GetParam()]) {}

  const Case& case_;
};

TEST_P(SpdyReaderFramesTest, InOnePiece) { EXPECT_EQ(Read(case_.bytes), case_.expected); }

TEST_P(SpdyReaderFramesTest, InEveryTwoPieces) {
  for (size_t cut = 1; cut < case_.bytes.size(); ++cut) {
    ASSERT_EQ(Read(case_.bytes, {cut}), case_.expected) << "cut at " << cut;
  }
}

TEST_P(SpdyReaderFramesTest, InEveryThreePieces) {
  for (size_t first = 1; first < case_.bytes.size(); ++first) {
    for (size_t second = first + 1; second < case_.bytes.size(); ++second) {
      ASSERT_EQ(Read(case_.bytes, {first, second}), case_.expected)
          << "cut at " << first << " and at " << second;
    }
  }
}

TEST_P(SpdyReaderFramesTest, InPiecesOfEverySize) {
  for (size_t size = 1; size <= case_.bytes.size(); ++size) {
    std::vector<size_t> cuts;
    for (size_t pos = size; pos < case_.bytes.size(); pos += size) {
      cuts.push_back(pos);
    }
    ASSERT_EQ(Read(case_.bytes, cuts), case_.expected) << "pieces of " << size;
  }
}

INSTANTIATE_TEST_SUITE_P(Frames, SpdyReaderFramesTest, ::testing::Range(size_t{0}, Cases().size()),
                         [](const ::testing::TestParamInfo<size_t>& info) {
                           return Cases()[info.param].name;
                         });

//-----------------------------------------------------------------------------
// Bytes that were lost, and their number is known
//-----------------------------------------------------------------------------

// The frames that show, after a loss, whether the reader is in step, and whether it can still
// read headers.
std::string NextFrames(spdy::Writer* writer) {
  return writer->SynStream(9, DataStream()) + spdy::DataFrame(9, "next", spdy::kFlagFin);
}

std::vector<std::string> NextLines(bool headers_readable) {
  return {Line(OpenEntry(9, DataStream(), 0, headers_readable)),
          Line(DataEntry(9, true, "next", 0, true))};
}

void Append(const std::vector<std::string>& more, std::vector<std::string>* lines) {
  lines->insert(lines->end(), more.begin(), more.end());
}

constexpr std::string_view kData = "0123456789abcdefghijklmn";

// Lost bytes that are all inside one data frame are counted for the frame, and the reader goes
// on behind them.
TEST(SpdyReaderLossTest, EveryLossInsideADataFrame) {
  for (const bool fin : {false, true}) {
    for (size_t pos = 0; pos < kData.size(); ++pos) {
      for (size_t size = 1; pos + size <= kData.size(); ++size) {
        spdy::Writer writer;
        const std::string frame = spdy::DataFrame(7, kData, fin ? spdy::kFlagFin : 0);
        const size_t held = spdy::kFrameHeaderSize + pos;

        SpdyReader reader;
        Collector collector(Collector::Keep::kEvents);
        reader.Read(frame.substr(0, held), collector.callback());
        reader.Lose(size, collector.callback());
        reader.Read(frame.substr(held + size), collector.callback());
        reader.Read(NextFrames(&writer), collector.callback());

        const bool ends = pos + size == kData.size();
        std::vector<std::string> expected;
        if (pos > 0) {
          expected.push_back(Line(DataEntry(7, true, kData.substr(0, pos), 0, false)));
        }
        expected.push_back(Line(DataEntry(7, pos == 0, {}, size, fin && ends)));
        if (!ends) {
          expected.push_back(Line(DataEntry(7, false, kData.substr(pos + size), 0, fin)));
        }
        Append(NextLines(true), &expected);
        ASSERT_TRUE(reader.synced()) << size << " bytes lost at " << pos << ", fin " << fin;
        ASSERT_EQ(collector.Lines(), expected)
            << size << " bytes lost at " << pos << ", fin " << fin;
      }
    }
  }
}

// Lost bytes that reach beyond the frame held a frame header: the reader cannot tell where the
// next frame begins, until bytes arrive that begin with a control frame.
TEST(SpdyReaderLossTest, EveryLossAcrossTheEndOfADataFrame) {
  for (size_t pos = 0; pos <= kData.size(); ++pos) {
    for (const size_t beyond : {1, 7, 8, 9, 1000}) {
      spdy::Writer writer;
      const std::string frame = spdy::DataFrame(7, kData, spdy::kFlagFin);

      SpdyReader reader;
      Collector collector(Collector::Keep::kEvents);
      reader.Read(frame.substr(0, spdy::kFrameHeaderSize + pos), collector.callback());
      reader.Lose(kData.size() - pos + beyond, collector.callback());
      ASSERT_FALSE(reader.synced()) << "lost from " << pos << " to " << beyond << " beyond";

      // Bytes that do not begin with a control frame are not read.
      reader.Read(spdy::DataFrame(7, "not read", spdy::kFlagFin), collector.callback());
      ASSERT_FALSE(reader.synced());
      reader.Read(spdy::PingFrame(1) + NextFrames(&writer), collector.callback());
      ASSERT_TRUE(reader.synced());

      std::vector<std::string> expected;
      if (pos > 0) {
        // The frame can have ended before the loss.
        const bool fin = pos == kData.size();
        expected.push_back(Line(DataEntry(7, true, kData.substr(0, pos), 0, fin)));
      }
      // The lost bytes can have held headers.
      Append(NextLines(false), &expected);
      ASSERT_EQ(collector.Lines(), expected)
          << "lost from " << pos << " to " << beyond << " beyond";
    }
  }
}

// Behind lost bytes that held a part of a frame header, or that began where a frame begins,
// there is no telling where the next frame begins.
TEST(SpdyReaderLossTest, EveryLossInsideAFrameHeader) {
  const std::string frames[] = {spdy::DataFrame(7, kData), spdy::PingFrame(1),
                                spdy::RstStreamFrame(7, kCancel)};
  for (const std::string& frame : frames) {
    for (size_t held = 0; held < spdy::kFrameHeaderSize; ++held) {
      for (const size_t size : {1, 2, 7, 8, 9, 1000}) {
        spdy::Writer writer;
        SpdyReader reader;
        Collector collector;
        reader.Read(frame.substr(0, held), collector.callback());
        reader.Lose(size, collector.callback());
        ASSERT_FALSE(reader.synced()) << size << " bytes lost after " << held;
        reader.Read(frame.substr(std::min(frame.size(), held + size)), collector.callback());
        reader.Read(spdy::PingFrame(1) + NextFrames(&writer), collector.callback());
        ASSERT_EQ(collector.Lines(), NextLines(false)) << size << " bytes lost after " << held;
      }
    }
  }
}

// No bytes that were lost are no loss, wherever the reader is.
TEST(SpdyReaderLossTest, ALossOfNoBytes) {
  Script script;
  script.Open(1, DataStream());
  script.Data(1, kData, true);
  script.Reset(1);
  const std::string& bytes = script.bytes();
  for (size_t pos = 0; pos <= bytes.size(); ++pos) {
    SpdyReader reader;
    Collector collector;
    reader.Read(bytes.substr(0, pos), collector.callback());
    reader.Lose(0, collector.callback());
    reader.Read(bytes.substr(pos), collector.callback());
    ASSERT_TRUE(reader.synced()) << "at " << pos;
    ASSERT_EQ(collector.Lines(), script.expected()) << "at " << pos;
  }
}

struct ControlFrameCase {
  std::string name;
  // Whether the frame carries headers.
  bool has_headers = false;
  std::function<std::string(spdy::Writer*)> write;
};

std::vector<ControlFrameCase> ControlFrameCases() {
  return {
      {"syn_stream", true, [](spdy::Writer* w) { return w->SynStream(1, DataStream()); }},
      {"syn_reply", true,
       [](spdy::Writer* w) {
         return w->SynReply(1, {{":status", "200"}});
       }},
      {"syn_reply_fin", true,
       [](spdy::Writer* w) {
         return w->SynReply(1, {{":status", "200"}}, spdy::kFlagFin);
       }},
      {"headers", true,
       [](spdy::Writer* w) {
         return w->Headers(1, {{"trailer", "1"}});
       }},
      {"rst_stream", false, [](spdy::Writer*) { return spdy::RstStreamFrame(1, kCancel); }},
      {"settings", false,
       [](spdy::Writer*) {
         return spdy::SettingsFrame({{4, 100}});
       }},
      {"ping", false, [](spdy::Writer*) { return spdy::PingFrame(1); }},
      {"goaway", false, [](spdy::Writer*) { return spdy::GoAwayFrame(1, 0); }},
      {"window_update", false, [](spdy::Writer*) { return spdy::WindowUpdateFrame(1, 100); }},
  };
}

// A control frame of which bytes were lost says nothing, and the reader goes on behind it. If it
// carried headers, the headers of the frames after it cannot be read: they are one zlib stream.
TEST(SpdyReaderLossTest, EveryLossInsideAControlFrame) {
  for (const ControlFrameCase& c : ControlFrameCases()) {
    const size_t body_size = [&c] {
      spdy::Writer writer;
      return c.write(&writer).size() - spdy::kFrameHeaderSize;
    }();
    for (size_t pos = 0; pos < body_size; ++pos) {
      for (size_t size = 1; pos + size <= body_size; ++size) {
        spdy::Writer writer;
        const std::string frame = c.write(&writer);
        const size_t held = spdy::kFrameHeaderSize + pos;

        SpdyReader reader;
        Collector collector;
        reader.Read(frame.substr(0, held), collector.callback());
        reader.Lose(size, collector.callback());
        reader.Read(frame.substr(held + size), collector.callback());
        reader.Read(NextFrames(&writer), collector.callback());
        ASSERT_TRUE(reader.synced()) << c.name << ": " << size << " bytes lost at " << pos;
        ASSERT_EQ(collector.Lines(), NextLines(!c.has_headers))
            << c.name << ": " << size << " bytes lost at " << pos;
      }
    }
  }
}

TEST(SpdyReaderLossTest, EveryLossAcrossTheEndOfAControlFrame) {
  for (const ControlFrameCase& c : ControlFrameCases()) {
    const size_t body_size = [&c] {
      spdy::Writer writer;
      return c.write(&writer).size() - spdy::kFrameHeaderSize;
    }();
    for (size_t pos = 0; pos <= body_size; ++pos) {
      for (const size_t beyond : {1, 8, 1000}) {
        spdy::Writer writer;
        const std::string frame = c.write(&writer);

        SpdyReader reader;
        Collector collector;
        reader.Read(frame.substr(0, spdy::kFrameHeaderSize + pos), collector.callback());
        // A frame that arrived whole has said what it had to say, before the loss.
        const std::vector<std::string> before = collector.Lines();
        reader.Lose(body_size - pos + beyond, collector.callback());
        ASSERT_FALSE(reader.synced()) << c.name << ": lost from " << pos;
        reader.Read(spdy::DataFrame(7, "not read", spdy::kFlagFin), collector.callback());
        reader.Read(spdy::PingFrame(1) + NextFrames(&writer), collector.callback());

        std::vector<std::string> expected = before;
        Append(NextLines(false), &expected);
        ASSERT_EQ(collector.Lines(), expected) << c.name << ": lost from " << pos;
      }
    }
  }
}

//-----------------------------------------------------------------------------
// Bytes that were lost, and their number is not known
//-----------------------------------------------------------------------------

struct ReaderState {
  std::string name;
  // The bytes that bring a reader into the state, and what it finds in them.
  std::function<std::string(spdy::Writer*)> bytes;
  std::vector<Entry> found;
};

std::vector<ReaderState> ReaderStates() {
  const std::string data = std::string(kData);
  return {
      {"new", [](spdy::Writer*) { return std::string(); }, {}},
      {"between_frames",
       [data](spdy::Writer* w) { return w->SynStream(1, DataStream()) + spdy::DataFrame(1, data); },
       {OpenEntry(1, DataStream(), 0), DataEntry(1, true, data, 0, false)}},
      {"in_a_frame_header",
       [data](spdy::Writer*) { return spdy::DataFrame(1, data).substr(0, 3); },
       {}},
      {"in_a_data_frame",
       [data](spdy::Writer*) {
         return spdy::DataFrame(1, data).substr(0, spdy::kFrameHeaderSize + 5);
       },
       {DataEntry(1, true, data.substr(0, 5), 0, false)}},
      {"in_a_control_frame",
       [](spdy::Writer* w) { return w->SynStream(1, DataStream()).substr(0, 12); },
       {}},
      {"in_a_control_frame_that_is_passed_over",
       [](spdy::Writer*) {
         return spdy::ControlHeader(spdy::kSettings, 0, kMaxControlFrameSize + 1) +
                std::string(100, '\0');
       },
       {}},
  };
}

// After bytes were lost whose number is not known, the reader reads nothing until bytes arrive
// that begin with a control frame, whatever it was in the middle of.
TEST(SpdyReaderLossTest, LosingTrackInEveryState) {
  for (const ReaderState& state : ReaderStates()) {
    for (const int times : {1, 2}) {
      spdy::Writer writer;
      SpdyReader reader;
      Collector collector;
      reader.Read(state.bytes(&writer), collector.callback());
      ASSERT_TRUE(reader.synced()) << state.name;
      for (int i = 0; i < times; ++i) {
        reader.LoseTrack();
        ASSERT_FALSE(reader.synced()) << state.name;
      }

      reader.Read(spdy::DataFrame(7, "not read", spdy::kFlagFin), collector.callback());
      reader.Lose(100, collector.callback());
      ASSERT_FALSE(reader.synced()) << state.name;
      reader.Read(spdy::PingFrame(1) + NextFrames(&writer), collector.callback());
      ASSERT_TRUE(reader.synced()) << state.name;

      std::vector<std::string> expected;
      for (const Entry& entry : state.found) {
        expected.push_back(Line(entry));
      }
      Append(NextLines(false), &expected);
      ASSERT_EQ(collector.Lines(), expected) << state.name << ", lost " << times << " times";
    }
  }
}

struct ControlFrameType {
  std::string name;
  uint16_t type = 0;
  // The fewest bytes that a frame of the type has after its first two words: the ids and numbers
  // that the draft gives it before its headers or its entries (section 2.6).
  size_t min_size = 0;
  // By how many bytes a frame of the type can be longer than that: by any number if it ends with
  // headers, by the size of an entry if it ends with entries, and by none otherwise.
  size_t step = 0;
  // What a reader finds in the shortest frame of the type, if all its bytes are zeros.
  std::vector<Entry> found;
};

std::vector<ControlFrameType> ControlFrameTypes() {
  return {
      {"syn_stream", spdy::kSynStream, 10, 1, {OpenEntry(0, {}, 0, false)}},
      {"syn_reply", spdy::kSynReply, 4, 1, {}},
      {"rst_stream", spdy::kRstStream, 8, 0, {ResetEntry(0)}},
      {"settings", spdy::kSettings, 4, 8, {}},
      {"ping", spdy::kPing, 4, 0, {}},
      {"goaway", spdy::kGoAway, 8, 0, {}},
      {"headers", spdy::kHeaders, 4, 1, {}},
      {"window_update", spdy::kWindowUpdate, 8, 0, {}},
  };
}

// Whether the draft gives a frame of the type the size, and a reader keeps all of a control
// frame of the size.
bool HasASizeOfItsType(const ControlFrameType& type, size_t size) {
  if (size < type.min_size || size > kMaxControlFrameSize) {
    return false;
  }
  return type.step == 0 ? size == type.min_size : (size - type.min_size) % type.step == 0;
}

struct FirstBytes {
  std::string name;
  std::string bytes;
  // Whether the reader knows where the next frame begins after it was given the bytes.
  bool synced = false;
};

// What a reader that lost track makes of the bytes that it is given next: it reads them if they
// begin with a control frame of SPDY/3.1, and reads none of them otherwise.
TEST(SpdyReaderLossTest, TheFirstBytesAfterLosingTrack) {
  const FirstBytes cases[] = {
      {"nothing", "", false},
      {"data_frame", spdy::DataFrame(1, "data"), false},
      {"data_frame_of_the_highest_stream", spdy::DataFrame(0x7fffffff, "data"), false},
      {"first_byte_of_a_control_frame", std::string("\x80", 1), false},
      {"control_frame_of_version_2", spdy::ControlFrame(spdy::kPing, 0, spdy::Word(1), 2), false},
      {"control_frame_of_version_4", spdy::ControlFrame(spdy::kPing, 0, spdy::Word(1), 4), false},
      {"ping", spdy::PingFrame(1), true},
      {"settings", spdy::SettingsFrame({}), true},
      {"first_bytes_of_a_control_frame", spdy::PingFrame(1).substr(0, 2), true},
      {"control_frame_of_an_unknown_type", spdy::ControlFrame(5, 0, spdy::Word(1)), false},
      {"ping_that_is_too_short", spdy::ControlFrame(spdy::kPing, 0, "abc"), false},
  };
  for (const FirstBytes& c : cases) {
    SpdyReader reader;
    Collector collector;
    reader.LoseTrack();
    reader.Read(c.bytes, collector.callback());
    EXPECT_EQ(reader.synced(), c.synced) << c.name;
    EXPECT_TRUE(collector.entries().empty()) << c.name;
  }
}

// A control frame that begins a piece and ends in the next one is read.
TEST(SpdyReaderLossTest, AControlFrameInPiecesAfterLosingTrack) {
  const std::string ping = spdy::PingFrame(1);
  for (size_t cut = 2; cut <= ping.size(); ++cut) {
    spdy::Writer writer;
    SpdyReader reader;
    Collector collector;
    reader.LoseTrack();
    reader.Read(ping.substr(0, cut), collector.callback());
    reader.Read(ping.substr(cut) + NextFrames(&writer), collector.callback());
    ASSERT_TRUE(reader.synced()) << "cut at " << cut;
    ASSERT_EQ(collector.Lines(), NextLines(false)) << "cut at " << cut;
  }
}

// A reader that lost track goes on with a control frame only if the size of the frame is one
// that the draft gives its type, and one of which the reader keeps all. The data of a stream can
// hold the bytes that a control frame begins with, but it seldom goes on with such a size. A
// reader that did not lose track takes a frame of any size that is not too short for its type.
TEST(SpdyReaderLossTest, TheSizeOfTheFirstFrameAfterLosingTrack) {
  constexpr size_t kSmallSizes = 48;
  constexpr size_t kAround = 9;
  std::vector<size_t> sizes;
  for (size_t size = 0; size <= kSmallSizes; ++size) {
    sizes.push_back(size);
  }
  for (size_t size = kMaxControlFrameSize - kAround; size <= kMaxControlFrameSize + kAround;
       ++size) {
    sizes.push_back(size);
  }

  for (const ControlFrameType& type : ControlFrameTypes()) {
    for (const size_t size : sizes) {
      const bool taken = HasASizeOfItsType(type, size);
      const std::string name = absl::StrCat(type.name, " of ", size, " bytes");
      const std::string header = spdy::ControlHeader(type.type, 0, size);

      // The reader knows what to make of the frame when it has the first two words of it.
      // Until then, it waits for the rest of them.
      for (size_t cut = 2; cut <= header.size(); ++cut) {
        SpdyReader reader;
        Collector collector;
        reader.LoseTrack();
        reader.Read(header.substr(0, cut), collector.callback());
        EXPECT_EQ(reader.synced(), cut < header.size() || taken) << name << ", cut at " << cut;
        reader.Read(header.substr(cut), collector.callback());
        EXPECT_EQ(reader.synced(), taken) << name << ", cut at " << cut;
        EXPECT_TRUE(collector.entries().empty()) << name << ", cut at " << cut;
      }
      {
        SpdyReader reader;
        Collector collector;
        reader.Read(header, collector.callback());
        EXPECT_EQ(reader.synced(), size >= type.min_size) << name << ", without a loss";
      }

      // The frame, with a frame after it in the same piece. A reader that does not take the
      // frame goes on with the next piece that begins with a control frame.
      spdy::Writer writer;
      SpdyReader reader;
      Collector collector;
      reader.LoseTrack();
      reader.Read(spdy::ControlFrame(type.type, 0, std::string(size, '\0')) +
                      spdy::DataFrame(9, "same piece"),
                  collector.callback());
      EXPECT_EQ(reader.synced(), taken) << name;
      std::vector<std::string> expected;
      if (taken) {
        for (const Entry& entry : type.found) {
          expected.push_back(Line(entry));
        }
        expected.push_back(Line(DataEntry(9, true, "same piece", 0, false)));
      }
      EXPECT_EQ(collector.Lines(), expected) << name;

      reader.Read(spdy::PingFrame(1) + NextFrames(&writer), collector.callback());
      Append(NextLines(false), &expected);
      EXPECT_TRUE(reader.synced()) << name;
      EXPECT_EQ(collector.Lines(), expected) << name;
    }
  }
}

// A reader that lost track in a data frame is given the rest of the data, which begins with the
// first bytes of a control frame and goes on with a size that the type does not have. It reads
// none of the data, and goes on with the next piece that begins with a control frame.
TEST(SpdyReaderLossTest, DataThatBeginsLikeAControlFrameAfterLosingTrack) {
  for (const ControlFrameType& type : ControlFrameTypes()) {
    for (const size_t size : {0, 3, 5, 9, 16, 0x3030, 0x303030, 0xffffff}) {
      if (HasASizeOfItsType(type, size)) {
        continue;
      }
      const std::string name = absl::StrCat(type.name, " of ", size, " bytes");
      spdy::Writer writer;
      SpdyReader reader;
      Collector collector;
      reader.LoseTrack();
      reader.Read(spdy::ControlHeader(type.type, 0, size) + std::string(kData),
                  collector.callback());
      EXPECT_FALSE(reader.synced()) << name;
      reader.Read(kData, collector.callback());
      EXPECT_FALSE(reader.synced()) << name;
      EXPECT_TRUE(collector.entries().empty()) << name;

      reader.Read(spdy::PingFrame(1) + NextFrames(&writer), collector.callback());
      EXPECT_TRUE(reader.synced()) << name;
      EXPECT_EQ(collector.Lines(), NextLines(false)) << name;
    }
  }
}

//-----------------------------------------------------------------------------
// Frames that no well-behaved peer sends
//-----------------------------------------------------------------------------

// A control frame that is too short for its type is no frame: what follows it is not read.
TEST(SpdyReaderHostileTest, ControlFramesOfEveryLengthBelowTheShortest) {
  for (const ControlFrameType& type : ControlFrameTypes()) {
    for (size_t size = 0; size < type.min_size; ++size) {
      for (const int flags : {0, 1, 2, 0xff}) {
        SpdyReader reader;
        Collector collector;
        reader.Read(spdy::ControlFrame(type.type, flags, std::string(size, '\0')) +
                        spdy::DataFrame(1, "not read", spdy::kFlagFin),
                    collector.callback());
        EXPECT_FALSE(reader.synced()) << type.name << " of " << size << " bytes";
        EXPECT_TRUE(collector.entries().empty()) << type.name << " of " << size << " bytes";
      }
    }
  }
}

TEST(SpdyReaderHostileTest, ControlFramesOfTheShortestLength) {
  for (const ControlFrameType& type : ControlFrameTypes()) {
    SpdyReader reader;
    Collector collector;
    reader.Read(spdy::ControlFrame(type.type, 0, std::string(type.min_size, '\0')) +
                    spdy::DataFrame(1, "read", spdy::kFlagFin),
                collector.callback());
    EXPECT_TRUE(reader.synced()) << type.name;

    std::vector<std::string> expected;
    for (const Entry& entry : type.found) {
      expected.push_back(Line(entry));
    }
    expected.push_back(Line(DataEntry(1, true, "read", 0, true)));
    EXPECT_EQ(collector.Lines(), expected) << type.name;
  }
}

TEST(SpdyReaderHostileTest, ControlFramesOfUnknownTypesAndVersions) {
  const std::string body(16, '\0');
  for (const int type : {0, 5, 10, 11, 0x100, 0x101, 0x8001, 0xffff}) {
    SpdyReader reader;
    Collector collector;
    reader.Read(spdy::ControlFrame(type, 0, body) + spdy::DataFrame(1, "not read"),
                collector.callback());
    EXPECT_FALSE(reader.synced()) << "type " << type;
    EXPECT_TRUE(collector.entries().empty()) << "type " << type;
  }
  for (const int version : {0, 1, 2, 4, 0x103, 0x7fff}) {
    for (const ControlFrameType& type : ControlFrameTypes()) {
      SpdyReader reader;
      Collector collector;
      reader.Read(spdy::ControlFrame(type.type, 0, body, version) + spdy::DataFrame(1, "not read"),
                  collector.callback());
      EXPECT_FALSE(reader.synced()) << type.name << " of version " << version;
      EXPECT_TRUE(collector.entries().empty()) << type.name << " of version " << version;
    }
  }
}

// A control frame is kept up to a size, and passed over beyond it. A frame with headers that is
// passed over leaves the headers after it unreadable.
TEST(SpdyReaderHostileTest, ControlFramesAtTheLargestSize) {
  const std::string reset_body = spdy::Word(7) + spdy::Word(kCancel);
  for (const size_t size : {kMaxControlFrameSize - 1, kMaxControlFrameSize,
                            kMaxControlFrameSize + 1, size_t{spdy::kMaxFrameLength}}) {
    const bool kept = size <= kMaxControlFrameSize;
    {
      spdy::Writer writer;
      const std::string frame = spdy::ControlFrame(
          spdy::kRstStream, 0, reset_body + std::string(size - reset_body.size(), 'x'));
      std::vector<std::string> expected;
      if (kept) {
        expected.push_back(Line(ResetEntry(7)));
      }
      Append(NextLines(true), &expected);
      EXPECT_EQ(Read(frame + NextFrames(&writer)), expected) << "RST_STREAM of " << size;
    }
    {
      // The frame holds bytes that are no headers where its headers belong.
      spdy::Writer writer;
      const std::string frame = spdy::SynStreamFrame(1, std::string(size - 10, 'x'));
      std::vector<std::string> expected;
      if (kept) {
        expected.push_back(Line(OpenEntry(1, {}, 0, false)));
      }
      Append(NextLines(false), &expected);
      EXPECT_EQ(Read(frame + NextFrames(&writer)), expected) << "SYN_STREAM of " << size;
    }
  }
}

// The plain form of headers with one header whose value has the given size.
std::string BlockOfSize(size_t size, std::string* value) {
  constexpr size_t kOtherBytes = 3 * sizeof(uint32_t) + 1;
  *value = std::string(size - kOtherBytes, 'v');
  return spdy::HeaderBlock({{"a", *value}});
}

// Headers are read if they inflate to no more than a size. Beyond it, they are not inflated to
// the end, and neither are the headers after them.
TEST(SpdyReaderHostileTest, HeadersThatInflateToTheLargestSize) {
  for (const size_t size : {kMaxHeadersSize - 1, kMaxHeadersSize, kMaxHeadersSize + 1,
                            2 * kMaxHeadersSize, 16 * 1024 * 1024UL}) {
    const bool read = size <= kMaxHeadersSize;
    spdy::Writer writer;
    std::string value;
    const std::string block = writer.Deflate(BlockOfSize(size, &value));
    ASSERT_LE(block.size() + 10, kMaxControlFrameSize);

    std::vector<std::string> expected;
    expected.push_back(Line(OpenEntry(1, {{"a", value}}, 0, read)));
    Append(NextLines(read), &expected);
    EXPECT_EQ(Read(spdy::SynStreamFrame(1, block) + NextFrames(&writer)), expected)
        << "headers of " << size << " bytes";
  }
}

struct HeaderBlockCase {
  std::string name;
  // The headers before they are deflated.
  std::string block;
  // Whether a reader shows headers, and which ones.
  bool shown = false;
  spdy::HeaderList headers;
};

std::vector<HeaderBlockCase> HeaderBlockCases() {
  using spdy::Word;
  const std::string header = Word(4) + "name" + Word(5) + "value";
  return {
      {"no_bytes", "", false, {}},
      {"three_bytes", std::string(3, '\0'), false, {}},
      {"no_headers", Word(0), true, {}},
      {"more_headers_than_there_are", Word(2) + header, false, {}},
      {"as_many_headers_as_a_number_can_say", Word(0xffffffff) + header, false, {}},
      {"name_that_ends_behind_the_block", Word(1) + Word(5) + "name", false, {}},
      {"name_of_the_largest_length", Word(1) + Word(0xffffffff) + "name", false, {}},
      {"name_without_a_value", Word(1) + Word(4) + "name", false, {}},
      {"value_that_ends_behind_the_block",
       Word(1) + Word(4) + "name" + Word(6) + "value",
       false,
       {}},
      {"value_of_the_largest_length",
       Word(1) + Word(4) + "name" + Word(0xffffffff) + "value",
       false,
       {}},
      {"second_header_that_ends_early", Word(2) + header + Word(4) + "name", false, {}},
      {"empty_name", Word(1) + Word(0) + Word(5) + "value", true, {{"", "value"}}},
      {"empty_value", Word(1) + Word(4) + "name" + Word(0), true, {{"name", ""}}},
      {"empty_name_and_value", Word(1) + Word(0) + Word(0), true, {{"", ""}}},
      // A name is not sent twice: a header with several values has them in one value, with a NUL
      // between them (section 2.6.10). Of a name that is sent twice, the last value is shown.
      {"name_that_is_sent_twice",
       spdy::HeaderBlock({{"name", "first"}, {"name", "second"}}),
       true,
       {{"name", "second"}}},
      {"values_with_a_nul_between_them",
       spdy::HeaderBlock({{"name", std::string("first\0second", 12)}}),
       true,
       {{"name", std::string("first\0second", 12)}}},
      {"name_and_value_of_any_bytes",
       spdy::HeaderBlock({{std::string("\x00\xff\n: ", 5), std::string("\r\n\x80\x03", 4)}}),
       true,
       {{std::string("\x00\xff\n: ", 5), std::string("\r\n\x80\x03", 4)}}},
  };
}

// Headers that each inflate to as much as headers may, from frames of a few hundred bytes at most.
// Reading them costs as much as reading long frames, so that this goes on for a short time only.
TEST(SpdyReaderHostileTest, HeadersThatInflateToMuchMoreInEachFrame) {
  // The number of headers, and the lengths of a name and of a value.
  constexpr size_t kWords = 3 * 4;
  constexpr size_t kAtFirst = InflationAllowance::kMax / kMaxHeadersSize;
  const std::string name = "x";
  const std::string value(kMaxHeadersSize - kWords - name.size(), 'v');

  spdy::Writer writer;
  SpdyReader reader;
  size_t frames = 0;
  size_t read = 0;
  bool all_read = true;
  const SpdyReader::Callback count = [&](const SpdyEvent& event) {
    ++frames;
    // Once headers were not read, the ones after them cannot be read either.
    EXPECT_TRUE(all_read || !event.has_headers);
    all_read = all_read && event.has_headers;
    read += event.has_headers;
  };
  for (size_t i = 0; i < 2 * kAtFirst; ++i) {
    reader.Read(writer.SynStream(2 * i + 1, {{name, value}}), count);
  }
  EXPECT_EQ(frames, 2 * kAtFirst);
  EXPECT_GE(read, kAtFirst);
  EXPECT_LT(read, kAtFirst * 5 / 4);
  EXPECT_TRUE(reader.synced());
}

// Headers that do not shrink much are read however many came before them, also if there is little
// left of what headers may cost.
TEST(SpdyReaderHostileTest, HeadersAfterOnesThatInflatedToMuchMore) {
  constexpr size_t kLarge = InflationAllowance::kMax / kMaxHeadersSize - 50;
  constexpr size_t kLargeSize = kMaxHeadersSize - 100;
  // Together, these are more than what the large ones leave.
  constexpr size_t kUsual = 1000;
  constexpr size_t kUsualSize = 8000;
  static_assert(kUsual * kUsualSize > InflationAllowance::kMax - kLarge * kLargeSize);

  Rng rng(1);
  spdy::Writer writer;
  SpdyReader reader;
  size_t read = 0;
  const SpdyReader::Callback count = [&](const SpdyEvent& event) { read += event.has_headers; };
  for (size_t i = 0; i < kLarge; ++i) {
    reader.Read(writer.SynStream(1, {{"x", std::string(kLargeSize, 'v')}}), count);
  }
  ASSERT_EQ(read, kLarge);
  for (size_t i = 0; i < kUsual; ++i) {
    reader.Read(writer.SynStream(1, {{"x", rng.Bytes(kUsualSize)}}), count);
  }
  EXPECT_EQ(read, kLarge + kUsual);
}

// All of the headers can be read before it shows that the bytes behind them cannot be inflated, or
// inflate to too much. A block that was not read in full is not shown.
TEST(SpdyReaderHostileTest, HeadersBeforeBytesThatCannotBeInflated) {
  const std::string headers = spdy::HeaderBlock(ErrorStream());
  // A block of deflate has no type 3 (RFC 1951, section 3.2.3).
  constexpr std::string_view kNoBlock = "\xff";
  const std::pair<std::string, std::string> blocks[] = {
      {"no block after a few bytes", spdy::Writer().Deflate(headers).append(kNoBlock)},
      {"no block after many bytes",
       spdy::Writer().Deflate(headers + std::string(kMaxHeadersSize / 2, 'x')).append(kNoBlock)},
      {"too many bytes", spdy::Writer().Deflate(headers + std::string(kMaxHeadersSize, 'x'))},
  };
  for (const auto& [name, block] : blocks) {
    spdy::Writer writer;
    SpdyReader reader;
    Collector collector;
    reader.Read(spdy::SynStreamFrame(1, block) + NextFrames(&writer), collector.callback());
    EXPECT_TRUE(reader.synced()) << name;
    ASSERT_EQ(collector.entries().size(), 3U) << name;
    for (const Entry& entry : collector.entries()) {
      EXPECT_FALSE(entry.has_headers) << name << ": " << Line(entry);
    }
    EXPECT_EQ(Line(collector.entries().back()), Line(DataEntry(9, true, "next", 0, true))) << name;
  }
}

// Headers that are not what the draft says inflate like any others. They are shown only if all
// of them can be read, and the headers of the frames after them can be read in any case.
TEST(SpdyReaderHostileTest, HeadersThatAreNotWellFormed) {
  for (const HeaderBlockCase& c : HeaderBlockCases()) {
    spdy::Writer writer;
    const std::string frame = spdy::SynStreamFrame(1, writer.Deflate(c.block));

    std::vector<std::string> expected;
    expected.push_back(Line(OpenEntry(1, c.headers, 0, c.shown)));
    Append(NextLines(true), &expected);
    EXPECT_EQ(Read(frame + NextFrames(&writer)), expected) << c.name;
  }
}

// The same headers in the frames that carry headers for a stream that is open: nothing of them
// is shown, and the headers of the frames after them can be read.
TEST(SpdyReaderHostileTest, HeadersThatAreNotWellFormedInOtherFrames) {
  for (const HeaderBlockCase& c : HeaderBlockCases()) {
    for (const bool reply : {true, false}) {
      spdy::Writer writer;
      const std::string block = writer.Deflate(c.block);
      const std::string frame =
          reply ? spdy::SynReplyFrame(1, block) : spdy::HeadersFrame(1, block);
      EXPECT_EQ(Read(frame + NextFrames(&writer)), NextLines(true)) << c.name;
    }
  }
}

// Whether a reader showed no headers that were not sent: for each stream that it found opened,
// either no headers or the ones of the stream.
::testing::AssertionResult ShowsNoOtherHeaders(const std::vector<Entry>& entries,
                                               const std::map<uint32_t, spdy::HeaderList>& sent) {
  for (const Entry& entry : entries) {
    if (entry.type != SpdyEvent::Type::kOpen || !entry.has_headers) {
      continue;
    }
    const auto it = sent.find(entry.stream_id);
    if (it == sent.end() || AsMap(it->second) != entry.headers) {
      return ::testing::AssertionFailure() << "headers that were not sent: " << Line(entry);
    }
  }
  return ::testing::AssertionSuccess();
}

// Headers of which the end is missing: the reader has no way to tell, and the headers of the
// frames after them do not continue the zlib stream. Whatever it makes of them, it shows no
// headers that were not sent.
TEST(SpdyReaderHostileTest, HeadersCutAtEveryByte) {
  const std::map<uint32_t, spdy::HeaderList> sent = {
      {1, ErrorStream()}, {3, DataStream()}, {5, {{"streamtype", "data"}, {"port", "9090"}}}};
  const size_t block_size = spdy::HeaderDeflater().Deflate(spdy::HeaderBlock(sent.at(1))).size();
  for (size_t size = 0; size < block_size; ++size) {
    spdy::Writer writer;
    const std::string block = writer.Deflate(spdy::HeaderBlock(sent.at(1)));
    const std::string bytes = spdy::SynStreamFrame(1, block.substr(0, size)) +
                              writer.SynStream(3, sent.at(3)) + writer.SynStream(5, sent.at(5)) +
                              spdy::DataFrame(5, "read", spdy::kFlagFin);

    SpdyReader reader;
    Collector collector;
    reader.Read(bytes, collector.callback());
    ASSERT_TRUE(reader.synced()) << "cut at " << size;
    ASSERT_TRUE(ShowsNoOtherHeaders(collector.entries(), sent)) << "cut at " << size;
    // The frames are found all the same.
    ASSERT_EQ(collector.entries().size(), 4U) << "cut at " << size;
    ASSERT_EQ(Line(collector.entries().back()), Line(DataEntry(5, true, "read", 0, true)))
        << "cut at " << size;
  }
}

// Headers that were deflated in another way than the draft says: without a dictionary, with
// another dictionary, and not deflated at all.
TEST(SpdyReaderHostileTest, HeadersOfAnotherZlibStream) {
  const std::map<uint32_t, spdy::HeaderList> sent = {{1, ErrorStream()}, {9, DataStream()}};
  const std::string plain = spdy::HeaderBlock(sent.at(1));
  const std::pair<std::string, std::string> blocks[] = {
      {"without a dictionary", spdy::HeaderDeflater("", 9).Deflate(plain)},
      {"with another dictionary", spdy::HeaderDeflater("another dictionary", 9).Deflate(plain)},
      {"not deflated", plain},
      {"with the dictionary, at the fastest level",
       spdy::HeaderDeflater(spdy::Dictionary(), 1).Deflate(plain)},
      {"with the dictionary, not compressed",
       spdy::HeaderDeflater(spdy::Dictionary(), 0).Deflate(plain)},
  };
  for (const auto& [name, block] : blocks) {
    spdy::Writer writer;
    SpdyReader reader;
    Collector collector;
    reader.Read(spdy::SynStreamFrame(1, block) + NextFrames(&writer), collector.callback());
    EXPECT_TRUE(reader.synced()) << name;
    EXPECT_TRUE(ShowsNoOtherHeaders(collector.entries(), sent)) << name;
    ASSERT_EQ(collector.entries().size(), 3U) << name;
    EXPECT_EQ(Line(collector.entries().back()), Line(DataEntry(9, true, "next", 0, true))) << name;
  }
}

// A level of zlib is the choice of the sender: the headers are read at every one of them.
TEST(SpdyReaderHostileTest, HeadersDeflatedAtEveryLevel) {
  for (int level = 0; level <= 9; ++level) {
    spdy::Writer writer(spdy::Dictionary(), level);
    const std::string bytes =
        writer.SynStream(1, ErrorStream()) + writer.SynStream(9, DataStream());
    const std::vector<std::string> expected = {Line(OpenEntry(1, ErrorStream(), 0)),
                                               Line(OpenEntry(9, DataStream(), 0))};
    EXPECT_EQ(Read(bytes), expected) << "level " << level;
  }
}

TEST(SpdyReaderHostileTest, HeadersOfRandomBytes) {
  constexpr uint64_t kSeeds = 500;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    spdy::Writer writer;
    SpdyReader reader;
    Collector collector;
    reader.Read(spdy::SynStreamFrame(1, rng.Bytes(rng.Below(200))) + NextFrames(&writer),
                collector.callback());
    ASSERT_TRUE(reader.synced()) << "seed " << seed;
    ASSERT_TRUE(ShowsNoOtherHeaders(collector.entries(), {{9, DataStream()}})) << "seed " << seed;
    ASSERT_EQ(collector.entries().size(), 3U) << "seed " << seed;
  }
}

// Random bytes are frames of some kind, or none: the reader takes all of them, in any pieces,
// without finding more data than it was given.
TEST(SpdyReaderHostileTest, RandomBytes) {
  constexpr uint64_t kSeeds = 2000;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    std::string bytes = rng.Bytes(rng.Below(4096));
    // Every other seed begins with what a control frame begins with, and gives the lengths of
    // its frames in two bytes, so that more than one frame is found.
    if (seed % 2 == 0 && bytes.size() >= spdy::kFrameHeaderSize) {
      bytes[0] = '\x80';
      bytes[1] = '\x03';
      bytes[5] = '\0';
    }
    SpdyReader reader;
    Collector collector;
    size_t given = 0;
    while (given < bytes.size()) {
      const size_t size = std::min<size_t>(bytes.size() - given, rng.Between(1, 512));
      reader.Read(std::string_view(bytes).substr(given, size), collector.callback());
      given += size;
    }
    size_t found = 0;
    for (const Entry& entry : collector.entries()) {
      found += entry.data.size();
    }
    ASSERT_LE(found, bytes.size()) << "seed " << seed;
  }
}

//-----------------------------------------------------------------------------
// Random frames
//-----------------------------------------------------------------------------

spdy::HeaderList RandomHeaders(Rng* rng) {
  static const auto* names = new std::vector<std::string>(
      {"streamtype", "port", "requestid", ":method", ":path", ":version", ":host", ":scheme",
       "accept", "content-type", "user-agent", "x-stream-protocol-version"});
  spdy::HeaderList headers;
  std::set<std::string> used;
  const size_t count = rng->Below(7);
  while (headers.size() < count) {
    std::string name = rng->OneIn(4) ? rng->Text(rng->Between(1, 20)) : rng->Pick(*names);
    if (!used.insert(name).second) {
      continue;
    }
    std::string value;
    if (rng->OneIn(50)) {
      value = rng->Text(5000);
    } else if (rng->OneIn(8)) {
      value = rng->Bytes(rng->Below(300));
    } else {
      value = rng->Text(rng->Below(40));
    }
    headers.emplace_back(std::move(name), std::move(value));
  }
  return headers;
}

size_t RandomDataSize(Rng* rng) {
  switch (rng->Below(10)) {
    case 0:
      return 0;
    case 1:
      return 1;
    case 2:
      return rng->Between(7, 9);
    case 3:
      return rng->Below(70000);
    default:
      return rng->Below(300);
  }
}

// Writes a frame of any kind, for a stream with one of a few ids. The frames follow no rule of
// the draft about what a stream may carry when: a reader takes each frame for itself.
void WriteRandomFrame(Rng* rng, Script* script) {
  const uint32_t id = rng->Between(1, 12);
  const uint8_t fin = rng->OneIn(3) ? spdy::kFlagFin : 0;
  switch (rng->Below(14)) {
    case 0:
    case 1:
      script->Open(id, RandomHeaders(rng), rng->Below(4));
      break;
    case 2:
      script->Reply(id, RandomHeaders(rng), fin);
      break;
    case 3:
      script->Headers(id, RandomHeaders(rng), fin);
      break;
    case 4:
      script->Reset(id);
      break;
    case 5:
      script->Other(spdy::PingFrame(rng->Next() & 0xffffffff));
      break;
    case 6:
      script->Other(spdy::WindowUpdateFrame(id, rng->Between(1, 0x7fffffff)));
      break;
    case 7:
      script->Other(rng->OneIn(2) ? spdy::SettingsFrame({{rng->Between(1, 8), rng->Below(1000)}})
                                  : spdy::GoAwayFrame(id, rng->Below(3)));
      break;
    default:
      script->Data(id, rng->Bytes(RandomDataSize(rng)), fin);
      break;
  }
}

class SpdyReaderRandomTest : public ::testing::TestWithParam<uint64_t> {};

// What a reader finds in random frames is what was written, and it is the same for the frames in
// one piece and in random pieces.
TEST_P(SpdyReaderRandomTest, RandomFramesInRandomPieces) {
  constexpr uint64_t kSeedsInAShard = 25;
  constexpr size_t kFrames = 60;
  for (uint64_t i = 0; i < kSeedsInAShard; ++i) {
    const uint64_t seed = GetParam() * kSeedsInAShard + i + 1;
    Rng rng(seed);
    Script script;
    for (size_t frame = 0; frame < kFrames; ++frame) {
      WriteRandomFrame(&rng, &script);
    }
    ASSERT_EQ(Read(script.bytes()), script.expected()) << "seed " << seed;
    // Every frame for itself.
    std::vector<size_t> ends = script.ends();
    ends.pop_back();
    ASSERT_EQ(Read(script.bytes(), ends), script.expected()) << "seed " << seed;
    for (const size_t max_size : {2, 9, 100, 5000}) {
      ASSERT_EQ(ReadAtRandom(script.bytes(), max_size, &rng), script.expected())
          << "seed " << seed << ", pieces of up to " << max_size;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Seeds, SpdyReaderRandomTest, ::testing::Range(uint64_t{0}, uint64_t{8}));

// The headers of all the frames of a side are one zlib stream: the reader stays in step with it
// over many frames, whatever the frames are and however they arrive.
TEST(SpdyReaderStreamTest, HeadersOfAThousandFrames) {
  constexpr size_t kFrames = 1000;
  for (const uint64_t seed : {1, 2, 3}) {
    Rng rng(seed);
    Script script;
    for (size_t i = 0; i < kFrames; ++i) {
      const uint32_t id = 2 * i + 1;
      // Streams of a port forward, and streams with any headers.
      if (i % 3 == 0) {
        script.Open(id, {{"streamtype", i % 2 == 0 ? "error" : "data"},
                         {"port", std::to_string(8000 + i % 7)},
                         {"requestid", std::to_string(i / 2)}});
      } else {
        script.Open(id, RandomHeaders(&rng), rng.Below(4));
      }
      if (rng.OneIn(2)) {
        script.Reply(id, RandomHeaders(&rng));
      }
      if (rng.OneIn(4)) {
        script.Headers(id, RandomHeaders(&rng));
      }
      if (rng.OneIn(3)) {
        script.Data(id, rng.Bytes(rng.Below(100)), rng.OneIn(2));
      }
    }
    ASSERT_EQ(Read(script.bytes()), script.expected()) << "seed " << seed;
    std::vector<size_t> ends = script.ends();
    ends.pop_back();
    ASSERT_EQ(Read(script.bytes(), ends), script.expected()) << "seed " << seed;
    ASSERT_EQ(ReadAtRandom(script.bytes(), 7, &rng), script.expected()) << "seed " << seed;
    ASSERT_EQ(ReadAtRandom(script.bytes(), 3000, &rng), script.expected()) << "seed " << seed;
  }
}

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
