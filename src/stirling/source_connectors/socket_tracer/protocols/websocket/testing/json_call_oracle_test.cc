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

#include <algorithm>
#include <cctype>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/escaping.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/call_model.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"

// Holds what the tracer reads off a payload against what the model of calls reads off it, for
// texts that are written by hand and for texts that are made in large numbers. The model reads
// JSON as RFC 8259 defines it. Where the RFC lets a reader refuse a text, or take it in a way
// of its own, the tracer is only held to say nothing, or what the model says.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

CallRole RoleOf(const JsonCall& call) {
  switch (call.role) {
    case JsonCall::Role::kRequest:
      return CallRole::kRequest;
    case JsonCall::Role::kResponse:
      return CallRole::kResponse;
    case JsonCall::Role::kNone:
      break;
  }
  return CallRole::kNone;
}

// A text as a failed expectation shows it: all of a short one, and the beginning of a long one.
std::string Show(std::string_view text) {
  constexpr size_t kMaxShown = 200;
  if (text.size() <= kMaxShown) {
    return absl::StrCat("\"", absl::CHexEscape(text), "\"");
  }
  return absl::StrCat(text.size(), " bytes that begin with \"",
                      absl::CHexEscape(text.substr(0, kMaxShown)), "\"");
}

std::string ShowCall(CallRole role, std::string_view id) {
  if (role == CallRole::kNone) {
    return id.empty() ? "nothing" : absl::StrCat("no call, with the id ", Show(id));
  }
  return absl::StrCat(role == CallRole::kRequest ? "a request" : "a response", " with the id ",
                      Show(id));
}

// Whether the tracer is held to give the id of the model byte for byte: an id that is a string,
// or an integer of 64 bits. Of another number the model only says that it is a number: the
// tests of numbers compare which of them the tracer takes for the same id.
bool HasAnIdToTheByte(const CallScan& scan) {
  return scan.role == CallRole::kNone || scan.id[0] == 's' || scan.id_integer;
}

// Whether the tracer says of a payload what the model says.
bool SameCall(const JsonCall& call, const CallScan& scan) {
  if (RoleOf(call) != scan.role) {
    return false;
  }
  if (!HasAnIdToTheByte(scan)) {
    return !call.id.empty() && call.id[0] == 'n';
  }
  return call.id == scan.id;
}

