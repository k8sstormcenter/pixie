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

#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/str_cat.h>

#include "src/common/base/base.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

// A model of what the messages of a connection become when a request and its response are joined
// into one record. It is written from what the tracer says that it does, and shares no code with
// it: it reads JSON by itself, from RFC 8259, and it takes messages whole, as they were sent,
// without the frames and the events that they arrive in.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// What a payload is in a protocol that pairs a request with its response by an id that both
// carry at the top level of a JSON object, like JSON-RPC 2.0.
enum class CallRole {
  kNone,
  kRequest,
  kResponse,
};

// The value that was read last when it got known what a payload is.
enum class CallEnd {
  kNone,
  kIdString,
  kIdNumber,
  kMethod,
  // A result or an error that is a string, a number, true, false or null.
  kResultScalar,
  // A result or an error that is an object or an array.
  kResultContainer,
};

// A number of a JSON text (RFC 8259, section 6), in one form for all the ways in which the same
// number can be written: the digits, taken as an integer, times ten to the power of the exponent.
// The digits begin and end with one that is not zero, and zero has none.
struct JsonNumber {
  bool negative = false;
  std::string digits;
  int64_t exponent = 0;
  // Whether the number is written with digits only, after its sign.
  bool plain = false;
  // Whether the number, or the exponent that it is written with, is beyond what binary64 holds
  // with room to spare. A reader may set limits on the range of numbers (section 6).
  bool far = false;
};

// Ten to this power, and to the negative of it, is as far as the model takes a number to be in
// the range of every reader.
constexpr int64_t kNumberRange = 300;

// Whether the number is an integer that is written with digits only, and that 64 bits hold with
// its sign. Readers keep such a number digit for digit.
inline bool FitsInteger64(const JsonNumber& number) {
  constexpr std::string_view kLargest = "18446744073709551615";
  constexpr std::string_view kLargestBelowZero = "9223372036854775808";
  if (!number.plain) {
    return false;
  }
  if (number.digits.empty()) {
    return true;
  }
  const std::string_view limit = number.negative ? kLargestBelowZero : kLargest;
  const size_t zeros = static_cast<size_t>(number.exponent);
  if (number.digits.size() + zeros != limit.size()) {
    return number.digits.size() + zeros < limit.size();
  }
  const std::string written = number.digits + std::string(zeros, '0');
  return std::string_view(written) <= limit;
}

// Whether binary64 tells the number from every other number of which this is true: it has at
// most 15 digits, and it is in the range.
inline bool FitsBinary64(const JsonNumber& number) {
  constexpr size_t kDecimalDigits = 15;
  return !number.far && number.digits.size() <= kDecimalDigits;
}

// The id that a number is: the letter n, and the number written in one way, so that two numbers
// have the same id if and only if they are equal. An integer of up to 20 digits is written out,
// which is how an integer of 64 bits is written.
inline std::string NumberId(const JsonNumber& number) {
  constexpr size_t kMaxWrittenDigits = 20;
  if (number.digits.empty()) {
    return "n0";
  }
  std::string id = number.negative ? "n-" : "n";
  id.append(number.digits);
  if (number.exponent >= 0 &&
      number.digits.size() + static_cast<size_t>(number.exponent) <= kMaxWrittenDigits) {
    id.append(static_cast<size_t>(number.exponent), '0');
  } else {
    absl::StrAppend(&id, "e", number.exponent);
  }
  return id;
}

// What the model reads off a payload.
//
// The members of the object are read in their order, and the reading stops where it is known
// what the payload is:
//  - The id is the value of a member id that is a string or a number. A member id with another
//    value is as good as none. If there are several, the last one that was read counts: RFC 8259
//    leaves open what a reader makes of names that are not unique (section 4).
//  - The payload is a request once a member method was read whose value is a string, and a
//    response once the value of a member result or error begins.
//  - If both were read before the id, the payload is a request.
// A name is the string that it stands for once its escapes are resolved (section 8.3).
struct CallScan {
  CallRole role = CallRole::kNone;
  // The id as JsonCall has it: a letter that tells a number (n) from a string (s), and the id.
  // A number is written as NumberId() writes it.
  std::string id;
  // For an id that is a number: whether readers keep it digit for digit, and whether binary64
  // holds it (see FitsInteger64() and FitsBinary64()).
  bool id_integer = false;
  bool id_binary64 = false;

