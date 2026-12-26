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

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/escaping.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>

#include "src/common/testing/test_environment.h"
#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/k8s_exec.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Files are copied to and from a container as an archive that a command reads or writes, and the
// tracer shows a list of the files. These tests compare the list with one that is made from the
// files that were put into the archive, for messages of any size, of which some do not arrive.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr message_type_t kClient = message_type_t::kRequest;
constexpr message_type_t kServer = message_type_t::kResponse;

// The channels of a command (k8s.io/apimachinery/pkg/util/remotecommand).
constexpr char kStdin = '\x00';
constexpr char kStdout = '\x01';
constexpr char kStderr = '\x02';
constexpr char kStatus = '\x03';
constexpr std::string_view kSuccess = R"({"metadata":{},"status":"Success"})";

// The unit of an archive, and the size of a name that a header has room for.
constexpr size_t kBlockSize = 512;
constexpr size_t kNameSize = 100;

// How much is shown of the content of a file, of a list and of other output, and the longest name.
constexpr size_t kShownContentSize = 64;
constexpr size_t kMaxShownSize = 4096;
constexpr size_t kMaxLongNameSize = 4096;
constexpr std::string_view kTruncated = "[TRUNCATED]\n";

// How many ranges of bytes that were not captured a stream keeps apart for one iteration
// (DataStream::kMaxUncapturedRanges).
constexpr size_t kMaxUncapturedRanges = 64;

// The types of an entry: a file, a directory, the name of the entry after it, and attributes of the
// entries after it.
constexpr char kFile = '0';
constexpr char kDirectory = '5';
constexpr char kLongName = 'L';
constexpr char kAttributes = 'x';
constexpr char kGlobalAttributes = 'g';

struct Entry {
  char type = kFile;
  // The name that the header holds.
  std::string name;
  uint64_t mode = 0;
  std::string content;
  // Where the header, the content and the next header are in the archive.
  size_t header_pos = 0;
  size_t content_pos = 0;
  size_t end = 0;
};

// An archive as tar writes it (POSIX.1-1988 ustar, with the long names of GNU tar).
class Archive {
 public:
  void Add(char type, std::string_view name, uint64_t mode, std::string_view content) {
    // A name that is too long is split at a slash, if one is at a place that allows it.
    std::string_view prefix;
    if (name.size() > kNameSize) {
      const size_t slash = name.find('/', name.size() - kNameSize - 1);
      CHECK(slash != std::string_view::npos);
      prefix = name.substr(0, slash);
      name.remove_prefix(slash + 1);
    }
    Entry entry;
    entry.type = type;
    entry.name = prefix.empty() ? std::string(name) : absl::StrCat(prefix, "/", name);
    entry.mode = mode;
    entry.content = content;
    entry.header_pos = bytes_.size();
    entry.content_pos = entry.header_pos + kBlockSize;

    std::string header(kBlockSize, '\0');
    const auto put = [&header](size_t pos, std::string_view value) {
      header.replace(pos, value.size(), value);
    };
    put(0, name);
    put(100, absl::StrFormat("%07o", mode));
    put(108, "0001750");
    put(116, "0001750");
    put(124, absl::StrFormat("%011o", content.size()));
    put(136, "14371573032");
    header[156] = type;
    put(257, "ustar");
    put(263, "00");
    put(345, prefix);
    // The checksum counts itself as spaces.
    put(148, "        ");
    uint32_t sum = 0;
    for (const char c : header) {
      sum += static_cast<uint8_t>(c);
    }
    put(148, absl::StrFormat("%06o", sum));
    header[154] = '\0';

    absl::StrAppend(&bytes_, header, content);
    bytes_.append((kBlockSize - content.size() % kBlockSize) % kBlockSize, '\0');
    entry.end = bytes_.size();
    entries_.push_back(std::move(entry));
  }

  // Two blocks of zeros end an archive.
  void Finish() { bytes_.append(2 * kBlockSize, '\0'); }

  // The command stopped before it wrote all of the archive.
  void CutShort(size_t size) { bytes_.resize(size); }