// Whether the tracer says of the text what the model says of it. What the text says for sure,
// the tracer says too. It may say nothing where the text holds what a reader may refuse, where
// the text stops in the value that says what it is, and where it ends with the number that is
// its id: the number could go on.
::testing::AssertionResult Agrees(std::string_view text) {
  const CallScan scan = ScanCall(text);
  const JsonCall call = ParseJsonCall(text);
  const bool nothing = call.role == JsonCall::Role::kNone;
  if (nothing && !call.id.empty()) {
    return ::testing::AssertionFailure()
           << "the tracer gives an id without a role for " << Show(text);
  }
  const bool sure = scan.role != CallRole::kNone && !scan.doubt && scan.end_complete &&
                    scan.known_at <= text.size();
  if (SameCall(call, scan) || (nothing && !sure)) {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure()
         << "the tracer says " << ShowCall(RoleOf(call), call.id) << ", the model says "
         << ShowCall(scan.role, scan.id) << (sure ? "" : ", or nothing,") << " of " << Show(text);
}

// A text, and what it is: this is written by hand, and the model is held to it before the
// tracer is held to the model.
struct Pinned {
  std::string text;
  CallRole role;
  std::string id;
};

Pinned Request(std::string text, std::string id) {
  return Pinned{std::move(text), CallRole::kRequest, std::move(id)};
}

Pinned Response(std::string text, std::string id) {
  return Pinned{std::move(text), CallRole::kResponse, std::move(id)};
}

Pinned None(std::string text) { return Pinned{std::move(text), CallRole::kNone, ""}; }

void ExpectPinned(const Pinned& pinned) {
  const CallScan scan = ScanCall(pinned.text);
  const bool known = SaysWhatItIs(scan, pinned.text);
  const CallRole role = known ? scan.role : CallRole::kNone;
  const std::string id = known ? scan.id : "";
  ASSERT_TRUE(role == pinned.role && id == pinned.id)
      << "the model says " << ShowCall(role, id) << " of " << Show(pinned.text) << ", which is "
      << ShowCall(pinned.role, pinned.id);
  EXPECT_TRUE(Agrees(pinned.text));
  // Nothing that the tracer may leave out is pinned.
  EXPECT_EQ(magic_enum::enum_name(RoleOf(ParseJsonCall(pinned.text))),
            magic_enum::enum_name(pinned.role))
      << "the tracer, of " << Show(pinned.text);
}

//-----------------------------------------------------------------------------
// Texts that are written by hand
//-----------------------------------------------------------------------------

// Whether the texts of a theme are JSON.
enum class Json {
  kAll,
  kSome,
  kNone,
};

struct Theme {
  std::string name;
  Json json;
  std::vector<Pinned> texts;
};

Theme RequestsAndResponses() {
  Theme theme{"requests and responses", Json::kAll, {}};
  theme.texts = {
      Request(R"({"id":1,"method":"m"})", "n1"),
      Response(R"({"id":1,"result":2})", "n1"),
      Response(R"({"id":1,"error":{"code":-32601,"message":"Method not found"}})", "n1"),
      // Messages of JSON-RPC 2.0, with a notification, and with an error that names no request.
      Request(R"({"jsonrpc":"2.0","method":"subtract","params":[42,23],"id":1})", "n1"),
      Response(R"({"jsonrpc":"2.0","result":19,"id":1})", "n1"),
      None(R"({"jsonrpc":"2.0","method":"update","params":[1,2,3,4,5]})"),
      None(R"({"jsonrpc":"2.0","error":{"code":-32700,"message":"Parse error"},"id":null})"),
      // Messages of the Chrome DevTools Protocol, with an event.
      Request(R"({"id":3,"method":"Runtime.evaluate","params":{"expression":"1+1"}})", "n3"),
      Response(R"({"id":3,"result":{"result":{"type":"number","value":2}}})", "n3"),
      None(R"({"method":"Runtime.consoleAPICalled","params":{"args":[]}})"),
      Request(R"({"id":"abc","method":"m"})", "sabc"),
      Request(R"({"id":"","method":"m"})", "s"),
      Request(R"({"id":7,"method":""})", "n7"),
      // A result and an error of every kind of value.
      Response(R"({"id":1,"result":null})", "n1"),
      Response(R"({"id":1,"result":true})", "n1"),
      Response(R"({"id":1,"result":false})", "n1"),
      Response(R"({"id":1,"result":0})", "n1"),
      Response(R"({"id":1,"result":-1.5e3})", "n1"),
      Response(R"({"id":1,"result":""})", "n1"),
      Response(R"({"id":1,"result":"s"})", "n1"),
      Response(R"({"id":1,"result":[]})", "n1"),
      Response(R"({"id":1,"result":{}})", "n1"),
      Response(R"({"id":1,"result":[1]})", "n1"),
      Response(R"({"id":1,"result":{"a":1}})", "n1"),
      Response(R"({"id":1,"error":null})", "n1"),
      Response(R"({"id":1,"error":"s"})", "n1"),
      Response(R"({"id":1,"error":5})", "n1"),
      Response(R"({"id":1,"error":[]})", "n1"),
      // A method that is no string is no method.
      None(R"({"id":1,"method":null})"),
      None(R"({"id":1,"method":true})"),
      None(R"({"id":1,"method":false})"),
      None(R"({"id":1,"method":1})"),
      None(R"({"id":1,"method":[]})"),
      None(R"({"id":1,"method":{}})"),
      None(R"({"id":1,"method":["m"]})"),
      None(R"({"id":1,"method":{"method":"m"}})"),
      Response(R"({"id":1,"method":null,"result":1})", "n1"),
      Response(R"({"id":1,"method":["m"],"error":{}})", "n1"),
      // An id that is no string and no number is no id.
      None(R"({"id":null,"method":"m"})"),
      None(R"({"id":true,"method":"m"})"),
      None(R"({"id":false,"method":"m"})"),
      None(R"({"id":[],"method":"m"})"),
      None(R"({"id":{},"method":"m"})"),
      None(R"({"id":[1],"method":"m"})"),
      None(R"({"id":{"id":1},"method":"m"})"),
      None(R"({"id":null,"result":1})"),
      None(R"({"id":[1],"result":1})"),
      // One of the two that make a call is not enough.
      None(R"({"id":1})"),
      None(R"({"method":"m"})"),
      None(R"({"result":1})"),
      None(R"({"error":{}})"),
      None(R"({"method":"m","result":1})"),
  };
  return theme;
}

Theme ValuesOfEveryKind() {
  Theme theme{"values of every kind", Json::kAll, {}};
  theme.texts = {
      Request(R"({"a":null,"b":true,"c":false,"d":0,"e":-1.5E+3,"f":"s","g":[],"h":{},)"
              R"("i":[null,true,false,0,-0.5e-2,"s",[],{},[[]],[{}]],)"
              R"("j":{"k":{"l":[{"m":1}]}},"id":5,"method":"m"})",
              "n5"),
      Response(R"({"a":[[[[[[[[1]]]]]]]],"b":{"c":{"d":{"e":{"f":{}}}}},"id":"x","error":0})",
               "sx"),
      // Members below the top level say nothing about the message.
      None(R"({"params":{"id":1,"method":"m"}})"),
      None(R"({"id":1,"params":{"result":1}})"),
      None(R"({"id":1,"a":{"method":"m"}})"),
      None(R"({"a":{"id":1},"method":"m"})"),
      None(R"({"a":[{"id":1}],"method":"m","b":[["id"]]})"),
      None(R"({"a":{"id":1,"method":"m","result":1,"error":1}})"),
      Request(R"({"a":[{"id":1,"method":"m"}],"id":2,"method":"n"})", "n2"),
      Request(R"({"params":{"id":8,"method":"x","result":1},"method":"m","id":"top"})", "stop"),
      Response(R"({"result":{"id":9},"id":1})", "n1"),
      Response(R"({"result":[[[{"id":1,"method":"m"}]]],"id":0})", "n0"),
      Response(R"({"error":{"id":"inner","method":"x"},"id":"outer"})", "souter"),
      // A name can be the empty string.
      Request(R"({"":0,"id":1,"method":"m"})", "n1"),
      Request(R"({"id":1,"":"","method":"m"})", "n1"),
      None(R"({"":1,"":"m"})"),
  };
  return theme;
}

// RFC 8259 leaves open what a reader makes of names that are not unique (section 4). The model
// says what the tracer is to make of them: see CallScan.
Theme NamesThatAreNotUnique() {
  Theme theme{"names that are not unique", Json::kAll, {}};
  theme.texts = {
      Request(R"({"id":1,"id":2,"method":"m"})", "n2"),
      Request(R"({"id":1,"method":"m","id":2})", "n1"),
      Request(R"({"id":1,"id":"a","method":"m"})", "sa"),
      Response(R"({"id":"a","id":1,"result":0})", "n1"),
      Response(R"({"id":"a","id":"b","id":"c","result":null})", "sc"),
      Request(R"({"id":1,"id":null,"method":"m"})", "n1"),
      Request(R"({"id":null,"id":1,"method":"m"})", "n1"),
      Request(R"({"id":1,"id":{},"method":"m"})", "n1"),
      Response(R"({"id":1,"id":[2],"result":1})", "n1"),
      Response(R"({"id":1,"id":true,"id":false,"error":0})", "n1"),
      Request(R"({"method":"a","method":"b","id":1})", "n1"),
      Request(R"({"method":"a","method":1,"id":1})", "n1"),
      Request(R"({"method":1,"method":"a","id":1})", "n1"),
      None(R"({"method":1,"method":2,"id":1})"),
      Request(R"({"id":1,"method":"m","result":1})", "n1"),
      Response(R"({"id":1,"result":1,"method":"m"})", "n1"),
      Request(R"({"method":"m","result":1,"id":1})", "n1"),
      Request(R"({"result":1,"method":"m","id":1})", "n1"),
      Response(R"({"result":1,"error":2,"id":1})", "n1"),
      Response(R"({"id":1,"result":1,"result":2})", "n1"),
      Response(R"({"result":1,"id":1,"id":2})", "n1"),
      Response(R"({"error":1,"id":"a","method":"m"})", "sa"),
  };
  return theme;
}

Theme Whitespace() {
  const std::string call = R"({"id":1,"method":"m"})";
  Theme theme{"whitespace", Json::kSome, {}};
  theme.texts = {
      // The four characters that are whitespace (RFC 8259, section 2), wherever they may be.
      Request(" " + call, "n1"),
      Request("\t\r\n " + call + " \n\r\t", "n1"),
      Request("{ \"id\" : 1 , \"method\" : \"m\" }", "n1"),
      Request("{\n\t\"id\"\r\n:\t1\n,\r\"method\"\n:\n\"m\"\n}\n", "n1"),
      Request("{\"id\":1 ,\"method\":\"m\"}", "n1"),
      Request("{\"method\":\"m\",\"id\":1\t}", "n1"),
      Response("{\"id\":1,\"result\": \t\r\n null}", "n1"),
      Response("{\"result\"\n:\n[\n]\n,\n\"id\"\n:\n\"a\"\n}", "sa"),
      // Whitespace in a string is a part of the string.
      Request("{\"id\":\" 1 \",\"method\":\"m\"}", "s 1 "),
      None("{\" id\":1,\"method\":\"m\"}"),
      // Other characters that look like space are none of the four.
      None("\v" + call),
      None("\f" + call),
      None("\xc2\xa0" + call),
      None(std::string(1, '\0') + call),
      None("{\v\"id\":1,\"method\":\"m\"}"),
      None("{\"id\"\f:1,\"method\":\"m\"}"),
      None("{\"id\":\xc2\xa0"
           "1,\"method\":\"m\"}"),
      None("{\"id\":1,\xe2\x80\x89\"method\":\"m\"}"),
      None(std::string("{\"id\":1,") + '\0' + "\"method\":\"m\"}"),
      // Behind what says what the message is, they change nothing.
      Request("{\"id\":1,\"method\":\"m\"\v}", "n1"),
      Request(call + "\f", "n1"),
  };
  return theme;
}

// A name is compared as the string that it stands for (RFC 8259, section 8.3), and member
// names of JSON-RPC 2.0 are compared with their case (section 2 of its specification).
Theme NamesWithEscapes() {
  Theme theme{"names with escapes", Json::kAll, {}};
  theme.texts = {
      Request(R"({"id":1,"\u006dethod":"m"})", "n1"),
      Request(R"({"id":1,"m\u0065thod":"m"})", "n1"),
      Request(R"({"id":1,"metho\u0064":"\u006d"})", "n1"),
      Request(R"({"id":1,"\u006D\u0065\u0074\u0068\u006F\u0064":"m"})", "n1"),
      Response(R"({"id":1,"\u0072esult":1})", "n1"),
      Response(R"({"id":1,"resul\u0074":[]})", "n1"),
      Response(R"({"id":1,"err\u006fr":{}})", "n1"),
      Response(R"({"id":"a","\u0065\u0072\u0072\u006F\u0072":null})", "sa"),
      // Names that are close to the ones that count.
      None(R"({"id":1,"method\u0000":"m"})"),
      None(R"({"id":1,"\u0000method":"m"})"),
      None(R"({"id":1,"Method":"m"})"),
      None(R"({"id":1,"METHOD":"m"})"),
      None(R"({"id":1,"\u004dethod":"m"})"),
      None(R"({"id":1,"method ":"m"})"),
      None(R"({"id":1," method":"m"})"),
      None(R"({"id":1,"methods":"m"})"),
      None(R"({"id":1,"meth":"m","od":"m"})"),
      None(R"({"id":1,"\\u006dethod":"m"})"),
      None(R"({"id":1,"results":1})"),
      None(R"({"id":1,"resul":1})"),
      None(R"({"id":1,"Result":1})"),
      None(R"({"id":1,"errors":1})"),
      None(R"({"id":1,"Error":1})"),
      None(R"({"id":1,"err":1,"or":1})"),
      None(R"({"ID":1,"method":"m"})"),
      None(R"({"Id":1,"method":"m"})"),
      None(R"({"iD":1,"result":1})"),
      None(R"({"id ":1,"method":"m"})"),
      None(R"({" id":1,"method":"m"})"),
      None(R"({"i d":1,"method":"m"})"),
      None(R"({"id\u0000":1,"method":"m"})"),
      None(R"({"\u0000id":1,"method":"m"})"),
      None(R"({"idid":1,"method":"m"})"),
  };
  return theme;
}

Theme IdsThatAreStrings() {
  const std::string smiley = "\xf0\x9f\x98\x80";
  Theme theme{"ids that are strings", Json::kSome, {}};
  theme.texts = {
      // Every escape that there is (RFC 8259, section 7).
      Request(R"({"id":"\"\\\/\b\f\n\r\t","method":"m"})", std::string("s\"\\/\b\f\n\r\t")),
      Request(R"({"id":"\u0041\u00e9\u00E9\u20ac\u20AC","method":"m"})",
              "sA\xc3\xa9\xc3\xa9\xe2\x82\xac\xe2\x82\xac"),
      Request(R"({"id":"a\u0000b","method":"m"})", std::string("sa\0b", 4)),
      Request(R"({"id":"\u0000","method":"m"})", std::string("s\0", 2)),
      Request(R"({"id":"\u001f\u007f\u0080\uffff","method":"m"})", "s\x1f\x7f\xc2\x80\xef\xbf\xbf"),
      // A character beyond U+FFFF, as a surrogate pair and as it is.
      Response(R"({"id":"\ud83d\ude00","result":1})", "s" + smiley),
      Response(R"({"id":"\uD83D\uDE00","result":1})", "s" + smiley),
      Response("{\"id\":\"" + smiley + "\",\"result\":1}", "s" + smiley),
      Request(R"({"id":"\ud800\udc00\udbff\udfff","method":"m"})",
              "s\xf0\x90\x80\x80\xf4\x8f\xbf\xbf"),
      // Characters of two, three and four bytes, and the one before the first that is no ASCII.
      Request("{\"id\":\"\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80\",\"method\":\"m\"}",
              "s\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80"),
      Request("{\"id\":\"a\x7f\",\"method\":\"m\"}", "sa\x7f"),
      // Strings that hold what looks like JSON, or like a number, or like nothing.
      Request(R"({"id":"{\"id\":1,\"method\":\"m\"}","method":"m"})", R"(s{"id":1,"method":"m"})"),
      Request(R"({"id":"id","method":"method"})", "sid"),
      Response(R"({"id":"1","result":"1"})", "s1"),
      Response(R"({"id":"1.0","result":1})", "s1.0"),
      Request(R"({"id":" ","method":"m"})", "s "),
      Request(R"({"id":"null","method":"m"})", "snull"),
      Request(R"({"id":"\\u0041","method":"m"})", R"(s\u0041)"),
      // What is no string.
      None(R"({"id":"a,"method":"m"})"),
      None(R"({"id":'a',"method":"m"})"),
      None(R"({"id":a,"method":"m"})"),
      None(R"({"id":"\x41","method":"m"})"),
      None(R"({"id":"\a","method":"m"})"),
      None(R"({"id":"\u12","method":"m"})"),
      None(R"({"id":"\u12G4","method":"m"})"),
      None(R"({"id":"\U0041","method":"m"})"),
      None(R"({"id":"\","method":"m"})"),
      None(R"({"id":"a)"
           "\n"
           R"(b","method":"m"})"),
  };
  return theme;
}

