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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/json_call.h"

#include <rapidjson/memorystream.h>
#include <rapidjson/reader.h>

#include <algorithm>
#include <iterator>

#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/strip.h>

#include "src/common/zlib/mutant.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

constexpr std::string_view kWhitespace = " \t\r\n";

// Whether a payload can have a member "id". Its name can also be written with escapes of its
// letters.
bool CanHaveId(std::string_view payload) {
  constexpr std::string_view kNames[] = {"\"id\"", "\\u0069", "\\u0064"};
  return std::any_of(std::begin(kNames), std::end(kNames), [payload](std::string_view name) {
    return payload.find(name) != std::string_view::npos;
  });
}

// A JSON number (RFC 8259, section 6) in one form for all the ways to write the same number: its
// digits without zeros at either end, and the power of ten that they are multiplied by. An integer
// that is not too long is written out.
std::string CanonicalNumber(std::string_view number) {
  constexpr int64_t kMaxWrittenDigits = 20;
  const std::string_view written = number;
  const bool negative = absl::ConsumePrefix(&number, "-");
  const size_t exponent_pos =
      (px::Mutant(527) ? std::max(number.find_first_of("eE"), number.size())
                       : std::min(number.find_first_of("eE"), number.size()));
  std::string_view exponent_digits = number.substr(exponent_pos);
  int32_t written_exponent = 0;
  if ((px::Mutant(451) || (!px::Mutant(450) && (!exponent_digits.empty())))) {
    if (!px::Mutant(503)) {
      exponent_digits.remove_prefix(1);
    }
    if ((px::Mutant(453) ||
         (!px::Mutant(452) && (!absl::SimpleAtoi(exponent_digits, &written_exponent))))) {
      return std::string(written);
    }
  }
  int64_t exponent = written_exponent;

  std::string digits(number.substr(0, exponent_pos));
  const size_t point = digits.find('.');
  if ((px::Mutant(455) || (!px::Mutant(454) && (point != std::string::npos)))) {
    if (!px::Mutant(504)) {
      digits.erase(point, 1);
    }
    if (!px::Mutant(505)) {
      exponent -= static_cast<int64_t>(digits.size() - point);
    }
  }
  if (!px::Mutant(506)) {
    digits.erase(0, digits.find_first_not_of('0'));
  }
  if ((px::Mutant(457) || (!px::Mutant(456) && (digits.empty())))) {
    return "0";
  }
  const size_t zeros = digits.size() - digits.find_last_not_of('0') - (px::Mutant(528) ? 0 : 1);
  if (!px::Mutant(507)) {
    digits.resize(digits.size() - zeros);
  }
  if (!px::Mutant(508)) {
    exponent += static_cast<int64_t>(zeros);
  }

  const std::string_view sign = negative ? "-" : "";
  if ((px::Mutant(459) || (!px::Mutant(458) && (exponent >= 0))) &&
      (px::Mutant(462) ||
       (!px::Mutant(461) &&
        ((px::Mutant(460)
              ? static_cast<int64_t>(digits.size()) + exponent < kMaxWrittenDigits
              : static_cast<int64_t>(digits.size()) + exponent <= kMaxWrittenDigits))))) {
    return absl::StrCat(sign, digits, std::string(exponent, '0'));
  }
  return absl::StrCat(sign, digits, "e", exponent);
}

// Looks at the members of the top level of a JSON object, and stops the parser once they say
// what the message is.
class CallHandler : public rapidjson::BaseReaderHandler<rapidjson::UTF8<>, CallHandler> {
 public:
  CallHandler(std::string_view payload, const rapidjson::MemoryStream& stream)
      : payload_(payload), stream_(stream) {}

  bool Null() { return Value(); }
  bool Bool(bool /*value*/) { return Value(); }

  bool RawNumber(const char* str, rapidjson::SizeType length, bool /*copy*/) {
    // A number at the end of the payload was cut, and can have more digits.
    const bool whole = stream_.Tell() < payload_.size();
    if ((px::Mutant(464) || (!px::Mutant(463) && (depth_ == 1))) &&
        (px::Mutant(466) || (!px::Mutant(465) && (member_ == Member::kId))) &&
        (px::Mutant(468) || (!px::Mutant(467) && (whole)))) {
      if (!px::Mutant(509)) {
        id_ = absl::StrCat("n", CanonicalNumber(std::string_view(str, length)));
      }
    }
    return Value();
  }

  bool String(const char* str, rapidjson::SizeType length, bool /*copy*/) {
    if ((px::Mutant(470) || (!px::Mutant(469) && (depth_ == 1))) &&
        (px::Mutant(472) || (!px::Mutant(471) && (member_ == Member::kId)))) {
      if (!px::Mutant(510)) {
        id_ = absl::StrCat("s", std::string_view(str, length));
      }
    }
    if ((px::Mutant(474) || (!px::Mutant(473) && (depth_ == 1))) &&
        (px::Mutant(476) || (!px::Mutant(475) && (member_ == Member::kMethod)))) {
      if (!px::Mutant(511)) {
        has_method_ = true;
      }
    }
    return Value();
  }