  // How many bytes of the payload it takes to know the role and the id. A string is known when
  // its closing quote is there. A number is known when the byte after it is there: before that,
  // the number can go on. A result or an error is known to be there when its value begins,
  // however long the value is. If this is more than the size of the payload, the payload ends
  // with a number, and the role and the id are what the payload says if the number ends there.
  size_t known_at = 0;

  // The value that was read last, where it begins, where it ends, and whether it was read up to
  // its end. A result or an error that is an object or an array ends here after its first byte.
  CallEnd end = CallEnd::kNone;
  size_t end_begin = 0;
  size_t end_end = 0;
  bool end_complete = false;

  // Whether something was read on the way that a reader may refuse, or may take in a way of its
  // own: bytes that are not UTF-8 (section 8.1), an escape of one half of a surrogate pair
  // (section 8.2), a number that is out of the range, or an id that is a number of more digits
  // than binary64 holds (section 6). The way goes up to the end of the value that was read last.
  bool doubt = false;
};

// The size of the UTF-8 sequence that the bytes begin with, or zero if they begin with none
// (RFC 3629, section 4).
inline size_t Utf8Size(std::string_view bytes) {
  const auto is_tail = [bytes](size_t i) {
    return i < bytes.size() && (static_cast<uint8_t>(bytes[i]) & 0xc0) == 0x80;
  };
  if (bytes.empty()) {
    return 0;
  }
  const uint8_t lead = bytes[0];
  const uint8_t second = bytes.size() > 1 ? bytes[1] : 0;
  if (lead < 0x80) {
    return 1;
  }
  if (lead >= 0xc2 && lead <= 0xdf) {
    return is_tail(1) ? 2 : 0;
  }
  if (lead >= 0xe0 && lead <= 0xef) {
    // A sequence that could be shorter is not UTF-8, and neither is half of a surrogate pair.
    const bool allowed = !(lead == 0xe0 && second < 0xa0) && !(lead == 0xed && second > 0x9f);
    return allowed && is_tail(1) && is_tail(2) ? 3 : 0;
  }
  if (lead >= 0xf0 && lead <= 0xf4) {
    // Neither is a sequence that could be shorter, or one for a character beyond U+10FFFF.
    const bool allowed = !(lead == 0xf0 && second < 0x90) && !(lead == 0xf4 && second > 0x8f);
    return allowed && is_tail(1) && is_tail(2) && is_tail(3) ? 4 : 0;
  }
  return 0;
}

// Appends the UTF-8 sequence of a character.
inline void AppendUtf8(uint32_t code, std::string* out) {
  if (code < 0x80) {
    out->push_back(static_cast<char>(code));
  } else if (code < 0x800) {
    out->push_back(static_cast<char>(0xc0 | (code >> 6)));
    out->push_back(static_cast<char>(0x80 | (code & 0x3f)));
  } else if (code < 0x10000) {
    out->push_back(static_cast<char>(0xe0 | (code >> 12)));
    out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
    out->push_back(static_cast<char>(0x80 | (code & 0x3f)));
  } else {
    out->push_back(static_cast<char>(0xf0 | (code >> 18)));
    out->push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3f)));
    out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
    out->push_back(static_cast<char>(0x80 | (code & 0x3f)));
  }
}

// Reads a JSON text (RFC 8259) from its first byte on, and stops where the text stops being
// JSON. It keeps its place in nested values on the heap, so that a text can nest values as deep
// as it is long.
class JsonReader {
 public:
  explicit JsonReader(std::string_view text) : text_(text) {}

  // Whether the text is one value, with nothing but whitespace around it (section 2).
  bool ReadText() {
    if (!ReadValue()) {
      return false;
    }
    SkipWhitespace();
    return AtEnd();
  }

  // What the text is as a payload: see CallScan.
  CallScan ReadCall() {
    SkipWhitespace();
    if (!Take('{')) {
      return scan_;
    }
    while (true) {
      std::string name;
      // An object without members, and the end of the text, have no name here.
      if (!ReadName(&name)) {
        return scan_;
      }
      SkipWhitespace();
      if (AtEnd() || !ReadMember(name)) {
        return scan_;
      }
      SkipWhitespace();
      if (!Take(',')) {
        return scan_;
      }
    }
  }

 private:
  static bool IsDigit(char c) { return c >= '0' && c <= '9'; }