Theme IdsThatAreIntegers() {
  // Around the ends of what 32 bits, 53 bits and 64 bits hold, with and without a sign.
  constexpr std::string_view kIntegers[] = {
      "0",
      "1",
      "9",
      "10",
      "-1",
      "-10",
      "123456789",
      "2147483646",
      "2147483647",
      "2147483648",
      "-2147483647",
      "-2147483648",
      "-2147483649",
      "4294967294",
      "4294967295",
      "4294967296",
      "-4294967296",
      "9007199254740991",
      "9007199254740992",
      "9007199254740993",
      "-9007199254740993",
      "9223372036854775806",
      "9223372036854775807",
      "9223372036854775808",
      "-9223372036854775807",
      "-9223372036854775808",
      "18446744073709551614",
      "18446744073709551615",
  };
  Theme theme{"ids that are integers", Json::kAll, {}};
  for (const std::string_view integer : kIntegers) {
    const std::string id = absl::StrCat("n", integer);
    theme.texts.push_back(Request(absl::Substitute(R"({"id":$0,"method":"m"})", integer), id));
    theme.texts.push_back(Request(absl::Substitute(R"({"method":"m","id":$0})", integer), id));
    theme.texts.push_back(Response(absl::Substitute(R"({"result":[],"id":$0 })", integer), id));
  }
  // Zero has no sign.
  theme.texts.push_back(Request(R"({"id":-0,"method":"m"})", "n0"));
  return theme;
}

// Texts that are not JSON. Where a text stops being JSON behind what says what the message is,
// the message is what it is: a reader that stops there cannot know.
Theme TextsThatAreNotJson() {
  Theme theme{"texts that are not JSON", Json::kNone, {}};
  theme.texts = {
      None(""),
      None(" "),
      None("\n"),
      None("hello"),
      None("id"),
      None("{"),
      None("}"),
      None("{{"),
      None("{]"),
      None("["),
      None("]"),
      None(R"({"id")"),
      None(R"({"id":)"),
      None(R"({"id":1)"),
      None(R"({"id":1,)"),
      None(R"({"id":1,"method")"),
      None(R"({"id":1,"method":)"),
      None(R"({"id":1,"method":"m)"),
      None(R"({"id":1,"result")"),
      None(R"({"id":1,"result":)"),
      None(R"({"id":1,"result": )"),
      None(R"({id:1,method:"m"})"),
      None(R"({'id':1,'method':'m'})"),
      None(R"({"id":1 "method":"m"})"),
      None(R"({"id":1,,"method":"m"})"),
      None(R"({,"id":1,"method":"m"})"),
      None(R"({"id" 1,"method":"m"})"),
      None(R"({"id":1;"method":"m"})"),
      None(R"({"id"=1,"method":"m"})"),
      None(R"({"id"::1,"method":"m"})"),
      None(R"({/*c*/"id":1,"method":"m"})"),
      None("{\"id\":1,//c\n\"method\":\"m\"}"),
      None(R"(x{"id":1,"method":"m"})"),
      None(R"(({"id":1,"method":"m"}))"),
      None(R"([{"id":1,"method":"m"})"),
      None(R"({"a":1}{"id":1,"method":"m"})"),
      None(R"({"id":1}{"method":"m"})"),
      None(R"({"id":1},"method":"m"})"),
      None(R"({"id":1,"method":m})"),
      None(R"({"id":1,"method":'m'})"),
      None(R"({"id":tru,"method":"m"})"),
      None(R"({"id":1,"result":x})"),
      None(R"({"id":1,"result":})"),
      None(R"({"id":1,"result":,})"),
      None(R"({"a":nul,"id":1,"method":"m"})"),
      None(R"({"a":TRUE,"id":1,"method":"m"})"),
      None(R"({"a":truefalse,"id":1,"method":"m"})"),
      None(R"({"a":[1,],"id":1,"method":"m"})"),
      None(R"({"a":[,1],"id":1,"method":"m"})"),
      None(R"({"a":[1 2],"id":1,"method":"m"})"),
      None(R"({"a":[1:2],"id":1,"method":"m"})"),
      None(R"({"a":{"b"},"id":1,"method":"m"})"),
      None(R"({"a":{"b":},"id":1,"method":"m"})"),
      None(R"({"a":{"b":1,},"id":1,"method":"m"})"),
      None(R"({"a":{1:2},"id":1,"method":"m"})"),
      None(R"({"a":[}],"id":1,"method":"m"})"),
      None(R"({"a":{]},"id":1,"method":"m"})"),
      None(R"({"a":[[1]},"id":1,"method":"m"})"),
      None(R"({"a":"unterminated,"id":1,"method":"m"})"),
      None(R"({1:"a","id":1,"method":"m"})"),
      None(R"({null:1,"id":1,"method":"m"})"),
      None(R"({"a":01,"id":1,"method":"m"})"),
      None(R"({"a":1.,"id":1,"method":"m"})"),
      None(R"({"a":.5,"id":1,"method":"m"})"),
      None(R"({"a":+1,"id":1,"method":"m"})"),
      None(R"({"a":-,"id":1,"method":"m"})"),
      None(R"({"a":1e,"id":1,"method":"m"})"),
      None(R"({"a":1e+,"id":1,"method":"m"})"),
      None(R"({"a":0x10,"id":1,"method":"m"})"),
      None(R"({"a":1_000,"id":1,"method":"m"})"),
      None(R"({"a":NaN,"id":1,"method":"m"})"),
      None(R"({"a":Infinity,"id":1,"method":"m"})"),
      None(R"({"a":-Infinity,"id":1,"method":"m"})"),
      // A number that is the id, and that is no number of JSON.
      None(R"({"id":01,"method":"m"})"),
      None(R"({"id":+1,"method":"m"})"),
      None(R"({"id":.5,"method":"m"})"),
      None(R"({"id":0x10,"method":"m"})"),
      None(R"({"id":1.,"method":"m"})"),
      None(R"({"id":1e,"method":"m"})"),
      None(R"({"id":--1,"method":"m"})"),
      None(R"({"id":NaN,"method":"m"})"),
      None(R"({"method":"m","id":+1})"),
      None(R"({"method":"m","id":.5})"),
      None(R"({"method":"m","id":-})"),
      None(R"({"method":"m","id":1.})"),
      None(R"({"method":"m","id":1e})"),
      None(R"({"method":"m","id":1e+})"),
      None(R"({"method":"m","id":-a})"),
      // The text stops being JSON behind what says what the message is.
      Request(R"({"id":1,"method":"m")", "n1"),
      Request(R"({"id":1,"method":"m",})", "n1"),
      Request(R"({"id":1,"method":"m"})"
              "garbage",
              "n1"),
      Request(R"({"id":1,"method":"m"])", "n1"),
      Request(R"({"id":1,"method":"m"}{"id":2,"method":"n"})", "n1"),
      Request(R"({"method":"m","id":"a"x)", "sa"),
      Response(R"({"id":1,"result":[})", "n1"),
      Response(R"({"id":1,"result":{])", "n1"),
      Response(R"({"id":1,"result":1x})", "n1"),
      // A zero ends where the next digit begins, which is where the text stops being JSON.
      Request(R"({"method":"m","id":01})", "n0"),
      Request(R"({"method":"m","id":0x10})", "n0"),
      Request(R"({"method":"m","id":1.5.2})", "n15e-1"),
      Response(R"({"result":0,"id":-7-7})", "n-7"),
  };
  return theme;
}