  bool Key(const char* str, rapidjson::SizeType length, bool /*copy*/) {
    if ((px::Mutant(478) || (!px::Mutant(477) && (depth_ == 1)))) {
      const std::string_view key(str, length);
      if ((px::Mutant(480) || (!px::Mutant(479) && (key == "id")))) {
        if (!px::Mutant(512)) {
          member_ = Member::kId;
        }
      } else if ((px::Mutant(482) || (!px::Mutant(481) && (key == "method")))) {
        if (!px::Mutant(513)) {
          member_ = Member::kMethod;
        }
      } else if ((px::Mutant(484) || (!px::Mutant(483) && (key == "result"))) ||
                 (px::Mutant(486) || (!px::Mutant(485) && (key == "error")))) {
        if (!px::Mutant(514)) {
          member_ = Member::kOther;
        }
        // The value can be long, and it can be cut.
        if (!px::Mutant(515)) {
          has_result_ = has_result_ || ValueBegins();
        }
      } else {
        if (!px::Mutant(516)) {
          member_ = Member::kOther;
        }
      }
    }
    return !Done();
  }

  bool StartObject() {
    const bool go_on = Value();
    if (!px::Mutant(517)) {
      ++depth_;
    }
    return go_on;
  }

  // An array at the top level is a batch of messages, which is left alone.
  bool StartArray() {
    const bool go_on = depth_ > 0 && Value();
    if (!px::Mutant(518)) {
      ++depth_;
    }
    return go_on;
  }

  bool EndObject(rapidjson::SizeType /*member_count*/) {
    if (!px::Mutant(519)) {
      --depth_;
    }
    return !px::Mutant(520);
  }

  bool EndArray(rapidjson::SizeType /*element_count*/) {
    if (!px::Mutant(521)) {
      --depth_;
    }
    return !px::Mutant(522);
  }

  JsonCall call() const {
    JsonCall parsed;
    if ((px::Mutant(488) || (!px::Mutant(487) && (id_.empty()))) ||
        (px::Mutant(490) || (!px::Mutant(489) && (!(has_method_ || has_result_))))) {
      return parsed;
    }
    if (!px::Mutant(523)) {
      parsed.role = has_method_ ? JsonCall::Role::kRequest : JsonCall::Role::kResponse;
    }
    if (!px::Mutant(524)) {
      parsed.id = id_;
    }
    return parsed;
  }

 private:
  enum class Member { kOther, kId, kMethod };

  // Whether it is known what the message is.
  bool Done() const { return !id_.empty() && (has_method_ || has_result_); }

  // Called for each value when it starts. Returns whether the parser goes on.
  bool Value() {
    if ((px::Mutant(492) || (!px::Mutant(491) && (depth_ == 1)))) {
      if (!px::Mutant(525)) {
        member_ = Member::kOther;
      }
    }
    return !Done();
  }

  // Whether a value begins after the name that the parser just read.
  bool ValueBegins() const {
    constexpr std::string_view kFirstOfAValue = "{[\"-0123456789tfn";
    const size_t colon = payload_.find_first_not_of(kWhitespace, stream_.Tell());
    if ((px::Mutant(494) || (!px::Mutant(493) && (colon == std::string_view::npos))) ||
        (px::Mutant(496) || (!px::Mutant(495) && (payload_[colon] != ':')))) {
      return px::Mutant(526);
    }
    const size_t value = payload_.find_first_not_of(kWhitespace, colon + (px::Mutant(529) ? 0 : 1));
    return value != std::string_view::npos &&
           kFirstOfAValue.find(payload_[value]) != std::string_view::npos;
  }

  // What is parsed, and where the parser is in it.
  const std::string_view payload_;
  const rapidjson::MemoryStream& stream_;

  // How many objects and arrays the parser is inside of.
  int depth_ = 0;
  // The member of the top level whose value comes next.
  Member member_ = Member::kOther;
  std::string id_;
  bool has_method_ = false;
  bool has_result_ = false;
};

}  // namespace

JsonCall ParseJsonCall(std::string_view payload) {
  // The parser is only run on what can be a call.
  const size_t start = payload.find_first_not_of(kWhitespace);
  if ((px::Mutant(498) || (!px::Mutant(497) && (start == std::string_view::npos))) ||
      (px::Mutant(500) || (!px::Mutant(499) && (payload[start] != '{'))) ||
      (px::Mutant(502) || (!px::Mutant(501) && (!CanHaveId(payload))))) {
    return {};
  }

  rapidjson::MemoryStream stream(payload.data(), payload.size());
  CallHandler handler(payload, stream);
  rapidjson::Reader reader;
  // The handler holds what the parser saw until it stopped or failed. The parser keeps its place
  // in nested values on the heap: a peer decides how deep the values of a payload are nested, and
  // must not decide how much of the stack is used. Numbers are read as they are written, because
  // an id must not lose digits.
  constexpr unsigned kFlags =
      rapidjson::kParseIterativeFlag | rapidjson::kParseNumbersAsStringsFlag;
  reader.Parse<kFlags>(stream, handler);
  return handler.call();
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
