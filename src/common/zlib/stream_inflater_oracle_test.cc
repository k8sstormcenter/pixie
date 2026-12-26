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
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/match.h>
#include <absl/strings/substitute.h>

#include "src/common/base/base.h"
#include "src/common/testing/testing.h"
#include "src/common/zlib/stream_inflater.h"

// Compares what the inflater makes of a stream with the bytes that the stream was deflated from,
// for streams that zlib deflated in every way that it can, and for streams that are written bit
// by bit from RFC 1951. Streams that are not valid are compared with what zlib makes of them
// when it is given all of their bytes at once.

namespace px {
namespace zlib {

namespace {

using Format = StreamInflater::Format;

constexpr size_t kNoLimit = std::numeric_limits<size_t>::max();

// The size of the pieces in which the inflater takes its result out of zlib.
constexpr size_t kBlockSize = 16384;

// How far back a match of a deflate stream can reach (RFC 1951, section 3.2.5).
constexpr size_t kWindowSize = 32768;

// How a deflate stream ends where it was flushed without being ended: with a block without
// compression and without bytes, of which these are the last four bytes. The sender of a
// compressed WebSocket message removes them (RFC 7692, section 7.2.1).
constexpr std::string_view kTail("\x00\x00\xff\xff", 4);

constexpr Format kFormats[] = {Format::kRaw, Format::kZlib, Format::kGzip};

// What zlib can be told about how to deflate.
constexpr int kLevels[] = {Z_DEFAULT_COMPRESSION, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
constexpr int kStrategies[] = {Z_DEFAULT_STRATEGY, Z_FILTERED, Z_HUFFMAN_ONLY, Z_RLE, Z_FIXED};
// The size of the window as a power of two. zlib does not deflate a raw stream with a window of
// 256 bytes.
constexpr int kMinWindowBits = 9;
constexpr int kMaxWindowBits = MAX_WBITS;

// The types of the blocks of a deflate stream (RFC 1951, section 3.2.3).
constexpr uint32_t kStoredBlock = 0;
constexpr uint32_t kFixedBlock = 1;
constexpr uint32_t kDynamicBlock = 2;
constexpr uint32_t kReservedBlock = 3;

// The length of a block without compression is written in two bytes (RFC 1951, section 3.2.4).
constexpr size_t kMaxStoredSize = 65535;

// How many bytes one byte of a deflate stream inflates to at most: a match stands for up to 258
// bytes, and takes two bits or more.
constexpr size_t kMaxRatio = 1032;

// The lengths and the distances of matches, and the codes that stand for them (RFC 1951,
// section 3.2.5): the first length or distance of each code, and how many bits follow the code
// to say which of its lengths or distances is meant.
constexpr size_t kMinMatch = 3;
constexpr size_t kMaxMatch = 258;
constexpr uint32_t kEndOfBlock = 256;
constexpr uint32_t kFirstLengthCode = 257;
constexpr size_t kLengthBase[] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                  31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr int kLengthExtraBits[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr size_t kDistanceBase[] = {1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                                    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                                    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr int kDistanceExtraBits[] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                      6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
constexpr int kDistanceCodeBits = 5;

// The flags of the header of a zlib stream (RFC 1950, section 2.2): the method "deflate" with a
// window of 32K, and that the stream needs a dictionary.
constexpr uint8_t kZlibDeflate32K = 0x78;
constexpr uint8_t kZlibDictionary = 0x20;

// The flags of the header of a gzip member (RFC 1952, section 2.3.1).
constexpr uint8_t kGzipHeaderCrc = 0x02;
constexpr uint8_t kGzipExtra = 0x04;
constexpr uint8_t kGzipName = 0x08;
constexpr uint8_t kGzipComment = 0x10;
constexpr uint8_t kGzipAllFlags = 0x1f;

// A source of numbers that gives the same numbers for the same seed wherever it runs, so that a
// case that fails can be run again from its seed.
class Rng {
 public:
  explicit Rng(uint64_t seed) : state_(seed) {}

  // SplitMix64.
  uint64_t Next() {
    uint64_t z = (state_ += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }

  // A number from zero up to the bound, which is not one of them.
  uint64_t Below(uint64_t bound) { return Next() % bound; }

  // A number from the first to the last of the given ones.
  uint64_t Between(uint64_t first, uint64_t last) { return first + Below(last - first + 1); }

  // Bytes that do not deflate.
  std::string Bytes(size_t size) {
    std::string bytes(size, '\0');
    for (char& byte : bytes) {
      byte = static_cast<char>(Next() & 0xff);
    }
    return bytes;
  }

  // Text that deflates well: words of a small vocabulary.
  std::string Text(size_t size) {
    static constexpr std::string_view kWords[] = {"window", "block",    "stream",  "code",
                                                  "length", "distance", "literal", "byte"};
    std::string text;
    while (text.size() < size) {
      text.append(kWords[Below(std::size(kWords))]);
      text.push_back(' ');
    }
    text.resize(size);
    return text;
  }

  // Bytes of one of the kinds: ones that do not deflate, text, one byte many times, or all of
  // these one after the other.
  std::string Any(size_t size) {
    switch (Below(4)) {
      case 0:
        return Bytes(size);
      case 1:
        return Text(size);
      case 2:
        return std::string(size, static_cast<char>('a' + Below(26)));
      default:
        break;
    }
    std::string bytes = Text(size / 3);
    bytes.append(Bytes(size / 3));
    bytes.append(size - bytes.size(), 'z');
    return bytes;
  }

 private:
  uint64_t state_;
};

// Text in which a few letters come much more often than the others, so that zlib writes a block
// with codes of its own for it (RFC 1951, section 3.2.7).
std::string SkewedText(size_t size) {
  constexpr std::string_view kLetters = "eeeeeeeetttttaaaoon ";
  Rng rng(3);
  std::string text;
  for (size_t i = 0; i < size; ++i) {
    text.push_back(kLetters[rng.Below(kLetters.size())]);
  }
  return text;
}

// What zlib is told for a stream of a format with a window of the given size as a power of two:
// a negative number stands for a raw stream, and 16 more than the number for the gzip format.
int WindowBits(Format format, int bits) {
  switch (format) {
    case Format::kRaw:
      return -bits;
    case Format::kGzip:
      return bits + 16;
    case Format::kZlib:
      break;
  }
  return bits;
}

// How zlib is asked to deflate a stream.
struct DeflateOptions {
  int level = Z_DEFAULT_COMPRESSION;
  int strategy = Z_DEFAULT_STRATEGY;
  // The size of the window and the format, as zlib takes them: see WindowBits().
  int window_bits = -MAX_WBITS;
  // What the stream can refer to from its beginning on. A stream in the zlib format says that it
  // needs it, a raw stream does not, and a stream in the gzip format cannot have one.
  std::string dictionary;
};

DeflateOptions OptionsOf(Format format) {
  DeflateOptions options;
  options.window_bits = WindowBits(format, kMaxWindowBits);
  return options;
}

// Deflates the pieces of one stream with zlib.
class Deflater : public NotCopyMoveable {
 public:
  explicit Deflater(const DeflateOptions& options) {
    constexpr int kMemLevel = 8;
    CHECK_EQ(deflateInit2(&zs_, options.level, Z_DEFLATED, options.window_bits, kMemLevel,
                          options.strategy),
             Z_OK);
    if (!options.dictionary.empty()) {
      CHECK_EQ(deflateSetDictionary(&zs_, reinterpret_cast<const Bytef*>(options.dictionary.data()),
                                    options.dictionary.size()),
               Z_OK);
    }
  }

  ~Deflater() { deflateEnd(&zs_); }

  // Deflates the next piece of the stream, and flushes or ends the stream as zlib is told to.
  std::string Deflate(std::string_view in, int flush = Z_SYNC_FLUSH) {
    zs_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs_.avail_in = in.size();

    std::string out;
    char block[kBlockSize];
    while (true) {
      zs_.next_out = reinterpret_cast<Bytef*>(block);
      zs_.avail_out = sizeof(block);
      const int ret = deflate(&zs_, flush);
      // Z_BUF_ERROR says that there was nothing to do.
      CHECK(ret == Z_OK || ret == Z_STREAM_END || ret == Z_BUF_ERROR) << "deflate: " << ret;
      out.append(block, sizeof(block) - zs_.avail_out);
      // zlib is done when it ends the stream, or when it leaves room in the block.
      if (flush == Z_FINISH ? ret == Z_STREAM_END : zs_.avail_out != 0) {
        break;
      }
    }
    return out;
  }

 private:
  z_stream zs_ = {};
};

// A whole stream: deflated, and ended. The last block of a raw stream that is ended is marked
// as the last one.
std::string Deflated(std::string_view plain, const DeflateOptions& options) {
  return Deflater(options).Deflate(plain, Z_FINISH);
}

// Writes a raw deflate stream bit by bit (RFC 1951), with nothing of zlib, and keeps what the
// stream inflates to.
class BlockWriter {
 public:
  BlockWriter() = default;

  // A writer of a stream that goes on after the given text, which its matches can reach.
  explicit BlockWriter(std::string_view history) : text_(history), history_size_(history.size()) {}

  // The bytes of the stream, and what they inflate to.
  const std::string& bytes() const { return bytes_; }
  std::string plain() const { return text_.substr(history_size_); }
  size_t plain_size() const { return text_.size() - history_size_; }

  // Bits of a value, the lowest one first, which is how all but the codes are written (RFC
  // 1951, section 3.1.1).
  void Bits(uint32_t value, int count) {
    for (int i = 0; i < count; ++i) {
      PutBit((value >> i) & 1);
    }
  }

  // A Huffman code, the highest bit first.
  void Code(uint32_t code, int count) {
    for (int i = count - 1; i >= 0; --i) {
      PutBit((code >> i) & 1);
    }
  }

  // Goes on at the next byte.
  void Align() { bit_ = 0; }

  // The three bits that a block begins with (RFC 1951, section 3.2.3).
  void BlockHeader(bool last, uint32_t type) {
    last_block_ = last;
    Bits(last ? 1 : 0, 1);
    Bits(type, 2);
  }

  // A block without compression (RFC 1951, section 3.2.4).
  void Stored(std::string_view data, bool last = false) {
    CHECK_LE(data.size(), kMaxStoredSize);
    const uint32_t size = static_cast<uint32_t>(data.size());
    BlockHeader(last, kStoredBlock);
    Align();
    Bits(size, 16);
    Bits(~size & 0xffff, 16);
    bytes_.append(data);
    text_.append(data);
  }

  // Begins a block with the fixed codes (RFC 1951, section 3.2.6).
  void BeginFixed(bool last = false) { BlockHeader(last, kFixedBlock); }

  // The fixed code of a literal, of the end of a block, or of the length of a match.
  void LiteralOrLength(uint32_t value) {
    if (value <= 143) {
      Code(0x30 + value, 8);
    } else if (value <= 255) {
      Code(0x190 + value - 144, 9);
    } else if (value <= 279) {
      Code(value - 256, 7);
    } else {
      Code(0xc0 + value - 280, 8);
    }
  }

  // The fixed codes of a match, without what the match stands for.
  void LengthAndDistance(size_t length, size_t distance) {
    CHECK_GE(length, kMinMatch);
    CHECK_LE(length, kMaxMatch);
    CHECK_GE(distance, 1U);
    CHECK_LE(distance, kWindowSize);
    size_t l = std::size(kLengthBase) - 1;
    while (kLengthBase[l] > length) {
      --l;
    }
    LiteralOrLength(kFirstLengthCode + static_cast<uint32_t>(l));
    Bits(static_cast<uint32_t>(length - kLengthBase[l]), kLengthExtraBits[l]);
    size_t d = std::size(kDistanceBase) - 1;
    while (kDistanceBase[d] > distance) {
      --d;
    }
    Code(static_cast<uint32_t>(d), kDistanceCodeBits);
    Bits(static_cast<uint32_t>(distance - kDistanceBase[d]), kDistanceExtraBits[d]);
  }

  void Literal(uint8_t value) {
    LiteralOrLength(value);
    text_.push_back(static_cast<char>(value));
  }

  void Literals(std::string_view data) {
    for (const char value : data) {
      Literal(static_cast<uint8_t>(value));
    }
  }

  // A match: as many bytes as the length says, once more, from as far back as the distance
  // says. A match that reaches back beyond the beginning of the text stands for nothing.
  void Match(size_t length, size_t distance) {
    LengthAndDistance(length, distance);
    if (distance > text_.size()) {
      return;
    }
    for (size_t i = 0; i < length; ++i) {
      text_.push_back(text_[text_.size() - distance]);
    }
  }

  // Ends a block with codes. A block that is marked as the last one is followed by bits that
  // fill its last byte (RFC 7692, section 7.2.1).
  void EndBlock() {
    LiteralOrLength(kEndOfBlock);
    if (last_block_) {
      Align();
    }
  }

  // Flushes the stream as a sender of compressed WebSocket messages does: with a block without
  // compression and without bytes, of which only the header is written (RFC 7692, section
  // 7.2.1). The four bytes that are left out are kTail.
  void Flush() {
    BlockHeader(false, kStoredBlock);
    Align();
  }

 private:
  void PutBit(uint32_t bit) {
    if (bit_ == 0) {
      bytes_.push_back('\0');
    }
    if (bit != 0) {
      bytes_.back() = static_cast<char>(static_cast<uint8_t>(bytes_.back()) | (1U << bit_));
    }
    bit_ = (bit_ + 1) % 8;
  }

  std::string bytes_;
  // The text before the stream, and what the stream inflates to.
  std::string text_;
  size_t history_size_ = 0;
  // How many bits of the last byte are written, and whether the block that is being written is
  // marked as the last one.
  int bit_ = 0;
  bool last_block_ = false;
};

std::string BigEndian32(uint32_t value) {
  std::string bytes;
  for (int shift = 24; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<char>((value >> shift) & 0xff));
  }
  return bytes;
}

std::string LittleEndian(uint32_t value, size_t size) {
  std::string bytes;
  for (size_t i = 0; i < size; ++i) {
    bytes.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
  }
  return bytes;
}

uint32_t Adler32(std::string_view data) {
  const uLong empty = adler32(0, Z_NULL, 0);
  return static_cast<uint32_t>(
      adler32(empty, reinterpret_cast<const Bytef*>(data.data()), data.size()));
}

uint32_t Crc32(std::string_view data) {
  const uLong empty = crc32(0, Z_NULL, 0);
  return static_cast<uint32_t>(
      crc32(empty, reinterpret_cast<const Bytef*>(data.data()), data.size()));
}

// The two bytes that a zlib stream begins with (RFC 1950, section 2.2), with the check bits
// that make them a multiple of 31.
std::string ZlibHeader(uint8_t method_and_window, uint8_t flags) {
  const uint32_t remainder = (method_and_window * 256U + flags) % 31;
  const uint32_t check_bits = remainder == 0 ? 0 : 31 - remainder;
  std::string header;
  header.push_back(static_cast<char>(method_and_window));
  header.push_back(static_cast<char>(flags + check_bits));
  return header;
}

// A zlib stream around a raw stream (RFC 1950, section 2.2): the header, the identifier of the
// dictionary if the raw stream was deflated with one, the raw stream, and the checksum of what
// it inflates to.
std::string ZlibStream(std::string_view raw, std::string_view plain,
                       std::string_view dictionary = {}) {
  std::string stream = ZlibHeader(kZlibDeflate32K, dictionary.empty() ? 0 : kZlibDictionary);
  if (!dictionary.empty()) {
    stream.append(BigEndian32(Adler32(dictionary)));
  }
  stream.append(raw);
  stream.append(BigEndian32(Adler32(plain)));
  return stream;
}

// The header of a gzip member (RFC 1952, section 2.3), with the fields that the flags ask for.
std::string GzipHeader(uint8_t flags) {
  std::string header("\x1f\x8b\x08", 3);
  header.push_back(static_cast<char>(flags));
  // When the text was last changed, flags of the method, and the operating system, which is
  // not known.
  header.append("\x01\x02\x03\x04\x00\xff", 6);
  if (flags & kGzipExtra) {
    constexpr std::string_view kExtra = "an extra field";
    header.append(LittleEndian(kExtra.size(), 2));
    header.append(kExtra);
  }
  if (flags & kGzipName) {
    header.append("name.txt");
    header.push_back('\0');
  }
  if (flags & kGzipComment) {
    header.append("a comment");
    header.push_back('\0');
  }
  if (flags & kGzipHeaderCrc) {
    header.append(LittleEndian(Crc32(header) & 0xffff, 2));
  }
  return header;
}

// A gzip member around a raw stream (RFC 1952, section 2.3): the header, the raw stream, and
// the checksum and the size of what it inflates to.
std::string GzipMember(std::string_view raw, std::string_view plain, uint8_t flags) {
  std::string member = GzipHeader(flags);
  member.append(raw);
  member.append(LittleEndian(Crc32(plain), 4));
  member.append(LittleEndian(plain.size(), 4));
  return member;
}

// The type of the first block of a raw stream.
uint32_t BlockType(std::string_view raw) { return (static_cast<uint8_t>(raw[0]) >> 1) & 0x3; }

// A stream, what it inflates to, and how it is inflated.
struct Stream {
  std::string name;
  Format format = Format::kRaw;
  std::string dictionary;
  std::string bytes;
  std::string plain;
  // Whether the stream says that it ends with its last byte.
  bool ends = false;
};

Stream MakeStream(std::string_view name, Format format, std::string bytes, std::string_view plain,
                  bool ends, std::string_view dictionary = {}) {
  Stream stream;
  stream.name = std::string(name);
  stream.format = format;
  stream.dictionary = std::string(dictionary);
  stream.bytes = std::move(bytes);
  stream.plain = std::string(plain);
  stream.ends = ends;
  return stream;
}

// Short streams of every kind: of each format, with blocks of each type, flushed and ended,
// with and without a dictionary, and with and without the fields that a header can have.
std::vector<Stream> ShortStreams() {
  constexpr std::string_view kWords = "a stream of a few words, and a few words more";
  constexpr std::string_view kDictionary = "words that a few streams begin with";
  std::vector<Stream> streams;

  DeflateOptions stored;
  stored.level = 0;
  streams.push_back(MakeStream("raw, without compression", Format::kRaw,
                               Deflater(stored).Deflate(kWords), kWords, false));
  CHECK_EQ(BlockType(streams.back().bytes), kStoredBlock);

  DeflateOptions fixed;
  fixed.strategy = Z_FIXED;
  streams.push_back(
      MakeStream("raw, fixed codes", Format::kRaw, Deflater(fixed).Deflate(kWords), kWords, false));
  CHECK_EQ(BlockType(streams.back().bytes), kFixedBlock);

  const std::string skewed = SkewedText(200);
  streams.push_back(MakeStream("raw, codes of its own", Format::kRaw,
                               Deflater(DeflateOptions()).Deflate(skewed), skewed, false));
  CHECK_EQ(BlockType(streams.back().bytes), kDynamicBlock);

  streams.push_back(
      MakeStream("raw, ended", Format::kRaw, Deflated(kWords, DeflateOptions()), kWords, false));

  // Blocks of each type that zlib does not write this way: a match that overlaps what it
  // writes, blocks that are marked as the last one in the middle, and a match across them.
  BlockWriter writer;
  writer.Stored("Hello, ");
  writer.BeginFixed(true);
  writer.Literals("hello");
  writer.Match(9, 2);
  writer.EndBlock();
  writer.Stored(" and ", true);
  writer.BeginFixed();
  writer.Match(12, 26);
  writer.EndBlock();
  writer.Flush();
  streams.push_back(MakeStream("raw, written by hand", Format::kRaw,
                               writer.bytes() + std::string(kTail), writer.plain(), false));

  streams.push_back(
      MakeStream("zlib", Format::kZlib, Deflated(kWords, OptionsOf(Format::kZlib)), kWords, true));
  streams.push_back(MakeStream("zlib, flushed", Format::kZlib,
                               Deflater(OptionsOf(Format::kZlib)).Deflate(kWords), kWords, false));

  DeflateOptions with_dictionary = OptionsOf(Format::kZlib);
  with_dictionary.dictionary = std::string(kDictionary);
  streams.push_back(MakeStream("zlib, with a dictionary", Format::kZlib,
                               Deflated(kWords, with_dictionary), kWords, true, kDictionary));

  // The same, with the stream around the deflated bytes written by hand.
  DeflateOptions raw_with_dictionary;
  raw_with_dictionary.dictionary = std::string(kDictionary);
  streams.push_back(
      MakeStream("zlib, with a dictionary, by hand", Format::kZlib,
                 ZlibStream(Deflated(kWords, raw_with_dictionary), kWords, kDictionary), kWords,
                 true, kDictionary));

  streams.push_back(
      MakeStream("gzip", Format::kGzip, Deflated(kWords, OptionsOf(Format::kGzip)), kWords, true));
  streams.push_back(MakeStream(
      "gzip, all fields of the header", Format::kGzip,
      GzipMember(Deflated(kWords, DeflateOptions()), kWords, kGzipAllFlags), kWords, true));
  return streams;
}

// Whether the bytes are the expected ones. There can be many of them, so that what is said of a
// difference is where it is, and not what the bytes are.
::testing::AssertionResult SameBytes(std::string_view actual, std::string_view expected) {
  if (actual == expected) {
    return ::testing::AssertionSuccess();
  }
  const size_t common = std::min(actual.size(), expected.size());
  size_t first = 0;
  while (first < common && actual[first] == expected[first]) {
    ++first;
  }
  return ::testing::AssertionFailure() << actual.size() << " bytes, expected " << expected.size()
                                       << "; the first difference is at byte " << first;
}

// Inflates the pieces of a stream one after the other, and says whether each of them was
// inflated, and whether the inflater said how many bytes it added. A piece without bytes that
// comes after the end of the stream is left out: nothing is inflated after the end.
::testing::AssertionResult InflateAll(StreamInflater* inflater,
                                      const std::vector<std::string_view>& pieces,
                                      std::string* out) {
  for (size_t i = 0; i < pieces.size(); ++i) {
    if (inflater->ended() && pieces[i].empty()) {
      continue;
    }
    const size_t size_before = out->size();
    const StatusOr<size_t> size = inflater->Inflate(pieces[i], kNoLimit, kNoLimit, out);
    if (!size.ok()) {
      return ::testing::AssertionFailure()
             << "piece " << i << " of " << pieces.size() << ": " << size.msg();
    }
    if (size.ValueOrDie() != out->size() - size_before) {
      return ::testing::AssertionFailure()
             << "piece " << i << " of " << pieces.size() << ": " << size.ValueOrDie()
             << " bytes inflated, " << out->size() - size_before << " bytes added";
    }
  }
  return ::testing::AssertionSuccess();
}

// Whether a piece was inflated, and to the given number of bytes.
::testing::AssertionResult InflatedTo(const StatusOr<size_t>& inflated, size_t size) {
  if (!inflated.ok()) {
    return ::testing::AssertionFailure() << inflated.msg();
  }
  if (inflated.ValueOrDie() != size) {
    return ::testing::AssertionFailure()
           << inflated.ValueOrDie() << " bytes inflated, expected " << size;
  }
  return ::testing::AssertionSuccess();
}

// What zlib makes of bytes that it is given all at once, with room for all that they inflate
// to.
struct Reference {
  // Whether the bytes are the beginning of a stream, or all of one.
  bool valid = false;
  // Whether a stream ended among the bytes, and how many of the bytes zlib read up to there.
  bool ended = false;
  size_t consumed = 0;
  std::string out;
};

Reference ReferenceInflate(Format format, std::string_view bytes, std::string_view dictionary) {
  constexpr size_t kMaxSize = 256 * 1024;
  CHECK_LT(bytes.size(), kMaxSize / kMaxRatio);

  z_stream zs = {};
  CHECK_EQ(inflateInit2(&zs, WindowBits(format, kMaxWindowBits)), Z_OK);
  Reference reference;
  reference.out.resize(kMaxSize);
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(bytes.data()));
  zs.avail_in = bytes.size();
  zs.next_out = reinterpret_cast<Bytef*>(reference.out.data());
  zs.avail_out = reference.out.size();

  int ret = inflate(&zs, Z_NO_FLUSH);
  if (ret == Z_NEED_DICT && !dictionary.empty() &&
      inflateSetDictionary(&zs, reinterpret_cast<const Bytef*>(dictionary.data()),
                           dictionary.size()) == Z_OK) {
    ret = inflate(&zs, Z_NO_FLUSH);
  }
  CHECK_NE(zs.avail_out, 0U);
  // Z_BUF_ERROR says that there was nothing to do, as with no bytes at all.
  reference.valid = ret == Z_OK || ret == Z_STREAM_END || ret == Z_BUF_ERROR;
  reference.ended = ret == Z_STREAM_END;
  reference.consumed = bytes.size() - zs.avail_in;
  reference.out.resize(reference.out.size() - zs.avail_out);
  inflateEnd(&zs);
  return reference;
}

std::string FlipBit(std::string_view bytes, size_t bit) {
  std::string flipped(bytes);
  flipped[bit / 8] = static_cast<char>(static_cast<uint8_t>(flipped[bit / 8]) ^ (1U << (bit % 8)));
  return flipped;
}

// The sizes around which the limits of the inflater are tried: nothing, one byte, and the sizes
// around the one of the blocks in which the inflater takes its result out of zlib, and around
// multiples of it.
std::vector<size_t> BoundarySizes() {
  return {0,
          1,
          2,
          kBlockSize - 1,
          kBlockSize,
          kBlockSize + 1,
          2 * kBlockSize - 1,
          2 * kBlockSize,
          2 * kBlockSize + 1,
          3 * kBlockSize,
          50000};
}

TEST(StreamInflaterOracleTest, TheWriterOfBlocksWritesTheExamplesOfTheRfc) {
  // RFC 7692, section 7.2.3.1: "Hello" in one block with the fixed codes, flushed.
  BlockWriter hello;
  hello.BeginFixed();
  hello.Literals("Hello");
  hello.EndBlock();
  hello.Flush();
  EXPECT_EQ(hello.bytes(), std::string("\xf2\x48\xcd\xc9\xc9\x07\x00", 7));
  EXPECT_EQ(hello.plain(), "Hello");

  // Section 7.2.3.2: "Hello" once more, as a match with the first one.
  BlockWriter again("Hello");
  again.BeginFixed();
  again.Literal('H');
  again.Match(4, 5);
  again.EndBlock();
  again.Flush();
  EXPECT_EQ(again.bytes(), std::string("\xf2\x00\x11\x00\x00", 5));
  EXPECT_EQ(again.plain(), "Hello");

  // Section 7.2.3.3: a block without compression.
  BlockWriter stored;
  stored.Stored("Hello");
  stored.Flush();
  EXPECT_EQ(stored.bytes(), std::string("\x00\x05\x00\xfa\xff\x48\x65\x6c\x6c\x6f\x00", 11));
  EXPECT_EQ(stored.plain(), "Hello");

  // Section 7.2.3.4: a block that is marked as the last one, and the header of an empty block
  // after it.
  BlockWriter last;
  last.BeginFixed(true);
  last.Literals("Hello");
  last.EndBlock();
  last.Flush();
  EXPECT_EQ(last.bytes(), std::string("\xf3\x48\xcd\xc9\xc9\x07\x00\x00", 8));
  EXPECT_EQ(last.plain(), "Hello");

  // Section 7.2.3.5: two blocks with a flush between them.
  BlockWriter two;
  two.BeginFixed();
  two.Literals("He");
  two.EndBlock();
  two.Flush();
  const std::string first_block = two.bytes() + std::string(kTail);
  BlockWriter rest;
  rest.BeginFixed();
  rest.Literals("llo");
  rest.EndBlock();
  rest.Flush();
  EXPECT_EQ(first_block + rest.bytes(),
            std::string("\xf2\x48\x05\x00\x00\x00\xff\xff\xca\xc9\xc9\x07\x00", 13));
}

TEST(StreamInflaterOracleTest, InflatesAStreamWhateverWayItWasDeflated) {
  Rng rng(1);
  const std::pair<std::string_view, std::string> kPlains[] = {
      {"nothing", ""},
      {"one byte", "x"},
      {"text", rng.Text(1000)},
      {"bytes", rng.Bytes(1000)},
      {"a run", std::string(5000, 'r')},
      {"text that is longer than the window", rng.Text(70000)},
      {"bytes that are longer than the window", rng.Bytes(40000)},
  };

  for (const Format format : kFormats) {
    for (const int level : kLevels) {
      for (const int strategy : kStrategies) {
        for (int bits = kMinWindowBits; bits <= kMaxWindowBits; ++bits) {
          DeflateOptions options;
          options.level = level;
          options.strategy = strategy;
          options.window_bits = WindowBits(format, bits);
          for (const auto& [name, plain] : kPlains) {
            // A stream that is flushed goes on, and one that is finished ends.
            for (const int flush : {Z_SYNC_FLUSH, Z_FINISH}) {
              const std::string what = absl::Substitute(
                  "$0, level $1, strategy $2, window bits $3, flush $4: $5",
                  magic_enum::enum_name(format), level, strategy, bits, flush, name);
              const std::string stream = Deflater(options).Deflate(plain, flush);

              StreamInflater inflater(format);
              std::string out;
              const StatusOr<size_t> size = inflater.Inflate(stream, kNoLimit, kNoLimit, &out);
              ASSERT_OK(size) << what;
              ASSERT_EQ(size.ValueOrDie(), plain.size()) << what;
              ASSERT_TRUE(SameBytes(out, plain)) << what;
              ASSERT_EQ(inflater.ended(), format != Format::kRaw && flush == Z_FINISH) << what;
            }
          }
        }
      }
    }
  }
}

TEST(StreamInflaterOracleTest, EverySplitInTwoGivesTheSameBytes) {
  for (const Stream& stream : ShortStreams()) {
    const std::string_view bytes = stream.bytes;
    for (size_t cut = 0; cut <= bytes.size(); ++cut) {
      const std::string what = absl::Substitute("$0, cut at $1", stream.name, cut);
      StreamInflater inflater(stream.format, stream.dictionary);
      std::string out;

      // The beginning of a stream is inflated as far as it goes: to the beginning of the text.
      // Only the last byte of a stream that ends tells of its end.
      const StatusOr<size_t> first =
          inflater.Inflate(bytes.substr(0, cut), kNoLimit, kNoLimit, &out);
      ASSERT_OK(first) << what;
      ASSERT_EQ(first.ValueOrDie(), out.size()) << what;
      ASSERT_TRUE(absl::StartsWith(stream.plain, out)) << what;
      ASSERT_EQ(inflater.ended(), stream.ends && cut == bytes.size()) << what;

      ASSERT_TRUE(InflateAll(&inflater, {bytes.substr(cut)}, &out)) << what;
      ASSERT_TRUE(SameBytes(out, stream.plain)) << what;
      ASSERT_EQ(inflater.ended(), stream.ends) << what;
    }
  }
}

TEST(StreamInflaterOracleTest, EverySplitInThreeGivesTheSameBytes) {
  for (const Stream& stream : ShortStreams()) {
    const std::string_view bytes = stream.bytes;
    // One inflater for all the splits, which starts each of them anew.
    StreamInflater inflater(stream.format, stream.dictionary);
    for (size_t first = 0; first <= bytes.size(); ++first) {
      for (size_t second = first; second <= bytes.size(); ++second) {
        const std::string what =
            absl::Substitute("$0, cut at $1 and $2", stream.name, first, second);
        inflater.Reset();
        std::string out;
        ASSERT_TRUE(InflateAll(
            &inflater,
            {bytes.substr(0, first), bytes.substr(first, second - first), bytes.substr(second)},
            &out))
            << what;
        ASSERT_TRUE(SameBytes(out, stream.plain)) << what;
        ASSERT_EQ(inflater.ended(), stream.ends) << what;
      }
    }
  }
}

TEST(StreamInflaterOracleTest, PiecesWithoutBytesChangeNothing) {
  for (const Stream& stream : ShortStreams()) {
    const std::string_view bytes = stream.bytes;
    StreamInflater inflater(stream.format, stream.dictionary);
    std::string out;

    // A piece without bytes before each byte of the stream: one that points nowhere, and one
    // that points at the stream.
    for (size_t i = 0; i < bytes.size(); ++i) {
      const std::string what = absl::Substitute("$0, byte $1", stream.name, i);
      const size_t size_before = out.size();
      ASSERT_TRUE(InflatedTo(inflater.Inflate(std::string_view(), kNoLimit, kNoLimit, &out), 0))
          << what;
      ASSERT_TRUE(InflatedTo(inflater.Inflate(bytes.substr(i, 0), kNoLimit, kNoLimit, &out), 0))
          << what;
      ASSERT_EQ(out.size(), size_before) << what;
      ASSERT_FALSE(inflater.ended()) << what;
      ASSERT_TRUE(InflateAll(&inflater, {bytes.substr(i, 1)}, &out)) << what;
    }
    EXPECT_TRUE(SameBytes(out, stream.plain)) << stream.name;
    EXPECT_EQ(inflater.ended(), stream.ends) << stream.name;

    // A stream that has not ended takes a piece without bytes at its end, too.
    if (!stream.ends) {
      EXPECT_TRUE(InflatedTo(inflater.Inflate(std::string_view(), kNoLimit, kNoLimit, &out), 0))
          << stream.name;
      EXPECT_TRUE(SameBytes(out, stream.plain)) << stream.name;
    }
  }
}

TEST(StreamInflaterOracleTest, RandomSplitsOfLongStreamsGiveTheSameBytes) {
  constexpr uint64_t kSeeds = 300;
  // The ways in which zlib is asked to go on after a part of a stream. Not all of them write all
  // of the part right away.
  constexpr int kFlushes[] = {Z_NO_FLUSH, Z_PARTIAL_FLUSH, Z_SYNC_FLUSH, Z_FULL_FLUSH, Z_BLOCK};

  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    const Format format = kFormats[rng.Below(std::size(kFormats))];
    DeflateOptions options;
    options.level = kLevels[rng.Below(std::size(kLevels))];
    options.strategy = kStrategies[rng.Below(std::size(kStrategies))];
    const int bits = static_cast<int>(rng.Between(kMinWindowBits, kMaxWindowBits));
    options.window_bits = WindowBits(format, bits);
    const bool ends = rng.Below(2) == 0;
    const std::string what = absl::Substitute(
        "seed $0: $1, level $2, strategy $3, window bits $4, ends $5", seed,
        magic_enum::enum_name(format), options.level, options.strategy, bits, ends);

    // A stream of several parts.
    Deflater deflater(options);
    std::string plain;
    std::string bytes;
    const size_t parts = rng.Between(1, 6);
    for (size_t i = 0; i < parts; ++i) {
      const std::string part = rng.Any(rng.Between(0, 60000));
      int flush = kFlushes[rng.Below(std::size(kFlushes))];
      if (i + 1 == parts) {
        flush = ends ? Z_FINISH : Z_SYNC_FLUSH;
      }
      bytes.append(deflater.Deflate(part, flush));
      plain.append(part);
    }

    // Pieces of up to a size that is one byte for some of the seeds, among them pieces without
    // bytes.
    StreamInflater inflater(format);
    std::string out;
    size_t total = 0;
    const size_t max_piece = seed % 10 == 0 ? 1 : rng.Between(1, 5000);
    size_t pos = 0;
    while (pos < bytes.size()) {
      const size_t size = std::min<size_t>(rng.Below(max_piece + 1), bytes.size() - pos);
      const StatusOr<size_t> inflated =
          inflater.Inflate(std::string_view(bytes).substr(pos, size), kNoLimit, kNoLimit, &out);
      ASSERT_OK(inflated) << what << ", piece at " << pos;
      total += inflated.ValueOrDie();
      ASSERT_EQ(out.size(), total) << what << ", piece at " << pos;
      pos += size;
    }
    ASSERT_EQ(total, plain.size()) << what;
    ASSERT_TRUE(SameBytes(out, plain)) << what;
    ASSERT_EQ(inflater.ended(), ends && format != Format::kRaw) << what;
  }
}

TEST(StreamInflaterOracleTest, APieceMayInflateToMaxSizeAndNotToMore) {
  Rng rng(7);
  for (const Format format : kFormats) {
    for (const size_t size : BoundarySizes()) {
      const std::string plain = rng.Text(size);
      const std::string stream = Deflated(plain, OptionsOf(format));

      std::vector<size_t> limits = BoundarySizes();
      limits.push_back(size + 1);
      limits.push_back(size + kBlockSize);
      limits.push_back(kNoLimit);
      if (size > 0) {
        limits.push_back(size - 1);
      }
      for (const size_t max_size : limits) {
        // What is kept is limited on its own.
        for (const size_t room : {size_t{0}, size_t{1}, kBlockSize, kNoLimit}) {
          const std::string what =
              absl::Substitute("$0: $1 bytes, at most $2, room for $3",
                               magic_enum::enum_name(format), size, max_size, room);
          StreamInflater inflater(format);
          std::string out;
          const StatusOr<size_t> inflated = inflater.Inflate(stream, max_size, room, &out);
          if (size <= max_size) {
            ASSERT_OK(inflated) << what;
            ASSERT_EQ(inflated.ValueOrDie(), size) << what;
            ASSERT_TRUE(SameBytes(out, plain.substr(0, room))) << what;
            continue;
          }

          // What was kept before the inflater gave up is the beginning of the text, and no more
          // of it than the piece may inflate to.
          ASSERT_NOT_OK(inflated) << what;
          ASSERT_LE(out.size(), std::min(max_size, room)) << what;
          ASSERT_TRUE(absl::StartsWith(plain, out)) << what;
          ASSERT_FALSE(inflater.ended()) << what;

          // Nothing is inflated after that, until the inflater starts anew.
          const size_t kept = out.size();
          ASSERT_NOT_OK(inflater.Inflate(stream, kNoLimit, kNoLimit, &out)) << what;
          ASSERT_EQ(out.size(), kept) << what;
          inflater.Reset();
          out.clear();
          ASSERT_TRUE(InflateAll(&inflater, {stream}, &out)) << what;
          ASSERT_TRUE(SameBytes(out, plain)) << what;
        }
      }
    }
  }
}

TEST(StreamInflaterOracleTest, MaxSizeIsThatOfOnePiece) {
  Rng rng(8);
  const std::string first = rng.Text(1000);
  const std::string second = rng.Text(1000);
  Deflater deflater{DeflateOptions()};
  const std::string first_bytes = deflater.Deflate(first);
  const std::string second_bytes = deflater.Deflate(second);
  const std::string third_bytes = deflater.Deflate(first);

  StreamInflater inflater(Format::kRaw);
  std::string out;
  EXPECT_TRUE(InflatedTo(inflater.Inflate(first_bytes, 1000, kNoLimit, &out), 1000));
  // What the pieces before it inflated to does not count for a piece.
  EXPECT_TRUE(InflatedTo(inflater.Inflate(second_bytes, 1000, kNoLimit, &out), 1000));
  EXPECT_TRUE(SameBytes(out, first + second));
  EXPECT_NOT_OK(inflater.Inflate(third_bytes, 999, kNoLimit, &out));
  EXPECT_LE(out.size(), 2999U);
}

TEST(StreamInflaterOracleTest, KeepsAsMuchAsThereIsRoomFor) {
  Rng rng(9);
  for (const Format format : kFormats) {
    for (const size_t size : BoundarySizes()) {
      const std::string plain = rng.Text(size);
      const std::string stream = Deflated(plain, OptionsOf(format));

      std::vector<size_t> rooms = BoundarySizes();
      rooms.push_back(size + 1);
      rooms.push_back(kNoLimit);
      if (size > 0) {
        rooms.push_back(size - 1);
      }
      for (const size_t room : rooms) {
        const std::string what = absl::Substitute("$0: $1 bytes, room for $2",
                                                  magic_enum::enum_name(format), size, room);
        StreamInflater inflater(format);
        // What is there stays.
        std::string out = "kept";
        const StatusOr<size_t> inflated = inflater.Inflate(stream, kNoLimit, room, &out);
        ASSERT_OK(inflated) << what;
        ASSERT_EQ(inflated.ValueOrDie(), size) << what;
        ASSERT_TRUE(SameBytes(out, "kept" + plain.substr(0, room))) << what;
        ASSERT_EQ(inflater.ended(), format != Format::kRaw) << what;
      }
    }
  }
}

TEST(StreamInflaterOracleTest, WhatIsNotKeptIsStillPartOfTheStream) {
  Rng rng(10);
  // The second message is the first one once more, which zlib writes as matches with the first.
  const std::string message = rng.Bytes(20000);
  for (const size_t room : {size_t{0}, size_t{1}, size_t{100}, kBlockSize, size_t{20000}}) {
    Deflater deflater{DeflateOptions()};
    const std::string first = deflater.Deflate(message);
    const std::string second = deflater.Deflate(message);
    ASSERT_LT(second.size(), message.size() / 10);

    StreamInflater inflater(Format::kRaw);
    std::string out;
    ASSERT_TRUE(InflatedTo(inflater.Inflate(first, kNoLimit, room, &out), message.size())) << room;
    ASSERT_TRUE(SameBytes(out, message.substr(0, room))) << room;

    out.clear();
    ASSERT_TRUE(InflatedTo(inflater.Inflate(second, kNoLimit, kNoLimit, &out), message.size()))
        << room;
    ASSERT_TRUE(SameBytes(out, message)) << room;
  }
}

TEST(StreamInflaterOracleTest, ResetStartsANewStreamInEveryState) {
  for (const Stream& stream : ShortStreams()) {
    // What the inflater was given before: every beginning of the stream, the stream twice, and
    // bytes that are no stream of any format.
    std::vector<std::string> before;
    for (size_t size = 0; size <= stream.bytes.size(); ++size) {
      before.push_back(stream.bytes.substr(0, size));
    }
    before.push_back(stream.bytes + stream.bytes);
    before.push_back(std::string(16, '\xff'));

    for (size_t i = 0; i < before.size(); ++i) {
      const std::string what = absl::Substitute("$0, state $1", stream.name, i);
      StreamInflater inflater(stream.format, stream.dictionary);
      std::string out;
      // Whether this is inflated does not matter here.
      PX_UNUSED(inflater.Inflate(before[i], kNoLimit, kNoLimit, &out));

      inflater.Reset();
      ASSERT_FALSE(inflater.ended()) << what;
      out.clear();
      ASSERT_TRUE(InflateAll(&inflater, {stream.bytes}, &out)) << what;
      ASSERT_TRUE(SameBytes(out, stream.plain)) << what;
      ASSERT_EQ(inflater.ended(), stream.ends) << what;

      // And once more, after two calls with nothing in between.
      inflater.Reset();
      inflater.Reset();
      ASSERT_FALSE(inflater.ended()) << what;
      out.clear();
      ASSERT_TRUE(InflateAll(&inflater, {stream.bytes}, &out)) << what;
      ASSERT_TRUE(SameBytes(out, stream.plain)) << what;
    }
  }
}

TEST(StreamInflaterOracleTest, ResetForgetsTheWindow) {
  BlockWriter writer;
  writer.Stored("Hello");
  const size_t first_size = writer.bytes().size();
  writer.BeginFixed();
  writer.Match(5, 5);
  writer.EndBlock();
  writer.Flush();
  const std::string_view bytes = writer.bytes();

  StreamInflater inflater(Format::kRaw);
  std::string out;
  ASSERT_TRUE(InflateAll(&inflater, {bytes.substr(0, first_size), bytes.substr(first_size)}, &out));
  EXPECT_EQ(out, "HelloHello");

  inflater.Reset();
  out.clear();
  ASSERT_TRUE(InflateAll(&inflater, {bytes.substr(0, first_size)}, &out));
  inflater.Reset();
  // The match reaches back to before the beginning of the new stream.
  EXPECT_NOT_OK(inflater.Inflate(bytes.substr(first_size), kNoLimit, kNoLimit, &out));
  EXPECT_EQ(out, "Hello");
}

TEST(StreamInflaterOracleTest, NothingIsInflatedAfterTheEndOfAStream) {
  for (const Stream& stream : ShortStreams()) {
    if (!stream.ends) {
      continue;
    }
    StreamInflater inflater(stream.format, stream.dictionary);
    std::string out;
    ASSERT_TRUE(InflateAll(&inflater, {stream.bytes}, &out)) << stream.name;
    ASSERT_TRUE(inflater.ended()) << stream.name;

    // Neither a stream, nor bytes that are none, nor one byte, nor no bytes at all.
    for (const std::string_view more :
         {std::string_view(stream.bytes), kTail, std::string_view("\x00", 1), std::string_view()}) {
      EXPECT_NOT_OK(inflater.Inflate(more, kNoLimit, kNoLimit, &out)) << stream.name;
      EXPECT_TRUE(inflater.ended()) << stream.name;
      EXPECT_TRUE(SameBytes(out, stream.plain)) << stream.name;
    }

    inflater.Reset();
    EXPECT_FALSE(inflater.ended()) << stream.name;
    ASSERT_TRUE(InflateAll(&inflater, {stream.bytes}, &out)) << stream.name;
    EXPECT_TRUE(SameBytes(out, stream.plain + stream.plain)) << stream.name;
  }
}

TEST(StreamInflaterOracleTest, BytesAfterTheEndOfAStreamAreAnError) {
  for (const Stream& stream : ShortStreams()) {
    if (!stream.ends) {
      continue;
    }
    // One more byte, bytes that are not part of the stream (RFC 1950, section 2.2), and a second
    // stream, as a gzip file can hold several members (RFC 1952, section 2.2): the inflater
    // reads one stream, and does not pass over what follows it.
    for (const std::string& more :
         {std::string(1, '\0'), std::string("not a part of the stream"), stream.bytes}) {
      const std::string bytes = stream.bytes + more;
      // The bytes in two pieces, cut at every place: the end of the stream is in the first piece
      // with bytes after it, or it is the end of the first piece, or it is in the second piece.
      for (size_t cut = 0; cut <= bytes.size(); ++cut) {
        const std::string what = absl::Substitute("$0, $1 bytes after its end, cut at $2",
                                                  stream.name, more.size(), cut);
        const bool ends_with_the_first_piece = cut == stream.bytes.size();
        StreamInflater inflater(stream.format, stream.dictionary);
        std::string out;
        const StatusOr<size_t> first =
            inflater.Inflate(std::string_view(bytes).substr(0, cut), kNoLimit, kNoLimit, &out);
        if (cut <= stream.bytes.size()) {
          ASSERT_OK(first) << what;
          ASSERT_EQ(inflater.ended(), ends_with_the_first_piece) << what;
          ASSERT_NOT_OK(
              inflater.Inflate(std::string_view(bytes).substr(cut), kNoLimit, kNoLimit, &out))
              << what;
        } else {
          ASSERT_NOT_OK(first) << what;
        }
        // A stream has ended if its end was the end of a piece. With bytes after it, the piece is
        // an error.
        ASSERT_EQ(inflater.ended(), ends_with_the_first_piece) << what;
        // Nothing of what follows the stream is inflated, then or later.
        ASSERT_TRUE(absl::StartsWith(stream.plain, out)) << what;
        const std::string kept = out;
        ASSERT_NOT_OK(inflater.Inflate(stream.bytes, kNoLimit, kNoLimit, &out)) << what;
        ASSERT_EQ(out, kept) << what;

        inflater.Reset();
        ASSERT_FALSE(inflater.ended()) << what;
        out.clear();
        ASSERT_TRUE(InflateAll(&inflater, {stream.bytes}, &out)) << what;
        ASSERT_TRUE(SameBytes(out, stream.plain)) << what;
        ASSERT_TRUE(inflater.ended()) << what;
      }
    }
  }
}

TEST(StreamInflaterOracleTest, ARawStreamHasNoEnd) {
  // Blocks that are marked as the last one, one after the other, with and without bytes, and
  // with the bits that fill the last byte of each (RFC 7692, section 7.2.1). A match reaches
  // back across them.
  BlockWriter writer;
  writer.BeginFixed(true);
  writer.Literals("Hello");
  writer.EndBlock();
  writer.Stored("", true);
  writer.BeginFixed(true);
  writer.EndBlock();
  writer.Stored(", ", true);
  writer.BeginFixed(true);
  writer.Match(5, 7);
  writer.Literal('!');
  writer.EndBlock();
  writer.BeginFixed();
  writer.Match(8, 8);
  writer.EndBlock();
  writer.Flush();
  ASSERT_EQ(writer.plain(), "Hello, Hello!, Hello!");

  const std::string stream = writer.bytes() + std::string(kTail);
  const std::string_view bytes = stream;
  for (size_t cut = 0; cut <= bytes.size(); ++cut) {
    StreamInflater inflater(Format::kRaw);
    std::string out;
    ASSERT_TRUE(InflateAll(&inflater, {bytes.substr(0, cut)}, &out)) << cut;
    ASSERT_FALSE(inflater.ended()) << cut;
    ASSERT_TRUE(InflateAll(&inflater, {bytes.substr(cut)}, &out)) << cut;
    ASSERT_FALSE(inflater.ended()) << cut;
    ASSERT_EQ(out, writer.plain()) << cut;

    // The stream goes on with the window that it had.
    BlockWriter more(writer.plain());
    more.BeginFixed(true);
    more.Match(21, 21);
    more.EndBlock();
    ASSERT_TRUE(InflateAll(&inflater, {more.bytes()}, &out)) << cut;
    ASSERT_EQ(out, writer.plain() + writer.plain()) << cut;
    ASSERT_FALSE(inflater.ended()) << cut;
  }
}

TEST(StreamInflaterOracleTest, BlocksWithoutCompression) {
  Rng rng(11);
  for (const size_t size : {size_t{0}, size_t{1}, size_t{2}, kBlockSize - 1, kBlockSize,
                            kBlockSize + 1, kMaxStoredSize - 1, kMaxStoredSize}) {
    BlockWriter writer;
    writer.Stored(rng.Bytes(size));
    writer.Stored(rng.Bytes(size / 2));
    writer.Stored("");
    writer.Flush();

    StreamInflater inflater(Format::kRaw);
    std::string out;
    ASSERT_TRUE(InflateAll(&inflater, {writer.bytes(), kTail}, &out)) << size;
    ASSERT_TRUE(SameBytes(out, writer.plain())) << size;
  }
}

TEST(StreamInflaterOracleTest, ABlockWithoutCompressionGivesItsLengthTwice) {
  // The length, and then its complement (RFC 1951, section 3.2.4). A bit of the one that does
  // not match the other is an error, whichever bit it is.
  BlockWriter writer;
  writer.Stored("Hello");
  writer.Flush();
  constexpr size_t kFirstLengthBit = 8;
  constexpr size_t kLengthBits = 32;
  for (size_t bit = kFirstLengthBit; bit < kFirstLengthBit + kLengthBits; ++bit) {
    StreamInflater inflater(Format::kRaw);
    std::string out;
    EXPECT_NOT_OK(inflater.Inflate(FlipBit(writer.bytes(), bit), kNoLimit, kNoLimit, &out)) << bit;
    EXPECT_TRUE(out.empty()) << bit;
  }
}

TEST(StreamInflaterOracleTest, EveryLengthAndEveryDistanceCodeOfAMatch) {
  Rng rng(12);
  const std::string history = rng.Bytes(kWindowSize);

  // A match of a given length from a given distance, after text that the match can reach all
  // of.
  struct MatchCase {
    size_t length = 0;
    size_t distance = 0;
  };
  std::vector<MatchCase> matches;
  for (size_t length = kMinMatch; length <= kMaxMatch; ++length) {
    matches.push_back(MatchCase{length, 1 + (length * 127) % kWindowSize});
  }
  // The first and the last distance of each of the codes.
  for (size_t code = 0; code < std::size(kDistanceBase); ++code) {
    const size_t first = kDistanceBase[code];
    const size_t last = first + (size_t{1} << kDistanceExtraBits[code]) - 1;
    matches.push_back(MatchCase{kMinMatch + code, first});
    matches.push_back(MatchCase{kMaxMatch - code, last});
  }

  for (const MatchCase& match : matches) {
    const std::string what =
        absl::Substitute("length $0, distance $1", match.length, match.distance);
    BlockWriter writer;
    writer.Stored(history);
    writer.BeginFixed();
    writer.Match(match.length, match.distance);
    writer.EndBlock();
    writer.Flush();

    StreamInflater inflater(Format::kRaw);
    std::string out;
    ASSERT_TRUE(InflateAll(&inflater, {writer.bytes(), kTail}, &out)) << what;
    ASSERT_EQ(out.size(), history.size() + match.length) << what;
    ASSERT_TRUE(SameBytes(out, writer.plain())) << what;
  }
}

TEST(StreamInflaterOracleTest, AMatchReachesAsFarBackAsTheWindowAndNotBeyondTheStream) {
  Rng rng(13);
  // How much text there is before a match, how far back the match reaches, and whether a
  // stream can hold it: "a distance cannot refer past the beginning of the output stream" (RFC
  // 1951, section 3.2.3), and it is 32768 at most.
  struct Case {
    size_t history = 0;
    size_t distance = 0;
    bool valid = false;
  };
  const Case kCases[] = {
      {1, 1, true},
      {1, 2, false},
      {100, 100, true},
      {100, 101, false},
      {kWindowSize - 1, kWindowSize - 1, true},
      {kWindowSize - 1, kWindowSize, false},
      {kWindowSize, kWindowSize, true},
      {kWindowSize, 1, true},
      {kWindowSize + 1, kWindowSize, true},
      {3 * kWindowSize + 5, kWindowSize, true},
      {3 * kWindowSize + 5, kWindowSize - 1, true},
      {3 * kWindowSize + 5, 1, true},
  };

  for (const Case& c : kCases) {
    // The text before the match is given to the inflater with the match, or before it, and
    // nothing of it is kept then.
    for (const bool in_one_piece : {true, false}) {
      const std::string what = absl::Substitute("$0 bytes, distance $1, in one piece $2", c.history,
                                                c.distance, in_one_piece);
      const std::string history = rng.Bytes(c.history);
      BlockWriter writer;
      for (size_t pos = 0; pos < history.size(); pos += kMaxStoredSize) {
        writer.Stored(std::string_view(history).substr(pos, kMaxStoredSize));
      }
      const size_t history_size = writer.bytes().size();
      writer.BeginFixed();
      writer.Match(kMaxMatch, c.distance);
      writer.EndBlock();
      writer.Flush();
      const std::string_view bytes = writer.bytes();

      StreamInflater inflater(Format::kRaw);
      std::string out;
      if (!in_one_piece) {
        ASSERT_TRUE(InflatedTo(inflater.Inflate(bytes.substr(0, history_size), kNoLimit, 0, &out),
                               c.history))
            << what;
      }
      const StatusOr<size_t> inflated =
          inflater.Inflate(bytes.substr(in_one_piece ? 0 : history_size), kNoLimit, kNoLimit, &out);
      if (!c.valid) {
        ASSERT_NOT_OK(inflated) << what;
        continue;
      }
      ASSERT_OK(inflated) << what;
      const std::string plain = writer.plain();
      ASSERT_EQ(plain.size(), c.history + kMaxMatch) << what;
      ASSERT_TRUE(SameBytes(out, in_one_piece ? plain : plain.substr(c.history))) << what;
    }
  }
}

TEST(StreamInflaterOracleTest, WhatNoStreamHoldsIsAnError) {
  // The beginnings of raw streams that are not valid, each after a block that is.
  std::vector<std::pair<std::string, std::string>> streams;
  const auto after_a_block = []() {
    BlockWriter writer;
    writer.Stored("Hello");
    return writer;
  };

  // RFC 1951, section 3.2.3: "11 - reserved (error)".
  BlockWriter reserved = after_a_block();
  reserved.BlockHeader(false, kReservedBlock);
  reserved.Align();
  streams.emplace_back("a block of the reserved type", reserved.bytes());

  // Section 3.2.6: "Literal/length values 286-287 will never actually occur in the compressed
  // data", and "distance codes 30-31 will never actually occur in the compressed data".
  for (const uint32_t value : {286U, 287U}) {
    BlockWriter writer = after_a_block();
    writer.BeginFixed();
    writer.LiteralOrLength(value);
    writer.EndBlock();
    streams.emplace_back(absl::Substitute("the literal or length $0", value), writer.bytes());
  }
  for (const uint32_t code : {30U, 31U}) {
    BlockWriter writer = after_a_block();
    writer.BeginFixed();
    writer.LiteralOrLength(kFirstLengthCode);
    writer.Code(code, kDistanceCodeBits);
    writer.EndBlock();
    streams.emplace_back(absl::Substitute("the distance code $0", code), writer.bytes());
  }

  // Section 3.2.4: the length of a block without compression, and what is not its complement.
  BlockWriter lengths = after_a_block();
  lengths.BlockHeader(false, kStoredBlock);
  lengths.Align();
  lengths.Bits(5, 16);
  lengths.Bits(5, 16);
  streams.emplace_back("a length without its complement", lengths.bytes() + "Hello");

  for (const auto& [name, bytes] : streams) {
    // The block that is valid is inflated, whether it comes with the rest or before it.
    for (const size_t cut : {size_t{0}, size_t{10}}) {
      StreamInflater inflater(Format::kRaw);
      std::string out;
      const std::string_view rest = std::string_view(bytes).substr(cut);
      if (cut > 0) {
        ASSERT_TRUE(InflateAll(&inflater, {std::string_view(bytes).substr(0, cut)}, &out)) << name;
        ASSERT_EQ(out, "Hello") << name;
      }
      EXPECT_NOT_OK(inflater.Inflate(rest, kNoLimit, kNoLimit, &out)) << name << ", cut " << cut;
      EXPECT_LE(out.size(), 5U) << name << ", cut " << cut;
      EXPECT_FALSE(inflater.ended()) << name;
    }
  }
}

TEST(StreamInflaterOracleTest, StreamsThatAreWrittenByHandInRandomWays) {
  constexpr uint64_t kSeeds = 300;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    BlockWriter writer;
    const size_t blocks = rng.Between(1, 12);
    for (size_t i = 0; i < blocks; ++i) {
      // One block in four is marked as the last one.
      const bool last = rng.Below(4) == 0;
      if (rng.Below(3) == 0) {
        writer.Stored(rng.Any(rng.Between(0, 3000)), last);
        continue;
      }
      writer.BeginFixed(last);
      const size_t symbols = rng.Between(0, 200);
      for (size_t s = 0; s < symbols; ++s) {
        const size_t size = writer.plain_size();
        if (size == 0 || rng.Below(3) == 0) {
          writer.Literal(static_cast<uint8_t>(rng.Below(256)));
          continue;
        }
        // A match from anywhere in the window, most often from close by, where it overlaps
        // what it writes (RFC 1951, section 3.2.3).
        const size_t reach = std::min(size, kWindowSize);
        const size_t distance =
            rng.Below(2) == 0 ? rng.Between(1, std::min<size_t>(reach, 8)) : rng.Between(1, reach);
        writer.Match(rng.Between(kMinMatch, kMaxMatch), distance);
      }
      writer.EndBlock();
      if (rng.Below(4) == 0) {
        writer.Flush();
        writer.Bits(0, 16);
        writer.Bits(0xffff, 16);
      }
    }
    writer.Flush();
    const std::string stream = writer.bytes() + std::string(kTail);
    const std::string plain = writer.plain();

    StreamInflater inflater(Format::kRaw);
    std::string out;
    const size_t max_piece = rng.Between(1, 400);
    size_t pos = 0;
    while (pos < stream.size()) {
      const size_t size = std::min<size_t>(rng.Between(1, max_piece), stream.size() - pos);
      ASSERT_TRUE(InflateAll(&inflater, {std::string_view(stream).substr(pos, size)}, &out))
          << "seed " << seed << ", piece at " << pos;
      pos += size;
    }
    ASSERT_TRUE(SameBytes(out, plain)) << "seed " << seed;
    ASSERT_FALSE(inflater.ended()) << "seed " << seed;
  }
}

TEST(StreamInflaterOracleTest, ManyMessagesOfOneStream) {
  constexpr size_t kMessages = 3000;
  Rng rng(14);
  Deflater deflater{DeflateOptions()};
  StreamInflater inflater(Format::kRaw);
  std::vector<std::string> sent;

  for (size_t i = 0; i < kMessages; ++i) {
    // One message in three was sent before, so that it is deflated to matches.
    std::string message = rng.Any(rng.Between(0, 200));
    if (!sent.empty() && rng.Below(3) == 0) {
      message = sent[rng.Below(sent.size())];
    }
    sent.push_back(message);

    // The message as the sender of a compressed WebSocket message leaves it: without the tail,
    // and as an empty block if zlib wrote nothing (RFC 7692, sections 7.2.1 and 7.2.3.6).
    std::string deflated = deflater.Deflate(message);
    if (deflated.empty()) {
      deflated = std::string("\x00", 1) + std::string(kTail);
    }
    ASSERT_TRUE(absl::EndsWith(deflated, kTail)) << "message " << i;
    deflated.resize(deflated.size() - kTail.size());

    // The inflater is given the message and the tail, and may keep less than all of it.
    const size_t room = rng.Below(4) == 0 ? rng.Below(message.size() + 1) : kNoLimit;
    std::string out;
    const StatusOr<size_t> body = inflater.Inflate(deflated, message.size(), room, &out);
    ASSERT_OK(body) << "message " << i;
    const size_t kept = out.size();
    const StatusOr<size_t> tail =
        inflater.Inflate(kTail, message.size() - body.ValueOrDie(), room - kept, &out);
    ASSERT_OK(tail) << "message " << i;
    ASSERT_EQ(body.ValueOrDie() + tail.ValueOrDie(), message.size()) << "message " << i;
    ASSERT_TRUE(SameBytes(out, message.substr(0, room))) << "message " << i;
  }
}

TEST(StreamInflaterOracleTest, AZlibStreamWithADictionary) {
  // A dictionary that is longer than the window, of which the stream can reach the end.
  Rng rng(15);
  const std::string long_dictionary = rng.Text(40000);
  const std::string short_dictionary = "words that a stream begins with";
  for (const std::string& dictionary : {short_dictionary, long_dictionary}) {
    const std::string plain = dictionary.substr(dictionary.size() - 20) + ", and words of its own";
    DeflateOptions options = OptionsOf(Format::kZlib);
    options.dictionary = dictionary;
    const std::string stream = Deflated(plain, options);
    const std::string what = absl::Substitute("a dictionary of $0 bytes", dictionary.size());

    StreamInflater inflater(Format::kZlib, dictionary);
    std::string out;
    ASSERT_TRUE(InflateAll(&inflater, {stream}, &out)) << what;
    EXPECT_EQ(out, plain) << what;
    EXPECT_TRUE(inflater.ended()) << what;

    // The next stream needs the dictionary again.
    inflater.Reset();
    out.clear();
    ASSERT_TRUE(InflateAll(&inflater, {stream}, &out)) << what;
    EXPECT_EQ(out, plain) << what;

    // A stream that needs a dictionary is not inflated without it, nor with another one.
    StreamInflater without(Format::kZlib);
    out.clear();
    EXPECT_NOT_OK(without.Inflate(stream, kNoLimit, kNoLimit, &out)) << what;
    EXPECT_TRUE(out.empty()) << what;
    StreamInflater with_another(Format::kZlib, dictionary + "?");
    EXPECT_NOT_OK(with_another.Inflate(stream, kNoLimit, kNoLimit, &out)) << what;
    EXPECT_TRUE(out.empty()) << what;
    // Neither does starting anew help.
    with_another.Reset();
    EXPECT_NOT_OK(with_another.Inflate(stream, kNoLimit, kNoLimit, &out)) << what;

    // A stream that needs none is inflated by an inflater that has one.
    const std::string plain_stream = Deflated(plain, OptionsOf(Format::kZlib));
    inflater.Reset();
    out.clear();
    ASSERT_TRUE(InflateAll(&inflater, {plain_stream}, &out)) << what;
    EXPECT_EQ(out, plain) << what;

    // A raw stream cannot say that it needs a dictionary, and is not inflated with one: its
    // first match reaches back to before its beginning.
    DeflateOptions raw_options;
    raw_options.dictionary = dictionary;
    const std::string raw_stream = Deflated(plain, raw_options);
    StreamInflater raw(Format::kRaw, dictionary);
    out.clear();
    EXPECT_NOT_OK(raw.Inflate(raw_stream, kNoLimit, kNoLimit, &out)) << what;
  }
}

TEST(StreamInflaterOracleTest, HeadersOfZlibStreams) {
  constexpr std::string_view kPlain = "Hello, hello, hello";
  // Deflated without compression, so that the stream is valid for a window of any size.
  DeflateOptions stored;
  stored.level = 0;
  const std::string raw = Deflated(kPlain, stored);
  const std::string checksum = BigEndian32(Adler32(kPlain));

  // The size of the window from 256 bytes to 32K, and the four levels of compression that the
  // header can name (RFC 1950, section 2.2).
  constexpr uint8_t kDeflate = 8;
  for (uint8_t window = 0; window <= 7; ++window) {
    for (uint8_t level = 0; level <= 3; ++level) {
      const std::string stream = ZlibHeader(static_cast<uint8_t>((window << 4) | kDeflate),
                                            static_cast<uint8_t>(level << 6)) +
                                 raw + checksum;
      StreamInflater inflater(Format::kZlib);
      std::string out;
      ASSERT_TRUE(InflateAll(&inflater, {stream}, &out))
          << "window " << static_cast<int>(window) << ", level " << static_cast<int>(level);
      EXPECT_EQ(out, kPlain);
      EXPECT_TRUE(inflater.ended());
    }
  }

  // Headers that are not valid: a method that is not deflate, a window of more than 32K, check
  // bits that do not make the header a multiple of 31, and a dictionary that the inflater does
  // not have, or that is not the one of the stream.
  const std::string valid = ZlibHeader(kZlibDeflate32K, 0);
  const std::pair<std::string_view, std::string> kNotValid[] = {
      {"the method", ZlibHeader(0x77, 0)},
      {"the window", ZlibHeader(0x88, 0)},
      {"the check bits", FlipBit(valid, 8)},
      {"a dictionary", ZlibHeader(kZlibDeflate32K, kZlibDictionary) + BigEndian32(1)},
  };
  for (const auto& [name, header] : kNotValid) {
    for (const std::string_view dictionary : {std::string_view(), kPlain}) {
      StreamInflater inflater(Format::kZlib, dictionary);
      std::string out;
      EXPECT_NOT_OK(inflater.Inflate(header + raw + checksum, kNoLimit, kNoLimit, &out)) << name;
      EXPECT_TRUE(out.empty()) << name;
      EXPECT_FALSE(inflater.ended()) << name;
    }
  }

  // A checksum that is not the one of the text, whichever of its bits is wrong.
  const std::string stream = ZlibStream(raw, kPlain);
  for (size_t bit = 8 * (stream.size() - checksum.size()); bit < 8 * stream.size(); ++bit) {
    StreamInflater inflater(Format::kZlib);
    std::string out;
    EXPECT_NOT_OK(inflater.Inflate(FlipBit(stream, bit), kNoLimit, kNoLimit, &out)) << bit;
    EXPECT_FALSE(inflater.ended()) << bit;
  }
}

TEST(StreamInflaterOracleTest, HeadersOfGzipMembers) {
  constexpr std::string_view kPlain = "Hello, hello, hello";
  const std::string raw = Deflated(kPlain, DeflateOptions());

  // Every set of the fields that a header can have (RFC 1952, section 2.3.1), with the bytes
  // one at a time.
  for (uint8_t flags = 0; flags <= kGzipAllFlags; ++flags) {
    const std::string member = GzipMember(raw, kPlain, flags);
    StreamInflater inflater(Format::kGzip);
    std::string out;
    for (size_t i = 0; i < member.size(); ++i) {
      ASSERT_FALSE(inflater.ended()) << "flags " << static_cast<int>(flags) << ", byte " << i;
      ASSERT_TRUE(InflateAll(&inflater, {std::string_view(member).substr(i, 1)}, &out))
          << "flags " << static_cast<int>(flags) << ", byte " << i;
    }
    EXPECT_EQ(out, kPlain) << "flags " << static_cast<int>(flags);
    EXPECT_TRUE(inflater.ended()) << "flags " << static_cast<int>(flags);
  }

  // Headers that are not valid: the two bytes that identify a member, a method that is not
  // deflate, flags that are reserved, and a checksum of the header that is not its checksum.
  const std::string header = GzipHeader(kGzipHeaderCrc);
  const std::pair<std::string_view, std::string> kNotValid[] = {
      {"the first byte", FlipBit(header, 0)},
      {"the second byte", FlipBit(header, 8)},
      {"the method", FlipBit(header, 16)},
      {"a reserved flag", FlipBit(header, 24 + 5)},
      {"another reserved flag", FlipBit(header, 24 + 6)},
      {"the last reserved flag", FlipBit(header, 24 + 7)},
      {"the checksum of the header", FlipBit(header, 8 * header.size() - 1)},
      {"a header that its checksum is not of", FlipBit(header, 32)},
  };
  const std::string trailer = LittleEndian(Crc32(kPlain), 4) + LittleEndian(kPlain.size(), 4);
  for (const auto& [name, not_valid] : kNotValid) {
    StreamInflater inflater(Format::kGzip);
    std::string out;
    EXPECT_NOT_OK(inflater.Inflate(not_valid + raw + trailer, kNoLimit, kNoLimit, &out)) << name;
    EXPECT_TRUE(out.empty()) << name;
    EXPECT_FALSE(inflater.ended()) << name;
  }

  // A checksum or a size that is not the one of the text, whichever of the bits is wrong.
  const std::string member = GzipMember(raw, kPlain, 0);
  for (size_t bit = 8 * (member.size() - trailer.size()); bit < 8 * member.size(); ++bit) {
    StreamInflater inflater(Format::kGzip);
    std::string out;
    EXPECT_NOT_OK(inflater.Inflate(FlipBit(member, bit), kNoLimit, kNoLimit, &out)) << bit;
    EXPECT_FALSE(inflater.ended()) << bit;
  }
}

TEST(StreamInflaterOracleTest, AStreamOfOneFormatIsNotOneOfAnother) {
  constexpr std::string_view kPlain = "Hello, hello, hello";
  for (const Format deflated : kFormats) {
    const std::string stream = Deflated(kPlain, OptionsOf(deflated));
    for (const Format inflated : kFormats) {
      StreamInflater inflater(inflated);
      std::string out;
      const StatusOr<size_t> size = inflater.Inflate(stream, kNoLimit, kNoLimit, &out);
      const std::string what = absl::Substitute("$0 as $1", magic_enum::enum_name(deflated),
                                                magic_enum::enum_name(inflated));
      if (deflated == inflated) {
        ASSERT_OK(size) << what;
        EXPECT_EQ(out, kPlain) << what;
        continue;
      }
      EXPECT_NOT_OK(size) << what;
      EXPECT_TRUE(out.empty()) << what;
    }
  }
}

TEST(StreamInflaterOracleTest, EverySingleBitFlipOfAShortStream) {
  // What a piece may inflate to, and how much of that is kept, where the two are limited.
  constexpr size_t kMaxSize = 4096;
  constexpr size_t kRoom = 64;

  for (const Stream& stream : ShortStreams()) {
    for (size_t bit = 0; bit < 8 * stream.bytes.size(); ++bit) {
      const std::string what = absl::Substitute("$0, bit $1", stream.name, bit);
      const std::string flipped = FlipBit(stream.bytes, bit);
      const Reference reference = ReferenceInflate(stream.format, flipped, stream.dictionary);

      StreamInflater inflater(stream.format, stream.dictionary);
      std::string out;
      const StatusOr<size_t> inflated = inflater.Inflate(flipped, kNoLimit, kNoLimit, &out);
      // After a block that is marked as the last one, a raw stream goes on with bytes that zlib
      // does not read on its own. A stream of another format ends there, and bytes after its end
      // are an error.
      const bool more_bytes = reference.ended && reference.consumed < flipped.size();
      const bool goes_on = more_bytes && stream.format == Format::kRaw;
      if (!reference.valid || (more_bytes && !goes_on)) {
        ASSERT_NOT_OK(inflated) << what;
      } else if (!goes_on) {
        ASSERT_OK(inflated) << what;
        ASSERT_EQ(inflated.ValueOrDie(), reference.out.size()) << what;
        ASSERT_TRUE(SameBytes(out, reference.out)) << what;
        ASSERT_EQ(inflater.ended(), reference.ended && stream.format != Format::kRaw) << what;
      } else if (inflated.ok()) {
        ASSERT_EQ(inflated.ValueOrDie(), out.size()) << what;
        ASSERT_TRUE(absl::StartsWith(out, reference.out)) << what;
      }

      // With limits, the bytes are inflated the same, as far as the limits go.
      StreamInflater limited(stream.format, stream.dictionary);
      std::string kept;
      const StatusOr<size_t> size = limited.Inflate(flipped, kMaxSize, kRoom, &kept);
      ASSERT_LE(kept.size(), kRoom) << what;
      ASSERT_TRUE(absl::StartsWith(out, kept)) << what;
      if (size.ok()) {
        ASSERT_TRUE(inflated.ok()) << what;
        ASSERT_EQ(size.ValueOrDie(), inflated.ValueOrDie()) << what;
        ASSERT_LE(size.ValueOrDie(), kMaxSize) << what;
        ASSERT_EQ(kept.size(), std::min(size.ValueOrDie(), kRoom)) << what;
      } else {
        ASSERT_TRUE(!inflated.ok() || inflated.ValueOrDie() > kMaxSize) << what;
      }

      // Whatever came of the bytes, the inflater inflates the stream after it started anew.
      inflater.Reset();
      out.clear();
      ASSERT_TRUE(InflateAll(&inflater, {stream.bytes}, &out)) << what;
      ASSERT_TRUE(SameBytes(out, stream.plain)) << what;
    }
  }
}

TEST(StreamInflaterOracleTest, RandomBitFlipsOfLongStreams) {
  constexpr uint64_t kSeeds = 200;
  // What a piece may inflate to, which is more than a piece of the size that is used here can.
  constexpr size_t kMaxPiece = 4000;
  constexpr size_t kMaxSize = 2 * kMaxPiece * kMaxRatio;

  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    Rng rng(seed);
    const Format format = kFormats[rng.Below(std::size(kFormats))];
    DeflateOptions options = OptionsOf(format);
    options.level = kLevels[rng.Below(std::size(kLevels))];
    std::string plain = rng.Text(rng.Between(1000, 300000));
    plain.append(rng.Bytes(rng.Between(0, 3000)));
    const std::string deflated = Deflated(plain, options);
    std::string stream = deflated;

    // Up to three bits are flipped, the first of them in the given byte.
    const size_t first_flipped = rng.Below(stream.size());
    stream = FlipBit(stream, 8 * first_flipped + rng.Below(8));
    const size_t more_flips = rng.Below(3);
    for (size_t i = 0; i < more_flips; ++i) {
      const size_t byte = rng.Between(first_flipped, stream.size() - 1);
      stream = FlipBit(stream, 8 * byte + rng.Below(8));
    }
    const std::string what = absl::Substitute(
        "seed $0: $1, level $2, $3 bytes, first flip in byte $4", seed,
        magic_enum::enum_name(format), options.level, stream.size(), first_flipped);

    // What comes before the first of the flipped bits is inflated as it was deflated.
    StreamInflater inflater(format);
    std::string out;
    ASSERT_TRUE(InflateAll(&inflater, {std::string_view(stream).substr(0, first_flipped)}, &out))
        << what;
    ASSERT_TRUE(absl::StartsWith(plain, out)) << what;

    // The rest is inflated to something of a size that the limits allow, or is an error, after
    // which nothing is inflated.
    bool failed = false;
    size_t pos = first_flipped;
    while (pos < stream.size()) {
      const size_t size = std::min<size_t>(rng.Between(1, kMaxPiece), stream.size() - pos);
      const size_t room = rng.Below(3) == 0 ? rng.Below(1000) : kNoLimit;
      const size_t size_before = out.size();
      const bool ended = inflater.ended();
      const StatusOr<size_t> inflated =
          inflater.Inflate(std::string_view(stream).substr(pos, size), kMaxSize, room, &out);
      if (failed || ended) {
        ASSERT_NOT_OK(inflated) << what << ", piece at " << pos;
      }
      if (inflated.ok()) {
        ASSERT_LE(inflated.ValueOrDie(), kMaxSize) << what << ", piece at " << pos;
        ASSERT_EQ(out.size() - size_before, std::min(inflated.ValueOrDie(), room))
            << what << ", piece at " << pos;
      } else {
        ASSERT_LE(out.size() - size_before, std::min(kMaxSize, room))
            << what << ", piece at " << pos;
        failed = true;
      }
      pos += size;
    }

    inflater.Reset();
    out.clear();
    ASSERT_TRUE(InflateAll(&inflater, {deflated}, &out)) << what;
    ASSERT_TRUE(SameBytes(out, plain)) << what;
  }
}

TEST(StreamInflaterOracleTest, NothingIsInflatedAfterAnErrorUntilReset) {
  constexpr std::string_view kPlain = "Hello, hello, hello";
  // Streams that are not valid, of each format, a stream that is valid and inflates to more than
  // it may, and a stream with bytes after its end.
  struct Broken {
    std::string_view name;
    Format format = Format::kRaw;
    std::string bytes;
    size_t max_size = kNoLimit;
  };
  const std::string zlib_stream = Deflated(kPlain, OptionsOf(Format::kZlib));
  const std::string gzip_stream = Deflated(kPlain, OptionsOf(Format::kGzip));
  const Broken kBroken[] = {
      {"raw, a block of the reserved type", Format::kRaw, std::string("\x06", 1)},
      {"raw, a match with nothing", Format::kRaw, std::string("\xf2\x00\x11\x00\x00", 5)},
      {"raw, more than it may", Format::kRaw, Deflated(kPlain, DeflateOptions()),
       kPlain.size() - 1},
      {"zlib, the header", Format::kZlib, FlipBit(zlib_stream, 0)},
      {"zlib, the checksum", Format::kZlib, FlipBit(zlib_stream, 8 * zlib_stream.size() - 1)},
      {"zlib, more than it may", Format::kZlib, zlib_stream, 0},
      {"zlib, a byte after its end", Format::kZlib, zlib_stream + std::string(1, '\0')},
      {"zlib, a second stream", Format::kZlib, zlib_stream + zlib_stream},
      {"gzip, the header", Format::kGzip, FlipBit(gzip_stream, 0)},
      {"gzip, the size", Format::kGzip, FlipBit(gzip_stream, 8 * gzip_stream.size() - 1)},
      {"gzip, more than it may", Format::kGzip, gzip_stream, 1},
      {"gzip, a byte after its end", Format::kGzip, gzip_stream + std::string(1, '\0')},
      {"gzip, a second member", Format::kGzip, gzip_stream + gzip_stream},
  };

  for (const Broken& broken : kBroken) {
    const std::string valid = Deflated(kPlain, OptionsOf(broken.format));
    StreamInflater inflater(broken.format);
    std::string out;
    ASSERT_NOT_OK(inflater.Inflate(broken.bytes, broken.max_size, kNoLimit, &out)) << broken.name;
    const std::string kept = out;

    // Neither a stream that is valid, nor a part of one, nor no bytes at all.
    for (int i = 0; i < 3; ++i) {
      const StatusOr<size_t> whole = inflater.Inflate(valid, kNoLimit, kNoLimit, &out);
      EXPECT_NOT_OK(whole) << broken.name;
      EXPECT_TRUE(error::IsFailedPrecondition(whole.status())) << broken.name;
      EXPECT_NOT_OK(inflater.Inflate(valid.substr(0, 1), kNoLimit, kNoLimit, &out)) << broken.name;
      EXPECT_NOT_OK(inflater.Inflate(std::string_view(), kNoLimit, kNoLimit, &out)) << broken.name;
      EXPECT_EQ(out, kept) << broken.name;
      EXPECT_FALSE(inflater.ended()) << broken.name;
    }

    inflater.Reset();
    out.clear();
    ASSERT_TRUE(InflateAll(&inflater, {valid}, &out)) << broken.name;
    EXPECT_EQ(out, kPlain) << broken.name;
  }
}

}  // namespace

}  // namespace zlib
}  // namespace px