Theme TextsThatAreNoObjects() {
  Theme theme{"texts that are no objects", Json::kAll, {}};
  theme.texts = {
      None("null"),
      None("true"),
      None("false"),
      None("0"),
      None("1"),
      None("-1.5"),
      None(R"("id")"),
      None(R"("")"),
      None(R"("{\"id\":1,\"method\":\"m\"}")"),
      None("[]"),
      None("[1]"),
      // A batch of JSON-RPC 2.0 is an array (section 6 of its specification), and is left
      // alone.
      None(R"([{"id":1,"method":"m"}])"),
      None(R"([{"id":1,"method":"a"},{"id":2,"method":"b"}])"),
      None(R"([{"id":1,"result":1}])"),
      None(R"([[{"id":1,"method":"m"}]])"),
      None(R"( [ {"id":1,"method":"m"} ] )"),
      None(R"(["id","method","result"])"),
      None("{}"),
      None("{ }"),
      None(" { } "),
  };
  return theme;
}

Theme IdInOtherPlaces() {
  Theme theme{"id in other names and in values", Json::kAll, {}};
  theme.texts = {
      None(R"({"idx":1,"method":"m"})"),
      None(R"({"uid":1,"method":"m"})"),
      None(R"({"id_":1,"method":"m"})"),
      None(R"({"_id":1,"result":1})"),
      None(R"({"\"id\"":1,"method":"m"})"),
      None(R"({"x":"id","method":"m"})"),
      None(R"({"x":"\"id\":1","method":"m"})"),
      None(R"({"method":"id","params":["id"]})"),
      None(R"({"result":"id"})"),
      None(R"({"result":{"id":1}})"),
      None(R"({"a":{"id":1},"method":"m"})"),
      None(R"({"method":"m","params":{"id":1}})"),
      None(R"({"id":{"id":1},"method":"m"})"),
      None(R"({"id":["id"],"result":"id"})"),
      Request(R"({"x":"id","id":"id","method":"id"})", "sid"),
      Response(R"({"result":"\"id\":2","id":1})", "n1"),
  };
  return theme;
}

// How many themes there are: each of them is a test.
constexpr size_t kThemes = 10;

const std::vector<Theme>& Themes() {
  static const auto* const themes = new std::vector<Theme>{
      RequestsAndResponses(),  ValuesOfEveryKind(), NamesThatAreNotUnique(), Whitespace(),
      NamesWithEscapes(),      IdsThatAreStrings(), IdsThatAreIntegers(),    TextsThatAreNotJson(),
      TextsThatAreNoObjects(), IdInOtherPlaces(),
  };
  return *themes;
}

class JsonCallThemesTest : public ::testing::TestWithParam<size_t> {};

TEST_P(JsonCallThemesTest, TextsAreWhatTheySay) {
  for (const Pinned& pinned : Themes()[GetParam()].texts) {
    ExpectPinned(pinned);
  }
}

std::string ThemeName(const ::testing::TestParamInfo<size_t>& info) {
  std::string name = Themes()[info.param].name;
  for (char& c : name) {
    if (!std::isalnum(static_cast<unsigned char>(c))) {
      c = '_';
    }
  }
  return name;
}

INSTANTIATE_TEST_SUITE_P(Themes, JsonCallThemesTest, ::testing::Range<size_t>(0, kThemes),
                         ThemeName);

TEST(JsonCallThemesListTest, AllThemesAreRun) { EXPECT_EQ(Themes().size(), kThemes); }

// The model reads JSON by itself, and is held to what the themes say of their texts.
TEST(JsonCallThemesListTest, TheModelKnowsWhatIsJson) {
  for (const Theme& theme : Themes()) {
    size_t json = 0;
    for (const Pinned& pinned : theme.texts) {
      const bool is_json = IsJson(pinned.text);
      json += is_json ? 1 : 0;
      EXPECT_FALSE(theme.json == Json::kAll && !is_json) << Show(pinned.text);
      EXPECT_FALSE(theme.json == Json::kNone && is_json) << Show(pinned.text);
    }
    if (theme.json == Json::kSome) {
      EXPECT_GT(json, 0U) << theme.name;
      EXPECT_LT(json, theme.texts.size()) << theme.name;
    }
  }
}

//-----------------------------------------------------------------------------
// The name of the id, written with escapes
//-----------------------------------------------------------------------------

// A name with an escape is the name that it stands for (RFC 8259, section 8.3), and that holds
// for the name of the id as for the others. A side that writes its messages this way is read
// by its peer like any other.
TEST(JsonCallOracleTest, AnEscapeInTheNameOfTheIdIsTheNameOfTheId) {
  const std::vector<Pinned> texts = {
      Request(R"({"\u0069d":1,"method":"m"})", "n1"),
      Request(R"({"i\u0064":1,"method":"m"})", "n1"),
      Request(R"({"\u0069\u0064":"a","method":"m"})", "sa"),
      Response(R"({"\u0069d":"a","result":1})", "sa"),
      Response(R"({"result":[],"i\u0064":7})", "n7"),
      // The same with the two letters in quotes somewhere else in the text.
      Request(R"({"note":"id","\u0069d":1,"method":"m"})", "n1"),
      Response(R"({"i\u0064":1,"result":{"id":2}})", "n1"),
  };
  for (const Pinned& pinned : texts) {
    ExpectPinned(pinned);
  }
}

//-----------------------------------------------------------------------------
// Characters in strings
//-----------------------------------------------------------------------------

// A control character is not written as it is in a string (RFC 8259, section 7), so that a
// text with one is not JSON. Written as an escape, it is a character like any other.
TEST(JsonCallOracleTest, ControlCharactersInStrings) {
  constexpr int kFirstNotControl = 0x20;
  for (int code = 0; code < kFirstNotControl; ++code) {
    const std::string raw(1, static_cast<char>(code));
    const std::string escaped = absl::StrCat("\\u00", absl::Hex(code, absl::kZeroPad2));
    for (const std::string_view format : {
             R"({"id":"a$0b","method":"m"})",
             R"({"i$0d":1,"method":"m"})",
             R"({"x$0":0,"id":1,"method":"m"})",
             R"({"x":"$0","id":1,"method":"m"})",
             R"({"x":["$0"],"id":1,"method":"m"})",
             R"({"id":1,"method":"m$0"})",
             R"({"method":"m","id":"$0"})",
         }) {
      const std::string with_raw = absl::Substitute(format, raw);
      EXPECT_EQ(ScanCall(with_raw).role, CallRole::kNone) << "the model, of " << Show(with_raw);
      EXPECT_EQ(ParseJsonCall(with_raw).role, JsonCall::Role::kNone) << Show(with_raw);
    }

    // The escape in the id, and in a name that is not the one of the id.
    const std::string id = absl::Substitute(R"({"id":"a$0b","method":"m"})", escaped);
    ExpectPinned(Request(id, absl::StrCat("sa", raw, "b")));
    const std::string name = absl::Substitute(R"({"x$0":0,"id":1,"result":"$0"})", escaped);
    ExpectPinned(Response(name, "n1"));
  }
}

// An escape of one half of a surrogate pair stands for no character, and bytes that are not
// UTF-8 are no JSON text. RFC 8259 does not say what a reader makes of either (sections 8.1
// and 8.2), so that the tracer is free to say nothing of such a text.
TEST(JsonCallOracleTest, StringsThatAReaderMayRefuse) {
  const std::vector<std::string> strings = {
      // Halves of surrogate pairs: one alone, two of the same kind, two in the wrong order.
      R"(\ud800)",
      R"(\udbff)",
      R"(\udc00)",
      R"(\udfff)",
      R"(\ud800a)",
      R"(a\udc00)",
      R"(\ud800\u0041)",
      R"(\ud800\ud800)",
      R"(\udc00\udc00)",
      R"(\udc00\ud800)",
      R"(\ud83d\ude00\ud83d)",
      // Bytes that are no UTF-8: a byte that is in no sequence, a sequence without its end, a
      // longer form of a shorter sequence, half of a surrogate pair, and a character beyond
      // U+10FFFF.
      "\xff",
      "\xfe",
      "\x80",
      "\xbf",
      "\xc3",
      "\xe2\x82",
      "\xf0\x9f\x98",
      "\xc0\xaf",
      "\xc1\xbf",
      "\xe0\x80\xaf",
      "\xf0\x80\x80\xaf",
      "\xed\xa0\x80",
      "\xed\xbf\xbf",
      "\xf4\x90\x80\x80",
      "\xf5\x80\x80\x80",
      "\xf8\x88\x80\x80\x80",
      "a\xc3(b",
  };
  for (const std::string& string : strings) {
    for (const std::string_view format : {
             R"({"id":"$0","method":"m"})",
             R"({"method":"m","id":"$0"})",
             R"({"id":1,"method":"$0"})",
             R"({"$0":0,"id":1,"method":"m"})",
             R"({"x":"$0","id":1,"result":1})",
             R"({"x":[{"y":"$0"}],"id":1,"result":1})",
             R"({"id":1,"result":"$0"})",
         }) {
      const std::string text = absl::Substitute(format, string);
      EXPECT_TRUE(Agrees(text));
    }
    // What the model is not sure of is what stands ahead of the role and the id.
    EXPECT_TRUE(ScanCall(absl::Substitute(R"({"id":"$0","method":"m"})", string)).doubt)
        << Show(string);
    EXPECT_FALSE(ScanCall(absl::Substitute(R"({"id":1,"method":"m","x":"$0"})", string)).doubt)
        << Show(string);
  }
}