  static bool IsHighSurrogate(uint32_t unit) { return unit >= 0xd800 && unit <= 0xdbff; }
  static bool IsLowSurrogate(uint32_t unit) { return unit >= 0xdc00 && unit <= 0xdfff; }

  static char Closing(char opening) { return opening == '{' ? '}' : ']'; }

  bool AtEnd() const { return pos_ >= text_.size(); }

  bool Take(char c) {
    if (AtEnd() || text_[pos_] != c) {
      return false;
    }
    ++pos_;
    return true;
  }

  // Takes the digits that come next. Returns whether there is one.
  bool TakeDigits() {
    const size_t begin = pos_;
    while (!AtEnd() && IsDigit(text_[pos_])) {
      ++pos_;
    }
    return pos_ > begin;
  }

  // The four characters that are whitespace (section 2).
  void SkipWhitespace() {
    while (!AtEnd() && (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\n' ||
                        text_[pos_] == '\r')) {
      ++pos_;
    }
  }

  // Whether a value can begin with the byte.
  static bool BeginsValue(char c) {
    return c == '{' || c == '[' || c == '"' || c == '-' || IsDigit(c) || c == 't' || c == 'f' ||
           c == 'n';
  }

  bool ReadHex4(uint32_t* unit) {
    constexpr size_t kDigits = 4;
    if (text_.size() - pos_ < kDigits) {
      return false;
    }
    *unit = 0;
    for (size_t i = 0; i < kDigits; ++i) {
      const char c = text_[pos_ + i];
      uint32_t digit = 0;
      if (IsDigit(c)) {
        digit = c - '0';
      } else if (c >= 'a' && c <= 'f') {
        digit = c - 'a' + 10;
      } else if (c >= 'A' && c <= 'F') {
        digit = c - 'A' + 10;
      } else {
        return false;
      }
      *unit = *unit * 16 + digit;
    }
    pos_ += kDigits;
    return true;
  }

  // Reads an escape, and appends what it stands for (section 7).
  bool ReadEscape(std::string* value) {
    ++pos_;
    if (AtEnd()) {
      return false;
    }
    const char kind = text_[pos_];
    ++pos_;
    switch (kind) {
      case '"':
      case '\\':
      case '/':
        value->push_back(kind);
        return true;
      case 'b':
        value->push_back('\b');
        return true;
      case 'f':
        value->push_back('\f');
        return true;
      case 'n':
        value->push_back('\n');
        return true;
      case 'r':
        value->push_back('\r');
        return true;
      case 't':
        value->push_back('\t');
        return true;
      case 'u':
        break;
      default:
        return false;
    }

    uint32_t unit = 0;
    if (!ReadHex4(&unit)) {
      return false;
    }
    // A character beyond U+FFFF is written as the two halves of a surrogate pair. One half
    // without the other is no character, and a reader is free in what it makes of it (section
    // 8.2).
    if (IsHighSurrogate(unit) && text_.substr(pos_, 2) == "\\u") {
      const size_t second = pos_;
      uint32_t low = 0;
      pos_ += 2;
      if (!ReadHex4(&low)) {
        return false;
      }
      if (IsLowSurrogate(low)) {
        AppendUtf8(0x10000 + ((unit - 0xd800) << 10) + (low - 0xdc00), value);
        return true;
      }
      pos_ = second;
    }
    if (IsHighSurrogate(unit) || IsLowSurrogate(unit)) {
      doubt_ = true;
    }
    AppendUtf8(unit, value);
    return true;
  }

  // Reads a string, and resolves its escapes (section 7).
  bool ReadString(std::string* value) {
    constexpr uint8_t kFirstNotControl = 0x20;
    constexpr uint8_t kFirstNotAscii = 0x80;
    ++pos_;
    while (!AtEnd()) {
      const uint8_t byte = text_[pos_];
      if (byte == '"') {
        ++pos_;
        return true;
      }
      if (byte < kFirstNotControl) {
        return false;
      }
      if (byte == '\\') {
        if (!ReadEscape(value)) {
          return false;
        }
        continue;
      }
      // Bytes that are not UTF-8 are no JSON text (section 8.1), but a reader need not look.
      size_t size = 1;
      if (byte >= kFirstNotAscii) {
        size = Utf8Size(text_.substr(pos_));
        if (size == 0) {
          doubt_ = true;
          size = 1;
        }
      }
      value->append(text_.substr(pos_, size));
      pos_ += size;
    }
    return false;
  }

