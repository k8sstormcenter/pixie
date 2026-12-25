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

#include <absl/strings/str_cat.h>

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

constexpr std::string_view kIdKey = "\"id\"";

// Looks at the members of the top level of a JSON object, and stops the parser once they say
// what the message is.
class CallHandler : public rapidjson::BaseReaderHandler<rapidjson::UTF8<>, CallHandler> {
 public:
  bool Null() { return Value(); }
  bool Bool(bool /*value*/) { return Value(); }
  bool Int(int value) { return Number(value); }
  bool Uint(unsigned value) { return Number(value); }
  bool Int64(int64_t value) { return Number(value); }
  bool Uint64(uint64_t value) { return Number(value); }
  bool Double(double value) { return Number(value); }

  bool String(const char* str, rapidjson::SizeType length, bool /*copy*/) {
    if (depth_ == 1 && member_ == Member::kId) {
      id_ = absl::StrCat("s", std::string_view(str, length));
    }
    if (depth_ == 1 && member_ == Member::kMethod) {
      has_method_ = true;
    }
    return Value();
  }

  bool Key(const char* str, rapidjson::SizeType length, bool /*copy*/) {
    if (depth_ == 1) {
      const std::string_view key(str, length);
      if (key == "id") {
        member_ = Member::kId;
      } else if (key == "method") {
        member_ = Member::kMethod;
      } else if (key == "result" || key == "error") {
        member_ = Member::kResult;
      } else {
        member_ = Member::kOther;
      }
    }
    return true;
  }

  bool StartObject() {
    const bool go_on = Value();
    ++depth_;
    return go_on;
  }

  // An array at the top level is a batch of messages, which is left alone.
  bool StartArray() {
    const bool go_on = depth_ > 0 && Value();
    ++depth_;
    return go_on;
  }

  bool EndObject(rapidjson::SizeType /*member_count*/) {
    --depth_;
    return true;
  }

  bool EndArray(rapidjson::SizeType /*element_count*/) {
    --depth_;
    return true;
  }

  JsonCall call() const {
    JsonCall parsed;
    if (id_.empty() || !(has_method_ || has_result_)) {
      return parsed;
    }
    parsed.role = has_method_ ? JsonCall::Role::kRequest : JsonCall::Role::kResponse;
    parsed.id = id_;
    return parsed;
  }

 private:
  enum class Member { kOther, kId, kMethod, kResult };

  template <typename TNumber>
  bool Number(TNumber value) {
    if (depth_ == 1 && member_ == Member::kId) {
      id_ = absl::StrCat("n", value);
    }
    return Value();
  }

  // Called for each value when it starts. Returns whether the parser goes on.
  bool Value() {
    if (depth_ == 0) {
      return true;
    }
    if (depth_ == 1) {
      has_result_ = has_result_ || member_ == Member::kResult;
      member_ = Member::kOther;
    }
    return id_.empty() || !(has_method_ || has_result_);
  }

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
  const size_t start = payload.find_first_not_of(" \t\r\n");
  if (start == std::string_view::npos || payload[start] != '{' ||
      payload.find(kIdKey) == std::string_view::npos) {
    return {};
  }

  CallHandler handler;
  rapidjson::Reader reader;
  rapidjson::MemoryStream stream(payload.data(), payload.size());
  // The handler holds what the parser saw until it stopped or failed. The parser keeps its place
  // in nested values on the heap: a peer decides how deep the values of a payload are nested, and
  // must not decide how much of the stack is used.
  reader.Parse<rapidjson::kParseIterativeFlag>(stream, handler);
  return handler.call();
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