  const std::string& bytes() const { return bytes_; }
  const std::vector<Entry>& entries() const { return entries_; }

 private:
  std::string bytes_;
  std::vector<Entry> entries_;
};

// What became of a message.
enum class Fate {
  kArrived,
  // Its size is known, and what it held is not.
  kNotCaptured,
  // Nothing is known of it.
  kMissing,
};

// What the tracer knows of a byte: the byte, that there is one, or nothing.
enum class Known : char { kByte, kPlace, kNothing };

// What is shown of what a side sent, and its size.
struct Shown {
  std::string text;
  size_t size = 0;
};

// Works out what is shown of an archive.
//
// - It is a list of the entries, with the beginning of the content of each, up to the first byte
//   that is not known.
// - The list ends with a mark if a byte of a header is not known, and also where bytes are missing
//   without it being known how many: there is no telling where the next header is.
// - If the first header is not known, the bytes that are known are shown as they are.
class ArchiveModel {
 public:
  ArchiveModel(const Archive& archive, const std::vector<Known>& known)
      : archive_(archive), known_(known) {}

  Shown Show() const {
    Shown shown;
    const auto missing = [](Known k) { return k == Known::kNothing; };
    shown.size = known_.size() - std::count_if(known_.begin(), known_.end(), missing);
    const size_t begin = std::find_if_not(known_.begin(), known_.end(), missing) - known_.begin();
    size_t next = 0;
    while (next < archive_.entries().size() && archive_.entries()[next].header_pos != begin) {
      ++next;
    }
    if (next == archive_.entries().size() || begin + kBlockSize > known_.size() ||
        !AllKnown(begin, begin + kBlockSize)) {
      for (size_t pos = begin; pos < known_.size() && shown.text.size() < kMaxShownSize; ++pos) {
        if (known_[pos] == Known::kByte) {
          shown.text.push_back(archive_.bytes()[pos]);
        }
      }
      return shown;
    }
    shown.text = List(next);
    return shown;
  }

 private:
  bool AllKnown(size_t begin, size_t end) const {
    return std::all_of(known_.begin() + begin, known_.begin() + std::min(end, known_.size()),
                       [](Known k) { return k == Known::kByte; });
  }

  bool Misses(size_t begin, size_t end) const {
    return std::any_of(known_.begin() + begin, known_.begin() + std::min(end, known_.size()),
                       [](Known k) { return k == Known::kNothing; });
  }

  // The content of an entry up to the first byte that is not known, or up to a size.
  std::string Beginning(const Entry& entry, size_t max_size) const {
    size_t size = 0;
    while (size < std::min(max_size, entry.content.size()) &&
           entry.content_pos + size < known_.size() &&
           known_[entry.content_pos + size] == Known::kByte) {
      ++size;
    }
    return entry.content.substr(0, size);
  }

  std::string List(size_t next) const {
    std::string list;
    std::string long_name;
    bool whole = true;
    for (; next < archive_.entries().size() && whole; ++next) {
      const Entry& entry = archive_.entries()[next];
      if (entry.header_pos >= known_.size()) {
        break;
      }
      whole = AllKnown(entry.header_pos, entry.content_pos);
      if (!whole || entry.content_pos > known_.size()) {
        break;
      }
      if (entry.type == kLongName) {
        long_name = Beginning(entry, kMaxLongNameSize);
        long_name = long_name.substr(0, long_name.find('\0'));
      } else if (entry.type != kAttributes && entry.type != kGlobalAttributes) {
        absl::StrAppend(
            &list, long_name.empty() ? entry.name : long_name,
            absl::StrFormat(" mode=%04o size=%d head=\"", entry.mode, entry.content.size()),
            absl::CEscape(Beginning(entry, kShownContentSize)), "\"\n");
        long_name.clear();
      }
      whole = entry.content_pos >= known_.size() || !Misses(entry.content_pos, entry.end);
    }
    const size_t end = archive_.entries().back().end;
    if (whole && end < known_.size()) {
      whole = AllKnown(end, end + kBlockSize);
    }
    list = list.substr(0, kMaxShownSize);
    return whole ? list : absl::StrCat(list, kTruncated);
  }