  // Reads a number (section 6).
  bool ReadNumber(JsonNumber* number) {
    // An exponent that is written with more digits than this is far out of every range.
    constexpr int64_t kFarExponent = 1000000;

    number->negative = Take('-');
    const size_t integer_begin = pos_;
    // A zero is not followed by more digits.
    if (!Take('0') && !TakeDigits()) {
      return false;
    }
    const std::string_view integer = text_.substr(integer_begin, pos_ - integer_begin);

    std::string_view fraction;
    if (Take('.')) {
      const size_t begin = pos_;
      if (!TakeDigits()) {
        return false;
      }
      fraction = text_.substr(begin, pos_ - begin);
    }

    bool has_exponent = false;
    int64_t written = 0;
    if (Take('e') || Take('E')) {
      has_exponent = true;
      const bool negative = Take('-');
      if (!negative) {
        Take('+');
      }
      const size_t begin = pos_;
      if (!TakeDigits()) {
        return false;
      }
      for (const char digit : text_.substr(begin, pos_ - begin)) {
        written = std::min<int64_t>(written * 10 + (digit - '0'), kFarExponent);
      }
      if (negative) {
        written = -written;
      }
    }

    number->digits = absl::StrCat(integer, fraction);
    number->exponent = written - static_cast<int64_t>(fraction.size());
    const size_t first = number->digits.find_first_not_of('0');
    if (first == std::string::npos) {
      number->digits.clear();
      number->exponent = 0;
    } else {
      const size_t last = number->digits.find_last_not_of('0');
      number->exponent += static_cast<int64_t>(number->digits.size() - 1 - last);
      number->digits = number->digits.substr(first, last - first + 1);
    }
    number->plain = fraction.empty() && !has_exponent;

    const int64_t magnitude = number->exponent + static_cast<int64_t>(number->digits.size());
    number->far = written > kNumberRange || written < -kNumberRange ||
                  number->exponent < -kNumberRange || magnitude > kNumberRange;
    if (number->far) {
      doubt_ = true;
    }
    return true;
  }

  bool ReadLiteral(std::string_view literal) {
    if (text_.substr(pos_, literal.size()) != literal) {
      return false;
    }
    pos_ += literal.size();
    return true;
  }

  // Reads a value that is not an object and not an array.
  bool ReadScalar() {
    const char first = text_[pos_];
    if (first == '"') {
      std::string ignored;
      return ReadString(&ignored);
    }
    if (first == '-' || IsDigit(first)) {
      JsonNumber ignored;
      return ReadNumber(&ignored);
    }
    return ReadLiteral("true") || ReadLiteral("false") || ReadLiteral("null");
  }

  // Reads the name of a member, and the colon after it (section 4).
  bool ReadName(std::string* name) {
    SkipWhitespace();
    if (AtEnd() || text_[pos_] != '"' || !ReadString(name)) {
      return false;
    }
    SkipWhitespace();
    return Take(':');
  }

  // Reads a value of any kind, with all that it holds, and the whitespace before it.
  bool ReadValue() {
    // The objects and the arrays that the reader is inside of, by their first bytes.
    std::string open;
    while (true) {
      SkipWhitespace();
      if (AtEnd()) {
        return false;
      }
      const char first = text_[pos_];
      if (first == '{' || first == '[') {
        ++pos_;
        SkipWhitespace();
        if (!Take(Closing(first))) {
          // The first of the values that it holds comes next.
          open.push_back(first);
          std::string ignored;
          if (first == '{' && !ReadName(&ignored)) {
            return false;
          }
          continue;
        }
      } else if (!ReadScalar()) {
        return false;
      }

      // A value has ended. What follows it ends the values that it is in, one after the other,
      // or separates it from the next value.
      while (true) {
        if (open.empty()) {
          return true;
        }
        SkipWhitespace();
        if (Take(Closing(open.back()))) {
          open.pop_back();
          continue;
        }
        if (!Take(',')) {
          return false;
        }
        std::string ignored;
        if (open.back() == '{' && !ReadName(&ignored)) {
          return false;
        }
        break;
      }
    }
  }