// A reader may ignore a byte order mark ahead of a text (RFC 8259, section 8.1), or take the
// text for one that is not JSON.
TEST(JsonCallOracleTest, AByteOrderMarkMayBeIgnored) {
  constexpr std::string_view kMark = "\xef\xbb\xbf";
  for (const std::string_view text : {
           R"({"id":1,"method":"m"})",
           R"({"id":"a","result":[]})",
           R"({"method":"notification"})",
           R"([{"id":1,"method":"m"}])",
       }) {
    const std::string marked = absl::StrCat(kMark, text);
    const JsonCall call = ParseJsonCall(marked);
    EXPECT_TRUE(call.role == JsonCall::Role::kNone || SameCall(call, ScanCall(text)))
        << Show(marked);
  }
}

//-----------------------------------------------------------------------------
// Ids that are numbers
//-----------------------------------------------------------------------------

// Numbers in the ways in which they can be written, in groups of equal ones. Each number has at
// most 15 digits and is well inside of the range of binary64, so that a reader that keeps
// numbers as binary64 tells one group from the other.
const std::vector<std::vector<std::string_view>>& EqualNumbers() {
  static const auto* const groups = new std::vector<std::vector<std::string_view>>{
      {"0", "-0", "0.0", "-0.0", "0e0", "0E-5", "0.000e+3", "-0e1"},
      {"1", "1.0", "1.00", "1e0", "1E0", "1e+0", "1e-0", "10e-1", "0.1e1", "0.01E+2", "100e-2"},
      {"-1", "-1.0", "-10e-1", "-0.1E1"},
      {"10", "1e1", "1.0e1", "100e-1", "10.0"},
      {"100000", "1e5", "100000.0"},
      {"1000000", "1e6", "1E6", "1.0e6", "1000000.0", "10e5", "0.1e7"},
      {"-1000000", "-1e6", "-1000000.00"},
      {"1234567", "1234567.0", "1.234567e6", "12345670e-1"},
      {"1700000000000", "1.7e12", "17e11", "1700000000000.0"},
      {"2147483648", "2147483648.0", "2.147483648e9"},
      {"4294967296", "4294967296.0", "4294967296e0"},
      {"123456789012345", "1.23456789012345e14", "123456789012345.0"},
      {"0.5", "5e-1", "0.50", "50e-2"},
      {"-0.5", "-5e-1"},
      {"1.5", "15e-1", "1.50", "0.15e1"},
      {"0.1", "1e-1", "0.10", "10e-2"},
      {"1e21", "10e20", "1000000000000000000000", "1.0E+21"},
      {"1e-7", "0.0000001", "10e-8"},
      {"1e100", "10e99", "0.1e101"},
      {"1e-100", "0.1e-99", "10E-101"},
      // Numbers that differ from one of the above behind their sixth digit.
      {"1234567.5", "12345675e-1"},
      {"1234568.5"},
      {"1234568"},
      {"0.1234561"},
      {"0.1234562"},
      {"1.0000001"},
      {"1000001"},
      {"1700000000000.5"},
      {"1700000000001.5"},
      {"1700000000001"},
      {"1.000001e21"},
      {"1.000002e21", "1000002e15"},
      {"-0.5000001"},
      {"1.0000001e-7"},
      {"123456789012344"},
      {"1.000001e100"},
  };
  return *groups;
}

// The id that the tracer gives a request with the number as its id, and the one of the model.
std::string TracerIdOf(std::string_view number) {
  return ParseJsonCall(absl::Substitute(R"({"id":$0,"method":"m"})", number)).id;
}

CallScan ModelOf(std::string_view number) {
  return ScanCall(absl::Substitute(R"({"id":$0,"method":"m"})", number));
}

// The model takes the numbers of a group for one id, and the numbers of two groups for two.
TEST(JsonCallNumbersTest, TheModelKnowsWhichNumbersAreEqual) {
  const auto& groups = EqualNumbers();
  for (size_t i = 0; i < groups.size(); ++i) {
    for (const std::string_view number : groups[i]) {
      const CallScan scan = ModelOf(number);
      ASSERT_EQ(scan.role, CallRole::kRequest) << number;
      ASSERT_FALSE(scan.doubt) << number;
      ASSERT_TRUE(scan.id_binary64) << number;
      ASSERT_EQ(scan.id, ModelOf(groups[i][0]).id) << number << " and " << groups[i][0];
      for (size_t j = 0; j < i; ++j) {
        ASSERT_NE(scan.id, ModelOf(groups[j][0]).id) << number << " and " << groups[j][0];
      }
    }
  }
}

// Every number is an id, and a number.
TEST(JsonCallNumbersTest, NumbersAreIds) {
  for (const auto& group : EqualNumbers()) {
    for (const std::string_view number : group) {
      for (const std::string_view format : {
               R"({"id":$0,"method":"m"})",
               R"({"method":"m","id":$0})",
               R"({"id":$0,"result":$0})",
               R"({"result":$0,"id":$0 })",
               R"({"x":[$0,$0],"error":{"x":$0},"y":$0,"id":$0,"z":$0})",
           }) {
        const std::string text = absl::Substitute(format, number);
        const JsonCall call = ParseJsonCall(text);
        EXPECT_TRUE(Agrees(text));
        EXPECT_NE(call.role, JsonCall::Role::kNone) << Show(text);
        EXPECT_EQ(call.id.substr(0, 1), "n") << Show(text);
      }
    }
  }
}

// A number is the same id however it is written. RFC 8259 gives a number no meaning but its
// value (section 6), and the two sides of a connection need not write it the same way.
TEST(JsonCallNumbersTest, ANumberIsTheSameIdHoweverItIsWritten) {
  for (const auto& group : EqualNumbers()) {
    const std::string first = TracerIdOf(group[0]);
    for (const std::string_view number : group) {
      EXPECT_EQ(TracerIdOf(number), first) << number << " and " << group[0];
    }
  }
}

// Numbers that differ are different ids.
TEST(JsonCallNumbersTest, NumbersThatDifferAreDifferentIds) {
  constexpr size_t kMaxShown = 12;
  const auto& groups = EqualNumbers();
  size_t pairs = 0;
  size_t same = 0;
  for (size_t i = 0; i < groups.size(); ++i) {
    for (size_t j = 0; j < i; ++j) {
      for (const std::string_view first : groups[i]) {
        for (const std::string_view second : groups[j]) {
          ++pairs;
          const std::string id = TracerIdOf(first);
          if (id != TracerIdOf(second)) {
            continue;
          }
          ++same;
          if (same <= kMaxShown) {
            ADD_FAILURE() << first << " and " << second << " are both the id \"" << id << "\"";
          }
        }
      }
    }
  }
  EXPECT_EQ(same, 0U) << "of " << pairs << " pairs of numbers that differ";
}

// Numbers that a reader may refuse, or keep with fewer digits than they have: RFC 8259 lets a
// reader set limits on the range and on the precision of numbers (section 6). The tracer is free
// to say nothing of a text with such a number ahead of what says what the message is.
TEST(JsonCallNumbersTest, NumbersThatAReaderMayRefuse) {
  const std::vector<std::string> numbers = {
      "1e400",
      "-1e400",
      "1e309",
      "1.8e308",
      "0e400",
      "0e-400",
      "1e-400",
      "5e-324",
      "1e-999999",
      "1e999999999999999999999",
      "1e-999999999999999999999",
      "18446744073709551616",
      "-9223372036854775809",
      "123456789012345678901234567890",
      "-123456789012345678901234567890",
      "0.1234567890123456789",
      "9007199254740993.0",
      "1234567890123456.5",
      absl::StrCat("1", std::string(400, '0')),
      absl::StrCat("0.", std::string(400, '0'), "1"),
      absl::StrCat("1", std::string(5000, '0'), "e-5000"),
      absl::StrCat("0.", std::string(5000, '0'), "1e5001"),
  };
  for (const std::string& number : numbers) {
    ASSERT_TRUE(ModelOf(number).doubt) << "the model, of " << number;
    for (const std::string_view format : {
             R"({"id":$0,"method":"m"})",
             R"({"method":"m","id":$0})",
             R"({"x":$0,"id":1,"method":"m"})",
             R"({"x":[[$0]],"id":1,"result":1})",
             R"({"id":1,"result":$0})",
         }) {
      EXPECT_TRUE(Agrees(absl::Substitute(format, number)));
    }
  }
}

//-----------------------------------------------------------------------------
// Members in every order, and names that are not unique in every order
//-----------------------------------------------------------------------------