  const Archive& archive_;
  const std::vector<Known>& known_;
};

// How much of the payload of a message is kept.
size_t KeptSize() {
  const Limits limits = CurrentLimits();
  return limits.reconstruct ? std::max(kK8sChannelPayloadLimitBytes, limits.reconstruction_limit)
                            : kK8sChannelPayloadLimitBytes;
}

// An archive in the messages of a side.
class Copy {
 public:
  Copy(message_type_t side, Archive archive)
      : side_(side),
        archive_(std::move(archive)),
        known_(archive_.bytes().size(), Known::kNothing) {}

  message_type_t side() const { return side_; }
  bool done() const { return pos_ == archive_.bytes().size(); }

  // Sends the next bytes of the archive.
  void Send(size_t size, Fate fate, Session* session) {
    const std::string piece = archive_.bytes().substr(pos_, size);
    session->Send(side_, kOpBinary, std::string(1, side_ == kClient ? kStdin : kStdout) + piece);
    // The channel is a part of the payload of a message.
    const size_t kept = KeptSize() - 1;
    for (size_t i = 0; i < piece.size(); ++i) {
      if (fate != Fate::kMissing) {
        known_[pos_ + i] = fate == Fate::kArrived && i < kept ? Known::kByte : Known::kPlace;
      }
    }
    pos_ += piece.size();
  }

  Shown Expected() const { return ArchiveModel(archive_, known_).Show(); }

 private:
  const message_type_t side_;
  const Archive archive_;
  std::vector<Known> known_;
  size_t pos_ = 0;
};

Connection ExecConnection() {
  Connection conn;
  conn.path = "/api/v1/namespaces/default/pods/web/exec?command=tar&stdin=true&stdout=true";
  conn.subprotocol = "v5.channel.k8s.io";
  return conn;
}

// When the tracer sees the first message of a session, the first input, and the status.
struct Times {
  uint64_t begin_ns = 0;
  uint64_t input_ns = 0;
  uint64_t end_ns = 0;
};

// A session in which each side can copy an archive, and what became of each of its messages.
struct Transfer {
  explicit Transfer(uint64_t seed) : session(ExecConnection(), seed) {}

  void Send(Copy* copy, size_t size, Fate fate) {
    copy->Send(size, fate, &session);
    fates.push_back(fate);
  }

  void Send(message_type_t side, char channel, std::string_view text) {
    session.Send(side, kOpBinary, std::string(1, channel) + std::string(text));
    fates.push_back(Fate::kArrived);
  }

  // Both sides send something at the end, so that the tracer learns of what is missing before it.
  void Finish() {
    Send(kClient, kStdin, "");
    Send(kServer, kStatus, kSuccess);
  }

  // The events of the messages. Of a message that was not captured, a part of the payload is
  // missing, at least the first byte of which would have been kept.
  std::vector<Chunk> Events(Rng* rng) const {
    std::vector<Chunk> chunks = WholeWrites(session.sent());
    size_t client_pos = 0;
    size_t server_pos = 0;
    for (size_t i = 0; i < session.sent().size(); ++i) {
      const Sent& sent = session.sent()[i];
      size_t& pos = sent.type == kClient ? client_pos : server_pos;
      if (fates[i] == Fate::kMissing) {
        chunks = Drop(chunks, sent.type, pos, pos + sent.wire.size());
      } else if (fates[i] == Fate::kNotCaptured) {
        const FrameSpan& span = sent.frame_spans[0];
        const size_t kept_end = std::min(span.end, span.payload + KeptSize());
        const size_t begin = rng->Between(span.payload, kept_end - 1);
        const size_t end = rng->Between(begin + 1, span.end);
        chunks = Blank(chunks, sent.type, pos + begin, pos + end);
      }
      pos += sent.wire.size();
    }
    return chunks;
  }