  // Notes that it is known what the payload is.
  void Know(CallEnd end, size_t begin, bool complete, size_t known_at, bool doubt) {
    scan_.role = has_method_ ? CallRole::kRequest : CallRole::kResponse;
    scan_.id = id_;
    scan_.id_integer = id_integer_;
    scan_.id_binary64 = id_binary64_;
    scan_.known_at = known_at;
    scan_.end = end;
    scan_.end_begin = begin;
    scan_.end_end = std::max(pos_, begin + 1);
    scan_.end_complete = complete;
    scan_.doubt = doubt || id_doubt_;
  }

  // Reads the value of a member of the top level, which begins here. Returns false if nothing
  // is read after it: it is known what the payload is, or the text stopped being JSON.
  bool ReadMember(const std::string& name) {
    const size_t begin = pos_;
    const char first = text_[pos_];
    const bool has_id = !id_.empty();
    const bool has_role = has_method_ || has_result_;

    if (name == "result" || name == "error") {
      if (!BeginsValue(first)) {
        return false;
      }
      has_result_ = true;
      if (!has_id) {
        return ReadValue();
      }
      // An object or an array is there with its first byte. Another value is read as far as it
      // says where it ends, which is not looked at for what the payload is: a reader that takes
      // such a value whole may refuse what is in it.
      if (first == '{' || first == '[') {
        ++pos_;
        Know(CallEnd::kResultContainer, begin, true, begin + 1, doubt_);
      } else {
        const bool complete = ReadScalar();
        Know(CallEnd::kResultScalar, begin, complete, begin + 1, doubt_);
      }
      return false;
    }

    if (name == "id" && first == '"') {
      std::string value;
      if (!ReadString(&value)) {
        return false;
      }
      id_ = absl::StrCat("s", value);
      id_integer_ = false;
      id_binary64_ = false;
      id_doubt_ = false;
      if (has_role) {
        Know(CallEnd::kIdString, begin, true, pos_, doubt_);
      }
      return !has_role;
    }

    if (name == "id" && (first == '-' || IsDigit(first))) {
      JsonNumber number;
      if (!ReadNumber(&number)) {
        return false;
      }
      id_ = NumberId(number);
      id_integer_ = FitsInteger64(number);
      id_binary64_ = FitsBinary64(number);
      id_doubt_ = !id_integer_ && !id_binary64_;
      if (has_role) {
        // The number can go on for as long as no other byte follows it.
        Know(CallEnd::kIdNumber, begin, true, pos_ + 1, doubt_);
      }
      return !has_role;
    }

    if (name == "method" && first == '"') {
      std::string ignored;
      if (!ReadString(&ignored)) {
        return false;
      }
      has_method_ = true;
      if (has_id) {
        Know(CallEnd::kMethod, begin, true, pos_, doubt_);
      }
      return !has_id;
    }

    return ReadValue();
  }

  const std::string_view text_;
  size_t pos_ = 0;
  // Whether something was read that a reader may refuse, or take in a way of its own.
  bool doubt_ = false;

  // What is known of the payload so far.
  std::string id_;
  bool id_integer_ = false;
  bool id_binary64_ = false;
  bool id_doubt_ = false;
  bool has_method_ = false;
  bool has_result_ = false;
  CallScan scan_;
};

// What the payload is.
inline CallScan ScanCall(std::string_view payload) { return JsonReader(payload).ReadCall(); }

// Whether the text is JSON: one value, with nothing but whitespace around it.
inline bool IsJson(std::string_view text) { return JsonReader(text).ReadText(); }

// Whether the payload, as far as it goes, says for sure what it is.
inline bool SaysWhatItIs(const CallScan& scan, std::string_view payload) {
  return scan.role != CallRole::kNone && scan.known_at <= payload.size();
}

// How many requests wait for their responses, how large their payloads are together, and for how
// long a request waits, as the tracer puts it. A request beyond that becomes a record of its own.
constexpr size_t kMaxWaitingCalls = 128;
constexpr size_t kMaxWaitingBytes = 1024 * 1024;
constexpr uint64_t kMaxWaitNs = 30ULL * 1000 * 1000 * 1000;

// A message, and what the model is told of its content.
struct CallMessage {
  Sent sent;
  // Whether the application compressed the content of the message by itself, in a way that the
  // tracer is expected to undo: a binary message that is one gzip member (RFC 1952), one zlib
  // stream (RFC 1950), or the next part of a zlib stream that goes over the binary messages of
  // its side and is flushed where each of them ends. `content` is what it compressed.
  bool inflated = false;
  std::string content;
};