// Appends the texts of every ordered choice of up to `most` of the members to `texts`. A
// member is a name with its value.
void AppendArrangements(const std::vector<std::string>& members, size_t most, bool repeat,
                        std::vector<size_t>* chosen, std::vector<std::string>* texts) {
  std::string text = "{";
  for (size_t i = 0; i < chosen->size(); ++i) {
    absl::StrAppend(&text, i == 0 ? "" : ",", members[(*chosen)[i]]);
  }
  texts->push_back(text + "}");
  if (chosen->size() == most) {
    return;
  }
  for (size_t i = 0; i < members.size(); ++i) {
    if (!repeat && std::find(chosen->begin(), chosen->end(), i) != chosen->end()) {
      continue;
    }
    chosen->push_back(i);
    AppendArrangements(members, most, repeat, chosen, texts);
    chosen->pop_back();
  }
}

// The members of a call and other members, each at most once, in every order.
std::vector<std::string> MembersInEveryOrder(std::string_view id) {
  const std::vector<std::string> members = {
      absl::StrCat(R"("id":)", id),  R"("method":"m")", R"("params":{"id":9,"method":"x"})",
      R"("result":{"id":8})",        R"("error":null)", R"("jsonrpc":"2.0")",
      R"("extra":[1,{"result":2}])",
  };
  std::vector<size_t> chosen;
  std::vector<std::string> texts;
  AppendArrangements(members, 5, false, &chosen, &texts);
  return texts;
}

// How many of the texts the model takes for a request, and for a response.
struct Roles {
  size_t requests = 0;
  size_t responses = 0;
};

Roles CountRoles(const std::vector<std::string>& texts) {
  Roles roles;
  for (const std::string& text : texts) {
    const CallScan scan = ScanCall(text);
    const bool known = SaysWhatItIs(scan, text);
    roles.requests += known && scan.role == CallRole::kRequest ? 1 : 0;
    roles.responses += known && scan.role == CallRole::kResponse ? 1 : 0;
  }
  return roles;
}

TEST(JsonCallOracleTest, MembersInEveryOrder) {
  for (const std::string_view id : {"1", R"("a")", "-25", "null"}) {
    const std::vector<std::string> texts = MembersInEveryOrder(id);
    // One text without members, and 7 * 6 * ... texts with one to five of the seven.
    ASSERT_EQ(texts.size(), 1U + 7 + 42 + 210 + 840 + 2520);
    for (const std::string& text : texts) {
      ASSERT_TRUE(IsJson(text)) << Show(text);
      EXPECT_TRUE(Agrees(text));
    }
    const Roles roles = CountRoles(texts);
    if (id == "null") {
      EXPECT_EQ(roles.requests + roles.responses, 0U);
    } else {
      EXPECT_GT(roles.requests, 500U);
      EXPECT_GT(roles.responses, 500U);
      EXPECT_LT(roles.requests + roles.responses, texts.size());
    }
  }
}

TEST(JsonCallOracleTest, NamesThatAreNotUniqueInEveryOrder) {
  const std::vector<std::string> members = {
      R"("id":1)",     R"("id":"a")",   R"("id":null)",  R"("id":[2])", R"("method":"m")",
      R"("method":7)", R"("result":1)", R"("error":{})", R"("x":"id")",
  };
  std::vector<size_t> chosen;
  std::vector<std::string> texts;
  AppendArrangements(members, 4, true, &chosen, &texts);
  ASSERT_EQ(texts.size(), 1U + 9 + 81 + 729 + 6561);
  for (const std::string& text : texts) {
    ASSERT_TRUE(IsJson(text)) << Show(text);
    EXPECT_TRUE(Agrees(text));
  }
  const Roles roles = CountRoles(texts);
  EXPECT_GT(roles.requests, 500U);
  EXPECT_GT(roles.responses, 500U);
}

// Whitespace, and what looks like it, between all the tokens of a text.
TEST(JsonCallOracleTest, WhitespaceBetweenAllTokens) {
  const std::vector<std::vector<std::string>> tokens_of_texts = {
      {"{", R"("id")", ":", "12", ",", R"("method")", ":", R"("m")", "}"},
      {"{", R"("method")", ":", R"("m")", ",", R"("id")", ":", R"("a")", "}"},
      {"{", R"("id")", ":", "1", ",", R"("result")", ":", "[", "1", ",", "{", "}", "]", "}"},
      {"{", R"("error")", ":", "null", ",", R"("x")", ":", "{", R"("y")", ":", "true", "}", ",",
       R"("id")", ":", "-3", "}"},
      {"{", R"("params")", ":", "[", "]", ",", R"("jsonrpc")", ":", R"("2.0")", "}"},
  };
  const std::vector<std::string> gaps = {
      " ",
      "\t",
      "\n",
      "\r",
      " \t\r\n",
      "\n\n    ",
      "\v",
      "\f",
      "\b",
      std::string(1, '\0'),
      "\xc2\xa0",
      "\xe2\x80\x8b",
      "\xef\xbb\xbf",
      "/**/",
      "//\n",
      "#",
      ",",
  };
  size_t calls = 0;
  for (const std::vector<std::string>& tokens : tokens_of_texts) {
    for (const std::string& gap : gaps) {
      // The gap in one place, and in all places.
      for (size_t place = 0; place <= tokens.size() + 1; ++place) {
        std::string text;
        for (size_t i = 0; i <= tokens.size(); ++i) {
          if (i == place || place == tokens.size() + 1) {
            text.append(gap);
          }
          if (i < tokens.size()) {
            text.append(tokens[i]);
          }
        }
        EXPECT_TRUE(Agrees(text));
        calls += SaysWhatItIs(ScanCall(text), text) ? 1 : 0;
      }
    }
  }
  // Many of the texts are calls: whitespace changes nothing, and neither does what stands
  // behind the place where a text says what it is.
  EXPECT_GT(calls, 300U);
}

//-----------------------------------------------------------------------------
// Texts of which the end is missing
//-----------------------------------------------------------------------------

// The texts that are cut at every byte: the texts of the themes that are JSON, and the members
// of a call in every order.
std::vector<std::string> TextsToCut() {
  constexpr size_t kMaxSize = 4096;
  std::vector<std::string> texts;
  for (const Theme& theme : Themes()) {
    for (const Pinned& pinned : theme.texts) {
      if (IsJson(pinned.text) && pinned.text.size() <= kMaxSize) {
        texts.push_back(pinned.text);
      }
    }
  }
  for (const auto& group : EqualNumbers()) {
    for (const std::string_view number : group) {
      texts.push_back(absl::Substitute(R"({"method":"m","id":$0})", number));
      texts.push_back(absl::Substitute(R"({"id":"a","result":$0})", number));
    }
  }
  for (const std::string_view id : {"123", R"("abc")"}) {
    for (std::string& text : MembersInEveryOrder(id)) {
      texts.push_back(std::move(text));
    }
  }
  return texts;
}

// Where a text is cut, as far as the value goes that is read last before it is known what the
// text is.
enum class Cut {
  // Not in that value, or in one that is the same for the model and for the tracer.
  kElsewhere,
  // In a number that is the id.
  kInANumberThatIsTheId,
  // In a result or an error that is a string, a number, true, false or null.
  kInAResultThatIsNoContainer,
};

Cut WhereItIsCut(const CallScan& whole, size_t size) {
  if (whole.role == CallRole::kNone || size <= whole.end_begin || size >= whole.end_end) {
    return Cut::kElsewhere;
  }
  if (whole.end == CallEnd::kIdNumber) {
    return Cut::kInANumberThatIsTheId;
  }
  return whole.end == CallEnd::kResultScalar ? Cut::kInAResultThatIsNoContainer : Cut::kElsewhere;
}

// Cuts every text at every byte, and holds what the tracer says of the beginnings that are cut
// in the given way against what the model says of the whole text:
//  - From where the text says what it is, the tracer says what the whole text is.
//  - Ahead of that it says nothing, or what the whole text is, and never something else.
void ExpectCuts(Cut cut) {
  constexpr size_t kMaxShown = 12;
  size_t checked = 0;
  size_t failed = 0;
  for (const std::string& text : TextsToCut()) {
    const CallScan whole = ScanCall(text);
    ASSERT_TRUE(whole.role == CallRole::kNone || SaysWhatItIs(whole, text)) << Show(text);
    ASSERT_FALSE(whole.doubt) << Show(text);
    // Where the model only says of the id that it is a number, the id of a beginning is held
    // against the one that the tracer gives the whole text.
    const JsonCall of_whole = ParseJsonCall(text);

    for (size_t size = 0; size < text.size(); ++size) {
      const std::string_view beginning = std::string_view(text).substr(0, size);
      const bool known = whole.role != CallRole::kNone && size >= whole.known_at;

      // The model says of the beginning what it says of the whole text, from where it knows.
      const CallScan scan = ScanCall(beginning);
      ASSERT_EQ(SaysWhatItIs(scan, beginning), known)
          << "the model, of the first " << size << " bytes of " << Show(text);
      ASSERT_TRUE(!known || (scan.role == whole.role && scan.id == whole.id))
          << "the model, of the first " << size << " bytes of " << Show(text);

      if (WhereItIsCut(whole, size) != cut) {
        continue;
      }
      ++checked;
      const JsonCall call = ParseJsonCall(beginning);
      const bool nothing = call.role == JsonCall::Role::kNone && call.id.empty();
      const bool same =
          SameCall(call, whole) && (HasAnIdToTheByte(whole) || call.id == of_whole.id);
      if (same || (nothing && !known)) {
        continue;
      }
      ++failed;
      if (failed <= kMaxShown) {
        ADD_FAILURE() << "the tracer says " << ShowCall(RoleOf(call), call.id) << " of the first "
                      << size << " bytes of a text that is " << ShowCall(whole.role, whole.id)
                      << ", and that says so with " << whole.known_at << " bytes: " << Show(text);
      }
    }
  }
  EXPECT_EQ(failed, 0U) << "of " << checked << " beginnings of texts";
  EXPECT_GT(checked, 100U);
}