  Times SeenAt() const {
    Times times;
    for (size_t i = 0; i < session.sent().size(); ++i) {
      const Sent& sent = session.sent()[i];
      if (fates[i] == Fate::kMissing) {
        continue;
      }
      if (times.begin_ns == 0) {
        times.begin_ns = sent.timestamp_ns;
      }
      // The first byte says which channel the rest is for.
      if (times.input_ns == 0 && sent.type == kClient && sent.payload.size() > 1) {
        times.input_ns = sent.timestamp_ns;
      }
      times.end_ns = sent.timestamp_ns;
    }
    return times;
  }

  Session session;
  std::vector<Fate> fates;
};

// What is compared of a record.
std::string Line(RecordKind kind, uint64_t begin_ns, uint64_t end_ns, std::string_view payload,
                 size_t payload_size, std::string_view output, size_t output_size) {
  return absl::StrCat(magic_enum::enum_name(kind), " t=", begin_ns, " to ", end_ns,
                      " payload_size=", payload_size, " payload=\"", absl::CEscape(payload),
                      "\" output_size=", output_size, " output=\"", absl::CEscape(output), "\"");
}

std::vector<std::string> Lines(const std::vector<Record>& records) {
  std::vector<std::string> lines;
  for (const Record& record : records) {
    lines.push_back(Line(record.kind, record.msg.timestamp_ns, record.msg.end_timestamp_ns,
                         record.msg.payload, record.msg.payload_size, record.output,
                         record.output_size));
  }
  return lines;
}

std::vector<std::string> ExpectedLines(const Times& times, const Shown& input,
                                       const Shown& output) {
  constexpr std::string_view kCommand = "tar";
  std::vector<std::string> lines = {
      Line(RecordKind::kExec, times.begin_ns, times.begin_ns, kCommand, kCommand.size(), "", 0)};
  if (input.size > 0) {
    lines.push_back(
        Line(RecordKind::kInput, times.input_ns, times.input_ns, input.text, input.size, "", 0));
  }
  lines.push_back(Line(RecordKind::kExit, times.end_ns, times.end_ns, kSuccess, kSuccess.size(),
                       output.text, output.size));
  return lines;
}

constexpr Pipeline::Processing kProcessings[] = {Pipeline::Processing::kAtTheEnd,
                                                 Pipeline::Processing::kAfterEachEvent};

std::string RandomName(size_t size, Rng* rng) {
  std::string name;
  while (name.size() < size) {
    // A slash often enough for a long name to be split.
    absl::StrAppend(&name, name.empty() ? "" : "/", rng->Text(rng->Between(1, 30)));
  }
  std::replace(name.begin(), name.end(), ' ', '-');
  name.resize(size);
  // A slash at the end is the one of a directory.
  if (name.back() == '/') {
    name.back() = '-';
  }
  return name;
}

Archive RandomArchive(Rng* rng) {
  static const std::vector<size_t>* const kSizes =
      new std::vector<size_t>({0, 1, 63, 64, 65, 511, 512, 513, 1024, 5000});
  Archive archive;
  const uint64_t entries = rng->Between(1, 15);
  for (uint64_t i = 0; i < entries; ++i) {
    if (rng->OneIn(8)) {
      archive.Add(rng->OneIn(2) ? kAttributes : kGlobalAttributes, "attributes", 0644,
                  "30 mtime=1700000000.123456789\n");
    }
    const uint64_t mode = rng->Below(010000);
    if (rng->OneIn(5)) {
      // The name is in an entry of its own, and the header holds the beginning of it.
      const std::string name = RandomName(rng->OneIn(10) ? 5000 : rng->Between(1, 400), rng);
      archive.Add(kLongName, "././@LongLink", 0, name + '\0');
      if (rng->OneIn(4)) {
        archive.Add(kAttributes, "attributes", 0644, "20 comment=between\n");
      }
      archive.Add(kFile, name.substr(0, kNameSize), mode, rng->Bytes(rng->Below(200)));
    } else if (rng->OneIn(5)) {
      archive.Add(kDirectory, absl::StrCat(RandomName(rng->Between(1, 90), rng), "/"), mode, "");
    } else {
      const size_t size = rng->OneIn(12) ? rng->Between(60000, 200000) : rng->Pick(*kSizes);
      archive.Add(kFile, RandomName(rng->Between(1, 180), rng), mode,
                  rng->OneIn(2) ? rng->Text(size) : rng->Bytes(size));
    }
  }
  archive.Finish();
  if (rng->OneIn(6)) {
    archive.CutShort(rng->Between(1, archive.bytes().size()));
  }
  return archive;
}