// The record of a message that is not joined with another one.
inline Record MessageRecord(const CallMessage& message, const Connection& conn,
                            const Limits& limits) {
  Record record = FrameRecord(message.sent, conn, limits);
  if (message.inflated) {
    record.msg.payload = message.content.substr(0, limits.kept());
    record.msg.payload_size = message.content.size();
    record.msg.compressed = true;
    record.msg.removed = false;
  }
  return record;
}

// What the messages of a connection become, one after the other, in the order of their times:
//  - A request waits for its response. A response is joined with the request of the other side
//    that waits with the same id: the record is the one of the request, of the kind call, with
//    the payload of the response as its output.
//  - A request that uses the id of a request of its own side that still waits ends the wait of
//    that one. So does a message that comes more than 30 seconds after a request, and a request
//    that makes more than 128 requests wait, or more than 1 MiB of payloads as the records hold
//    them: the oldest ones give way. So does the close of the connection.
//  - A request whose wait ends without a response becomes a record of its own, and so does every
//    other message. A control frame is such a message, and does not count as one that comes
//    after a request.
class CallModel {
 public:
  CallModel(const Connection& conn, const Limits& limits) : conn_(conn), limits_(limits) {}

  // Takes the next message.
  void Hear(const CallMessage& message) {
    constexpr uint8_t kControlBit = 0x8;
    Record record = MessageRecord(message, conn_, limits_);
    if (message.sent.opcode & kControlBit) {
      records_.push_back(std::move(record));
      return;
    }

    const uint64_t now = record.msg.timestamp_ns;
    while (!waiting_.empty() && now > TimeOf(waiting_.front()) &&
           now - TimeOf(waiting_.front()) > kMaxWaitNs) {
      GiveUp(0);
    }

    const CallScan scan = ScanCall(record.msg.payload);
    if (!SaysWhatItIs(scan, record.msg.payload)) {
      records_.push_back(std::move(record));
      return;
    }
    const message_type_t side = record.msg.type;

    if (scan.role == CallRole::kRequest) {
      for (size_t i = 0; i < waiting_.size(); ++i) {
        if (waiting_[i].id == scan.id && waiting_[i].request.msg.type == side) {
          GiveUp(i);
          break;
        }
      }
      waiting_.push_back(Waiting{scan.id, std::move(record)});
      while (waiting_.size() > kMaxWaitingCalls || WaitingBytes() > kMaxWaitingBytes) {
        GiveUp(0);
      }
      return;
    }

    for (size_t i = 0; i < waiting_.size(); ++i) {
      if (waiting_[i].id == scan.id && waiting_[i].request.msg.type != side) {
        Record call = std::move(waiting_[i].request);
        call.kind = RecordKind::kCall;
        call.msg.end_timestamp_ns = record.msg.end_timestamp_ns;
        call.output = std::move(record.msg.payload);
        call.output_size = record.msg.payload_size;
        records_.push_back(std::move(call));
        waiting_.erase(waiting_.begin() + i);
        return;
      }
    }
    records_.push_back(std::move(record));
  }

  // The connection is closed.
  void Close() {
    while (!waiting_.empty()) {
      GiveUp(0);
    }
  }

  // The records so far, in the order in which it got known what each of them holds.
  const std::vector<Record>& records() const { return records_; }

 private:
  // A request that waits for its response.
  struct Waiting {
    std::string id;
    Record request;
  };

  static uint64_t TimeOf(const Waiting& waiting) { return waiting.request.msg.timestamp_ns; }

  size_t WaitingBytes() const {
    size_t bytes = 0;
    for (const Waiting& waiting : waiting_) {
      bytes += waiting.request.msg.payload.size();
    }
    return bytes;
  }

  // Ends the wait of a request without a response.
  void GiveUp(size_t index) {
    records_.push_back(std::move(waiting_[index].request));
    waiting_.erase(waiting_.begin() + index);
  }

  const Connection conn_;
  const Limits limits_;
  // The requests that wait, oldest first.
  std::vector<Waiting> waiting_;
  std::vector<Record> records_;
};

// The records of the messages of a connection that is closed after the last of them.
inline std::vector<Record> CallRecords(const std::vector<CallMessage>& messages,
                                       const Connection& conn, const Limits& limits) {
  CallModel model(conn, limits);
  for (const CallMessage& message : messages) {
    model.Hear(message);
  }
  model.Close();
  return model.records();
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