TEST(JsonCallCutsTest, ATextThatIsCutIsReadAsFarAsItSaysWhatItIs) { ExpectCuts(Cut::kElsewhere); }

// The first digits of a number are another number. A text that ends in the number that is its
// id does not say which id it has.
TEST(JsonCallCutsTest, ANumberThatIsCutIsNotTheIdThatItsFirstDigitsAre) {
  ExpectCuts(Cut::kInANumberThatIsTheId);
}

// A response says that it is one where its result or its error begins. That holds for a value
// of every kind: a long string that is cut is the result of a call like an object that is cut.
TEST(JsonCallCutsTest, AResultIsThereWhereItBegins) {
  ExpectCuts(Cut::kInAResultThatIsNoContainer);
}

// The texts that are cut hold every kind of value that can be read last.
TEST(JsonCallCutsTest, TheTextsEndInEveryKindOfValue) {
  size_t counts[6] = {};
  for (const std::string& text : TextsToCut()) {
    ++counts[static_cast<size_t>(ScanCall(text).end)];
  }
  for (const CallEnd end : {CallEnd::kNone, CallEnd::kIdString, CallEnd::kIdNumber,
                            CallEnd::kMethod, CallEnd::kResultScalar, CallEnd::kResultContainer}) {
    EXPECT_GT(counts[static_cast<size_t>(end)], 20U) << magic_enum::enum_name(end);
  }
}

//-----------------------------------------------------------------------------
// Values that are nested deep, and strings that are long
//-----------------------------------------------------------------------------

// How deep a peer can nest the values of a message of the size that the tracer keeps: the value
// of a test of the tracer by itself.
constexpr size_t kDeep = 260000;

// Arrays in arrays, objects in objects, and the two in turns, down to a depth.
std::string Opening(std::string_view form, size_t depth) {
  std::string text;
  text.reserve(form.size() * depth);
  for (size_t i = 0; i < depth; ++i) {
    text.append(form);
  }
  return text;
}

std::string Nested(std::string_view opening, std::string_view closing, size_t depth) {
  return absl::StrCat(Opening(opening, depth), "1", Opening(closing, depth));
}

TEST(JsonCallOracleTest, ValuesThatAreNestedDeep) {
  struct Form {
    std::string_view name;
    std::string_view opening;
    std::string_view closing;
  };
  constexpr Form kForms[] = {
      {"arrays", "[", "]"},
      {"objects", R"({"a":)", "}"},
      {"arrays and objects", R"([{"id":)", "}]"},
      {"objects with more members", R"({"id":0,"method":"x","result":)", R"(,"error":[]})"},
  };
  for (const Form& form : kForms) {
    for (const size_t depth : {size_t{1}, size_t{2}, size_t{17}, size_t{1000}, kDeep}) {
      const std::string name = absl::StrCat(depth, " ", form.name);
      const std::string whole = Nested(form.opening, form.closing, depth);
      const std::string open = Opening(form.opening, depth);
      // The last closing bracket of the other kind, and without it.
      std::string broken = whole;
      broken.back() = whole.back() == ']' ? '}' : ']';
      const std::string unclosed = whole.substr(0, whole.size() - 1);

      // The value as that of a member ahead of the id, of the id, of the method and of the
      // result, and as the whole text.
      ExpectPinned(Request(absl::StrCat(R"({"x":)", whole, R"(,"id":1,"method":"m"})"), "n1"));
      ExpectPinned(Response(absl::StrCat(R"({"result":)", whole, R"(,"id":"a"})"), "sa"));
      ExpectPinned(Response(absl::StrCat(R"({"id":1,"error":)", whole, "}"), "n1"));
      ExpectPinned(None(absl::StrCat(R"({"id":)", whole, R"(,"method":"m"})")));
      ExpectPinned(None(absl::StrCat(R"({"id":1,"method":)", whole, "}")));
      ExpectPinned(None(absl::StrCat(R"({"x":)", whole, "}")));
      ExpectPinned(None(absl::StrCat("[", whole, "]")));

      // Values that are not closed, or not closed as they were opened, are no JSON. Behind
      // the id and the beginning of the result, that changes nothing.
      ExpectPinned(None(absl::StrCat(R"({"x":)", open, R"(,"id":1,"method":"m"})")));
      ExpectPinned(None(absl::StrCat(R"({"x":)", unclosed, R"(,"id":1,"method":"m"})")));
      ExpectPinned(None(absl::StrCat(R"({"x":)", broken, R"(,"id":1,"method":"m"})")));
      ExpectPinned(None(absl::StrCat(R"({"result":)", broken, R"(,"id":1})")));
      ExpectPinned(None(absl::StrCat(R"({"x":)", open)));
      ExpectPinned(Response(absl::StrCat(R"({"id":1,"result":)", open), "n1"));
      ExpectPinned(Response(absl::StrCat(R"({"id":1,"result":)", broken, "}"), "n1"));
      if (::testing::Test::HasFailure()) {
        FAIL() << name;
      }
    }
  }
}