// How large the messages of a copy get at most: small ones for a small archive only.
size_t RandomMessageSize(const Archive& archive, Rng* rng) {
  constexpr size_t kMaxMessages = 200;
  static const std::vector<size_t>* const kSizes =
      new std::vector<size_t>({1, 100, 511, 512, 513, 4096, 32768, 120000});
  return std::max(2 * archive.bytes().size() / kMaxMessages, rng->Pick(*kSizes));
}

}  // namespace

class ExecOracleTest : public ::testing::TestWithParam<int> {
 protected:
  static constexpr uint64_t kSeedsInAShard = 150;
  uint64_t Seed(uint64_t i) const { return GetParam() * kSeedsInAShard + i; }
};

// Both sides copy an archive at the same time, all of which arrives in events of any size.
TEST_P(ExecOracleTest, ArchivesInMessagesOfAnySize) {
  for (uint64_t i = 0; i < kSeedsInAShard; ++i) {
    Rng rng(Seed(i));
    PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, rng.OneIn(2));
    const Archive input = RandomArchive(&rng);
    const Archive output = RandomArchive(&rng);
    Copy copies[] = {Copy(kClient, input), Copy(kServer, output)};
    const size_t max_sizes[] = {RandomMessageSize(input, &rng), RandomMessageSize(output, &rng)};

    Transfer transfer(Seed(i));
    while (!copies[0].done() || !copies[1].done()) {
      const size_t side = copies[0].done() ? 1 : (copies[1].done() ? 0 : rng.Below(2));
      transfer.Send(&copies[side], rng.Between(1, max_sizes[side]), Fate::kArrived);
    }
    transfer.Finish();

    const std::vector<std::string> expected =
        ExpectedLines(transfer.SeenAt(), copies[0].Expected(), copies[1].Expected());
    const std::vector<Chunk> chunks =
        CutAtRandom(transfer.Events(&rng), rng.Between(1000, 30720), &rng);
    Pipeline pipeline(transfer.session.conn());
    ASSERT_EQ(Lines(pipeline.RunAtRandom(chunks, rng.Between(1, 20), &rng)), expected)
        << "seed " << Seed(i);
  }
}

