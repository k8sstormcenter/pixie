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

#include <string>
#include <string_view>

#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

using Role = JsonCall::Role;

TEST(JsonCallTest, Request) {
  JsonCall call = ParseJsonCall(R"({"jsonrpc":"2.0","method":"sum","params":[1,2],"id":7})");
  EXPECT_EQ(call.role, Role::kRequest);
  EXPECT_EQ(call.id, "n7");
}

TEST(JsonCallTest, Response) {
  JsonCall result = ParseJsonCall(R"({"jsonrpc":"2.0","result":{"id":"inner"},"id":7})");
  EXPECT_EQ(result.role, Role::kResponse);
  EXPECT_EQ(result.id, "n7");

  JsonCall error = ParseJsonCall(R"({"id":7,"error":{"code":-32601,"message":"none"}})");
  EXPECT_EQ(error.role, Role::kResponse);
  EXPECT_EQ(error.id, "n7");

  JsonCall null_result = ParseJsonCall(R"( {"id":7,"result":null} )");
  EXPECT_EQ(null_result.role, Role::kResponse);
}

TEST(JsonCallTest, IdIsANumberOrAString) {
  EXPECT_EQ(ParseJsonCall(R"({"id":"7","method":"m"})").id, "s7");
  EXPECT_EQ(ParseJsonCall(R"({"id":7,"method":"m"})").id, "n7");
  EXPECT_EQ(ParseJsonCall(R"({"id":-7,"method":"m"})").id, "n-7");
  EXPECT_EQ(ParseJsonCall(R"({"id":18446744073709551615,"method":"m"})").id,
            "n18446744073709551615");
  EXPECT_EQ(ParseJsonCall(R"({"id":"a\"b","method":"m"})").id, "sa\"b");
}

TEST(JsonCallTest, MembersBelowTheTopLevelDoNotCount) {
  JsonCall call = ParseJsonCall(R"({"params":{"id":1,"method":"m","result":2},"id":7})");
  EXPECT_EQ(call.role, Role::kNone);

  call = ParseJsonCall(R"({"params":[{"id":1}],"method":"m"})");
  EXPECT_EQ(call.role, Role::kNone);
}

TEST(JsonCallTest, NoCall) {
  // A notification has no id.
  EXPECT_EQ(ParseJsonCall(R"({"method":"tick","params":{}})").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"({"id":null,"method":"m"})").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"({"id":{"a":1},"method":"m"})").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"({"id":7,"type":"start"})").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"({"id":7,"method":5})").role, Role::kNone);
  // A batch.
  EXPECT_EQ(ParseJsonCall(R"([{"id":7,"method":"m"}])").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"("id")").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall("").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall("   ").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"(id=7&method=m)").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall(std::string("\x00\x01{\"id\":7}", 10)).role, Role::kNone);
}

TEST(JsonCallTest, PayloadThatWasCut) {
  JsonCall call = ParseJsonCall(R"({"id":7,"method":"Page.navigate","params":{"url":"http)");
  EXPECT_EQ(call.role, Role::kRequest);
  EXPECT_EQ(call.id, "n7");

  call = ParseJsonCall(R"({"id":7,"result":{"data":"iVBORw0KGgo)");
  EXPECT_EQ(call.role, Role::kResponse);
  EXPECT_EQ(call.id, "n7");

  // The id comes after the cut.
  call = ParseJsonCall(R"({"result":{"data":"iVBORw0KGgo)");
  EXPECT_EQ(call.role, Role::kNone);
  call = ParseJsonCall(R"({"method":"m","params":{"id":1,"x":"y)");
  EXPECT_EQ(call.role, Role::kNone);
}

TEST(JsonCallTest, NumberIsTheSameIdHoweverItIsWritten) {
  const auto id = [](std::string_view number) {
    return ParseJsonCall(absl::Substitute(R"({"id":$0,"method":"m"})", number)).id;
  };
  EXPECT_EQ(id("1000000"), "n1000000");
  EXPECT_EQ(id("1e6"), "n1000000");
  EXPECT_EQ(id("1000000.0"), "n1000000");
  EXPECT_EQ(id("0.10E7"), "n1000000");
  EXPECT_EQ(id("-0"), "n0");
  EXPECT_EQ(id("0.00"), "n0");
  EXPECT_EQ(id("-2.50"), "n-25e-1");
  EXPECT_EQ(id("1234567.5"), "n12345675e-1");
  EXPECT_EQ(id("1234568.5"), "n12345685e-1");
  // More digits than a number of the machine holds.
  EXPECT_EQ(id("123456789012345678901234567891"), "n123456789012345678901234567891e0");
  EXPECT_EQ(id("123456789012345678901234567892"), "n123456789012345678901234567892e0");
}

TEST(JsonCallTest, NumberThatWasCutIsNoId) {
  EXPECT_EQ(ParseJsonCall(R"({"method":"m","id":12)").role, JsonCall::Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"({"method":"m","id":12,)").id, "n12");
  EXPECT_EQ(ParseJsonCall(R"({"method":"m","id":12})").id, "n12");
}

TEST(JsonCallTest, ResultIsThereOnceItBegins) {
  EXPECT_EQ(ParseJsonCall(R"({"id":1,"result":"a long str)").role, JsonCall::Role::kResponse);
  EXPECT_EQ(ParseJsonCall(R"({"id":1,"result" : tr)").role, JsonCall::Role::kResponse);
  EXPECT_EQ(ParseJsonCall(R"({"id":1,"error":-)").role, JsonCall::Role::kResponse);
  EXPECT_EQ(ParseJsonCall(R"({"id":1,"result": )").role, JsonCall::Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"({"id":1,"result")").role, JsonCall::Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"({"id":1,"result":})").role, JsonCall::Role::kNone);
}

TEST(JsonCallTest, NameOfAMemberCanHaveEscapes) {
  const JsonCall call = ParseJsonCall(R"({"\u0069\u0064":7,"m\u0065thod":"m"})");
  EXPECT_EQ(call.role, JsonCall::Role::kRequest);
  EXPECT_EQ(call.id, "n7");
}

TEST(JsonCallTest, NotJSON) {
  EXPECT_EQ(ParseJsonCall(R"({"id":7,"method":"m")").role, Role::kRequest);
  EXPECT_EQ(ParseJsonCall(R"({"id" 7,"method":"m"})").role, Role::kNone);
  EXPECT_EQ(ParseJsonCall(R"({id:7,"id":8,"method":"m"})").role, Role::kNone);
}

TEST(JsonCallTest, ValuesThatAreNestedAsDeepAsAMessageIsLong) {
  // As many arrays or objects inside one another as fit into the largest payload that is kept.
  constexpr size_t kDepth = 260000;
  const std::string arrays = R"({"id":7,"params":)" + std::string(kDepth, '[');
  EXPECT_EQ(ParseJsonCall(arrays).role, Role::kNone);

  std::string objects = R"({"id":7,"params":)";
  for (size_t i = 0; i < kDepth; ++i) {
    objects.append(R"({"a":)");
  }
  EXPECT_EQ(ParseJsonCall(objects).role, Role::kNone);

  // What says what the message is can come after them.
  const std::string closed = R"({"id":7,"params":)" + std::string(kDepth, '[') +
                             std::string(kDepth, ']') + R"(,"method":"m"})";
  const JsonCall call = ParseJsonCall(closed);
  EXPECT_EQ(call.role, Role::kRequest);
  EXPECT_EQ(call.id, "n7");
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