TEST(JsonCallOracleTest, StringsThatAreLong) {
  constexpr size_t kSize = 256 * 1024;
  const std::string plain(kSize, 'a');
  // The same letter, written as an escape each time.
  const std::string escaped = Opening(R"(\u0061)", kSize);
  const std::string id = absl::StrCat("s", plain);

  for (const std::string& string : {plain, escaped}) {
    const std::string quoted = absl::StrCat("\"", string, "\"");
    ExpectPinned(Request(absl::StrCat(R"({"x":)", quoted, R"(,"id":1,"method":"m"})"), "n1"));
    ExpectPinned(Request(absl::StrCat("{", quoted, R"(:0,"id":1,"method":"m"})"), "n1"));
    ExpectPinned(Request(
        absl::StrCat(R"({"x":[)", quoted, ",", quoted, R"(],"method":"m",)", R"("id":"a"})"),
        "sa"));
    ExpectPinned(Request(absl::StrCat(R"({"id":)", quoted, R"(,"method":"m"})"), id));
    ExpectPinned(Response(absl::StrCat(R"({"result":0,"id":)", quoted, "}"), id));
    ExpectPinned(Request(absl::StrCat(R"({"id":1,"method":)", quoted, "}"), "n1"));
    ExpectPinned(Response(absl::StrCat(R"({"id":1,"result":)", quoted, "}"), "n1"));
    ExpectPinned(Response(absl::StrCat(R"({"result":)", quoted, R"(,"id":1 })"), "n1"));
    // A name that is the one of the id with something behind it.
    ExpectPinned(None(absl::StrCat(R"({"id)", string, R"(":1,"method":"m"})")));

    // The same strings without their ends.
    ExpectPinned(None(absl::StrCat(R"({"x":")", string)));
    ExpectPinned(None(absl::StrCat(R"({"id":")", string)));
    ExpectPinned(None(absl::StrCat(R"({"method":"m","id":")", string)));
    ExpectPinned(None(absl::StrCat(R"({"id":1,"method":")", string)));
    ASSERT_FALSE(::testing::Test::HasFailure());
  }
}

//-----------------------------------------------------------------------------
// Texts of seeds
//-----------------------------------------------------------------------------

// Makes JSON texts from a seed: objects with the members of calls among other members, in the
// ways in which JSON can be written.
class TextsOfSeeds {
 public:
  explicit TextsOfSeeds(uint64_t seed) : rng_(seed) {}

  // An object that can be a call.
  std::string Message() {
    std::string text = Space();
    text.push_back('{');
    const uint64_t members = rng_.Below(7);
    for (uint64_t i = 0; i < members; ++i) {
      if (i > 0) {
        text.push_back(',');
      }
      text.append(Space());
      text.append(Member());
      text.append(Space());
    }
    text.push_back('}');
    text.append(Space());
    return text;
  }

 private:
  std::string Space() {
    constexpr std::string_view kSpaces[] = {"", "", "", " ", "\n", "\t", "\r\n", "  "};
    return std::string(kSpaces[rng_.Below(std::size(kSpaces))]);
  }

  // A name, with some of its letters written as escapes. The name of the id is never written
  // with one: see the test of that.
  std::string Name() {
    constexpr std::string_view kNames[] = {"id",    "id",     "method",  "method", "result",
                                           "error", "params", "jsonrpc", "x",      "",
                                           "Id",    "idx",    "methods", "results"};
    const std::string_view letters = kNames[rng_.Below(std::size(kNames))];
    std::string name = "\"";
    for (const char letter : letters) {
      if (letters != "id" && rng_.OneIn(6)) {
        absl::StrAppend(&name, "\\u00", absl::Hex(static_cast<uint8_t>(letter), absl::kZeroPad2));
      } else {
        name.push_back(letter);
      }
    }
    name.push_back('"');
    return name;
  }

  std::string String() {
    constexpr std::string_view kStrings[] = {
        "",         "a",       "id",   "method",         "result",
        "m",        "1",       "a b",  "\\\"",           "\\\\",
        "\\n",      "\\u00e9", "\\/",  "\\ud83d\\ude00", "{\\\"id\\\":1}",
        "\xc3\xa9", "[]",      "null",
    };
    return absl::StrCat("\"", kStrings[rng_.Below(std::size(kStrings))], "\"");
  }

  std::string Number() {
    constexpr std::string_view kNumbers[] = {
        "0",   "1",    "2",     "-1",    "10",         "12345",    "4294967296",
        "-0",  "1.5",  "-2.25", "1e3",   "1E+2",       "25e-1",    "9007199254740993",
        "0.0", "1.00", "100",   "-1000", "2147483648", "0.000001", "18446744073709551615",
    };
    return std::string(kNumbers[rng_.Below(std::size(kNumbers))]);
  }

  std::string Value(int depth) {
    const uint64_t kind = rng_.Below(depth > 0 ? 9 : 6);
    switch (kind) {
      case 0:
        return "null";
      case 1:
        return rng_.OneIn(2) ? "true" : "false";
      case 2:
      case 3:
        return Number();
      case 4:
      case 5:
        return String();
      case 6:
        return "{}";
      default:
        break;
    }
    // An array, or an object whose names are the ones that count at the top level.
    const bool array = kind == 7;
    std::string text(1, array ? '[' : '{');
    const uint64_t values = rng_.Below(4);
    for (uint64_t i = 0; i < values; ++i) {
      if (i > 0) {
        text.push_back(',');
      }
      text.append(Space());
      if (!array) {
        text.append(Name());
        text.append(Space());
        text.push_back(':');
        text.append(Space());
      }
      text.append(Value(depth - 1));
      text.append(Space());
    }
    text.push_back(array ? ']' : '}');
    return text;
  }

  std::string Member() {
    constexpr int kDepth = 3;
    std::string member = Name();
    const bool is_id = member == "\"id\"";
    const bool is_method = member.find("method") != std::string::npos;
    member.append(Space());
    member.push_back(':');
    member.append(Space());
    // Most ids are numbers and strings, and most methods are strings.
    if (is_id && !rng_.OneIn(4)) {
      member.append(rng_.OneIn(2) ? Number() : String());
    } else if (is_method && !rng_.OneIn(4)) {
      member.append(String());
    } else {
      member.append(Value(kDepth));
    }
    return member;
  }

  Rng rng_;
};

// A text with one small change: a byte that is changed, taken out, put in or put in twice, a
// part that is taken out, or an end that is missing.
std::string Changed(std::string text, Rng* rng) {
  // Bytes that mean something in JSON, and bytes that do not belong in it.
  constexpr char kBytes[] = "{}[]\",:\\ \n01-.eEtfnu/x\0\x1f\x7f\x80\xc3\xff";
  const size_t pos = rng->Below(text.size() + 1);
  const char byte = kBytes[rng->Below(sizeof(kBytes) - 1)];
  switch (rng->Below(6)) {
    case 0:
      if (pos < text.size()) {
        text[pos] = byte;
      }
      break;
    case 1:
      if (pos < text.size()) {
        text.erase(pos, 1);
      }
      break;
    case 2:
      text.insert(pos, 1, byte);
      break;
    case 3:
      text.insert(pos, 2, byte);
      break;
    case 4:
      text.erase(pos, rng->Below(8));
      break;
    default:
      text.resize(pos);
      break;
  }
  return text;
}

TEST(JsonCallOracleTest, TextsOfSeeds) {
  constexpr uint64_t kSeeds = 200;
  constexpr int kTextsOfASeed = 50;
  size_t requests = 0;
  size_t responses = 0;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    TextsOfSeeds texts(seed);
    for (int i = 0; i < kTextsOfASeed; ++i) {
      const std::string text = texts.Message();
      ASSERT_TRUE(IsJson(text)) << "seed " << seed << ", text " << i << ": " << Show(text);
      ASSERT_TRUE(Agrees(text)) << "seed " << seed << ", text " << i;
      const CallRole role = ScanCall(text).role;
      requests += role == CallRole::kRequest ? 1 : 0;
      responses += role == CallRole::kResponse ? 1 : 0;
    }
  }
  // The texts are calls often enough to say something about calls.
  EXPECT_GT(requests, 300U);
  EXPECT_GT(responses, 300U);
}

TEST(JsonCallOracleTest, TextsOfSeedsWithAChange) {
  constexpr uint64_t kSeeds = 200;
  constexpr int kTextsOfASeed = 20;
  constexpr int kChangesOfAText = 12;
  size_t not_json = 0;
  size_t calls = 0;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
    TextsOfSeeds texts(seed);
    Rng rng(seed);
    for (int i = 0; i < kTextsOfASeed; ++i) {
      const std::string text = texts.Message();
      for (int change = 0; change < kChangesOfAText; ++change) {
        // One change, and now and then a second and a third one.
        std::string changed = Changed(text, &rng);
        while (rng.OneIn(3)) {
          changed = Changed(std::move(changed), &rng);
        }
        ASSERT_TRUE(Agrees(changed))
            << "seed " << seed << ", text " << i << ", change " << change << " of " << Show(text);
        not_json += IsJson(changed) ? 0 : 1;
        calls += ScanCall(changed).role != CallRole::kNone ? 1 : 0;
      }
    }
  }
  EXPECT_GT(not_json, 10000U);
  EXPECT_GT(calls, 1000U);
}

// The tokens of an object in their places, and now and then another token, or none, in the
// place of one: most of what comes out is close to JSON, and much of it is not JSON.
constexpr std::string_view kNameTokens[] = {
    "\"id\"", "\"id\"", "\"method\"", "\"result\"", "\"error\"", "\"x\"",
};
constexpr std::string_view kValueTokens[] = {
    "1",    "-2",    "3.5", "0",  "\"s\"", "\"id\"",     "null",
    "true", "false", "[]",  "{}", "[1]",   "{\"id\":7}",
};
constexpr std::string_view kOtherTokens[] = {
    "{", "}", "[", "]", ",", ":", " ", "\n", "\"", "-", "e", ".",
};

std::string_view TokenOrAnother(std::string_view token, Rng* rng) {
  switch (rng->Below(12)) {
    case 0:
      return "";
    case 1:
      return kOtherTokens[rng->Below(std::size(kOtherTokens))];
    case 2:
      return kValueTokens[rng->Below(std::size(kValueTokens))];
    default:
      return token;
  }
}

TEST(JsonCallOracleTest, TokensOutOfPlace) {
  constexpr uint64_t kTexts = 40000;
  Rng rng(1);
  size_t calls = 0;
  size_t not_json = 0;
  for (uint64_t i = 0; i < kTexts; ++i) {
    std::string text(TokenOrAnother("{", &rng));
    const uint64_t members = rng.Between(1, 4);
    for (uint64_t member = 0; member < members; ++member) {
      if (member > 0) {
        text.append(TokenOrAnother(",", &rng));
      }
      const std::string_view name = kNameTokens[rng.Below(std::size(kNameTokens))];
      text.append(TokenOrAnother(name, &rng));
      text.append(TokenOrAnother(":", &rng));
      const std::string_view value = kValueTokens[rng.Below(std::size(kValueTokens))];
      text.append(TokenOrAnother(value, &rng));
    }
    text.append(TokenOrAnother("}", &rng));
    ASSERT_TRUE(Agrees(text)) << "text " << i;
    calls += ScanCall(text).role != CallRole::kNone ? 1 : 0;
    not_json += IsJson(text) ? 0 : 1;
  }
  EXPECT_GT(calls, 300U);
  EXPECT_GT(not_json, 10000U);
}

// Bytes of a seed, alone and behind the beginning of a call.
TEST(JsonCallOracleTest, BytesThatAreNoText) {
  constexpr uint64_t kTexts = 5000;
  Rng rng(2);
  for (uint64_t i = 0; i < kTexts; ++i) {
    const std::string bytes = rng.Bytes(rng.Below(64));
    for (const std::string_view beginning : {
             "",
             "{",
             R"({")",
             R"({"id":)",
             R"({"id":")",
             R"({"id":1,)",
             R"({"id":1,"method":)",
             R"({"id":1,"method":")",
             R"({"method":"m","id":)",
             R"({"id":1,"result":)",
             R"({"id":1,"method":"m")",
         }) {
      ASSERT_TRUE(Agrees(absl::StrCat(beginning, bytes))) << "text " << i;
    }
  }
}

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