// Messages do not arrive, or arrive in part.
TEST_P(ExecOracleTest, ArchivesOfWhichMessagesAreLost) {
  for (uint64_t i = 0; i < kSeedsInAShard; ++i) {
    Rng rng(Seed(i) + 1000000);
    PX_SET_FOR_SCOPE(FLAGS_stirling_websocket_reconstruct_messages, rng.OneIn(2));
    const Archive input = RandomArchive(&rng);
    const Archive output = RandomArchive(&rng);
    Copy copies[] = {Copy(kClient, input), Copy(kServer, output)};
    const size_t max_sizes[] = {RandomMessageSize(input, &rng), RandomMessageSize(output, &rng)};
    // Once in how many messages one is not captured, and one is missing.
    const uint64_t not_captured = rng.Pick(std::vector<uint64_t>{3, 20, 1000000});
    const uint64_t missing = rng.Pick(std::vector<uint64_t>{10, 100, 1000000});

    Transfer transfer(Seed(i));
    size_t uncaptured_ranges[] = {0, 0};
    while (!copies[0].done() || !copies[1].done()) {
      const size_t side = copies[0].done() ? 1 : (copies[1].done() ? 0 : rng.Below(2));
      Fate fate = Fate::kArrived;
      if (rng.OneIn(missing)) {
        fate = Fate::kMissing;
      } else if (rng.OneIn(not_captured) && uncaptured_ranges[side] < kMaxUncapturedRanges) {
        fate = Fate::kNotCaptured;
        ++uncaptured_ranges[side];
      }
      transfer.Send(&copies[side], rng.Between(1, max_sizes[side]), fate);
    }
    transfer.Finish();

    const std::vector<std::string> expected =
        ExpectedLines(transfer.SeenAt(), copies[0].Expected(), copies[1].Expected());
    const std::vector<Chunk> chunks = transfer.Events(&rng);
    for (const Pipeline::Processing processing : kProcessings) {
      Pipeline pipeline(transfer.session.conn());
      ASSERT_EQ(Lines(pipeline.Run(chunks, processing)), expected)
          << "seed " << Seed(i) << ", one message in " << not_captured << " not captured, one in "
          << missing << " missing";
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Seeds, ExecOracleTest, ::testing::Range(0, 4));

// Every run of messages of a small archive is lost, for messages that end at a header, next to
// one, and anywhere else.
TEST(ExecOracleLossTest, EveryRunOfLostMessages) {
  Archive archive;
  archive.Add(kDirectory, "etc/", 0755, "");
  archive.Add(kFile, "etc/passwd", 0644, "root:x:0:0:root:/root:/bin/sh\n");
  archive.Add(kLongName, "././@LongLink", 0, std::string(150, 'n') + '\0');
  archive.Add(kFile, std::string(kNameSize, 'n'), 0600, std::string(700, 'x'));
  archive.Add(kFile, "etc/empty", 0600, "");
  archive.Finish();

  Rng rng(1);
  for (const message_type_t side : {kClient, kServer}) {
    for (const size_t size : {200, 511, 512, 513, 1024, 1700}) {
      const size_t messages = (archive.bytes().size() + size - 1) / size;
      for (const Fate fate : {Fate::kNotCaptured, Fate::kMissing}) {
        for (size_t first = 0; first < messages; ++first) {
          for (size_t last = first; last < messages; ++last) {
            Copy copy(side, archive);
            Transfer transfer(1);
            for (size_t i = 0; i < messages; ++i) {
              transfer.Send(&copy, size, first <= i && i <= last ? fate : Fate::kArrived);
            }
            ASSERT_TRUE(copy.done());
            transfer.Finish();

            const Shown shown = copy.Expected();
            const std::vector<std::string> expected =
                side == kClient ? ExpectedLines(transfer.SeenAt(), shown, {})
                                : ExpectedLines(transfer.SeenAt(), {}, shown);
            const std::vector<Chunk> chunks = transfer.Events(&rng);
            for (const Pipeline::Processing processing : kProcessings) {
              Pipeline pipeline(transfer.session.conn());
              ASSERT_EQ(Lines(pipeline.Run(chunks, processing)), expected)
                  << "messages " << first << " to " << last << " of " << size << " bytes "
                  << (fate == Fate::kMissing ? "missing" : "not captured");
            }
          }
        }
      }
    }
  }
}

// What a command says about its work comes before the list of what it copied.
TEST(ExecOracleLossTest, ErrorsOfTheCommandAmongTheArchive) {
  constexpr size_t kMessageSize = 300;
  Rng rng(7);
  Archive archive;
  archive.Add(kFile, "a", 0644, rng.Text(1000));
  archive.Add(kFile, "b", 0644, rng.Text(1000));
  archive.Finish();
  Copy copy(kServer, archive);
  Transfer transfer(1);
  std::string errors;
  while (!copy.done()) {
    transfer.Send(&copy, kMessageSize, Fate::kArrived);
    const std::string error = absl::StrCat("tar: message ", errors.size(), "\n");
    transfer.Send(kServer, kStderr, error);
    errors += error;
  }
  transfer.Finish();

  Shown shown = copy.Expected();
  shown.text = errors + shown.text;
  shown.size += errors.size();
  Pipeline pipeline(transfer.session.conn());
  EXPECT_EQ(Lines(pipeline.Run(transfer.Events(&rng))),
            ExpectedLines(transfer.SeenAt(), {}, shown));
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
