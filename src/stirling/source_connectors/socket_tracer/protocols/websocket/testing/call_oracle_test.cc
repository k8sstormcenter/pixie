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
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/call_model.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Gives the tracer connections on which the two sides call each other, with the messages cut
// into events in many ways, and expects the records each time that the model of calls makes of
// the messages that were sent.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

constexpr message_type_t kClient = message_type_t::kRequest;
constexpr message_type_t kServer = message_type_t::kResponse;
constexpr message_type_t kSides[] = {kClient, kServer};
constexpr Pipeline::Processing kProcessings[] = {Pipeline::Processing::kAtTheEnd,
                                                 Pipeline::Processing::kAfterEachEvent};

constexpr uint64_t kSecondNs = 1000ULL * 1000 * 1000;
// The time from one message to the next, if a test does not say another one.
constexpr uint64_t kStepNs = 1000;

// zlib is told the format of a stream by its number of window bits: 16 more than the number
// stand for the gzip format.
constexpr int kZlibFormat = MAX_WBITS;
constexpr int kGzipFormat = MAX_WBITS + 16;

message_type_t Other(message_type_t side) { return side == kClient ? kServer : kClient; }

// Deflates content the way an application does it by itself: into a stream in the zlib format
// (RFC 1950) or in the gzip format (RFC 1952), which it can flush where a message ends.
class Packer : public NotCopyMoveable {
 public:
  explicit Packer(int window_bits, int level = Z_DEFAULT_COMPRESSION) {
    constexpr int kMemLevel = 8;
    CHECK_EQ(deflateInit2(&stream_, level, Z_DEFLATED, window_bits, kMemLevel, Z_DEFAULT_STRATEGY),
             Z_OK);
  }

  ~Packer() { deflateEnd(&stream_); }

  z_stream* stream() { return &stream_; }

  // The bytes that the content adds to the stream. After them the stream is flushed
  // (Z_SYNC_FLUSH or Z_FULL_FLUSH), or it is ended (Z_FINISH).
  std::string Pack(std::string_view content, int flush) {
    constexpr size_t kBlockSize = 16384;
    stream_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(content.data()));
    stream_.avail_in = content.size();

    std::string out;
    char block[kBlockSize];
    while (true) {
      stream_.next_out = reinterpret_cast<Bytef*>(block);
      stream_.avail_out = kBlockSize;
      const int ret = deflate(&stream_, flush);
      CHECK(ret == Z_OK || ret == Z_STREAM_END || ret == Z_BUF_ERROR) << "deflate: " << ret;
      out.append(block, kBlockSize - stream_.avail_out);
      // zlib is done when it ends the stream, or when it leaves room in the block.
      if (flush == Z_FINISH ? ret == Z_STREAM_END : stream_.avail_out != 0) {
        break;
      }
    }
    return out;
  }

 private:
  z_stream stream_ = {};
};

// The content as one gzip member.
std::string Gzip(std::string_view content, int level = Z_DEFAULT_COMPRESSION) {
  Packer packer(kGzipFormat, level);
  return packer.Pack(content, Z_FINISH);
}

// The content as one gzip member with all the fields that the header of a member can have
// (RFC 1952, section 2.3).
std::string GzipWithAFullHeader(std::string_view content) {
  Packer packer(kGzipFormat);
  // One subfield: two bytes that identify it, the length of its data, and the data.
  Bytef extra[] = {'c', 'l', 4, 0, 'd', 'a', 't', 'a'};
  Bytef name[] = "call.json";
  Bytef comment[] = "a call";
  gz_header header = {};
  header.text = 1;
  header.time = 1;
  header.os = 3;
  header.extra = extra;
  header.extra_len = sizeof(extra);
  header.name = name;
  header.comment = comment;
  header.hcrc = 1;
  CHECK_EQ(deflateSetHeader(packer.stream(), &header), Z_OK);
  return packer.Pack(content, Z_FINISH);
}

// The content as one zlib stream.
std::string Zlib(std::string_view content, int level = Z_DEFAULT_COMPRESSION,
                 int window_bits = kZlibFormat) {
  Packer packer(window_bits, level);
  return packer.Pack(content, Z_FINISH);
}

// The content as one zlib stream that needs a dictionary to be inflated (RFC 1950, section 2.2).
std::string ZlibWithADictionary(std::string_view content) {
  constexpr std::string_view kDictionary = R"("method":"result":"id":)";
  Packer packer(kZlibFormat);
  CHECK_EQ(deflateSetDictionary(packer.stream(), reinterpret_cast<const Bytef*>(kDictionary.data()),
                                kDictionary.size()),
           Z_OK);
  return packer.Pack(content, Z_FINISH);
}

// The bytes with one of them changed.
std::string WithAnotherByteAt(size_t pos, std::string bytes) {
  CHECK_LT(pos, bytes.size());
  bytes[pos] ^= 0xff;
  return bytes;
}

// A connection whose messages are sent at times that the test chooses, with what the model is
// told about the content that the applications compressed by themselves.
class Talk {
 public:
  explicit Talk(const Connection& conn = {}, uint64_t seed = 1) : session_(conn, seed) {}

  const Connection& conn() const { return session_.conn(); }
  const std::vector<CallMessage>& messages() const { return messages_; }

  // The next message is sent this much later than it would be.
  void Wait(uint64_t ns) { next_ns_ += ns; }

  // The next message is sent this long after the last one.
  void NextAfter(uint64_t ns) { next_ns_ = last_ns_ + ns; }

  void Send(message_type_t type, uint8_t opcode, std::string_view payload,
            const Shape& shape = {}) {
    session_.Send(type, opcode, payload, shape);
    CallMessage message;
    message.sent = session_.sent().back();
    message.sent.timestamp_ns = next_ns_;
    messages_.push_back(std::move(message));
    last_ns_ = next_ns_;
    next_ns_ += kStepNs;
  }

  void Client(std::string_view payload) { Send(kClient, kOpText, payload); }
  void Server(std::string_view payload) { Send(kServer, kOpText, payload); }

  // Sends a binary message with content that the application compressed by itself, and that
  // the tracer is expected to show as it was before that.
  void SendPacked(message_type_t type, std::string_view packed, std::string_view content,
                  const Shape& shape = {}) {
    Send(type, kOpBinary, packed, shape);
    messages_.back().inflated = true;
    messages_.back().content = std::string(content);
  }

  // The events of the connection: one for each message, at the time of the message.
  std::vector<Chunk> Events() const {
    std::vector<Sent> sent;
    for (const CallMessage& message : messages_) {
      sent.push_back(message.sent);
    }
    return WholeWrites(sent);
  }

 private:
  Session session_;
  std::vector<CallMessage> messages_;
  uint64_t last_ns_ = 0;
  uint64_t next_ns_ = kStepNs;
};

Connection Deflate() {
  Connection conn;
  conn.path = "/calls";
  conn.extensions = "permessage-deflate";
  return conn;
}

// A request, and a response. The id is given as it is written in JSON.
std::string Call(std::string_view id, std::string_view method = "m") {
  return absl::Substitute(R"({"id":$0,"method":"$1"})", id, method);
}

std::string Reply(std::string_view id, std::string_view result = "{}") {
  return absl::Substitute(R"({"id":$0,"result":$1})", id, result);
}

// A request and a response of the given size, with the id ahead of what fills them up, or
// behind it.
std::string LongCall(std::string_view id, size_t size, bool id_first = true) {
  const std::string_view format = id_first ? R"({"id":$0,"method":"m","params":"$1"})"
                                           : R"({"method":"m","params":"$1","id":$0})";
  const size_t bare = absl::Substitute(format, id, "").size();
  CHECK_GE(size, bare);
  return absl::Substitute(format, id, std::string(size - bare, 'p'));
}

std::string LongReply(std::string_view id, size_t size, bool id_first = true) {
  const std::string_view format =
      id_first ? R"({"id":$0,"result":{"data":"$1"}})" : R"({"result":{"data":"$1"},"id":$0})";
  const size_t bare = absl::Substitute(format, id, "").size();
  CHECK_GE(size, bare);
  return absl::Substitute(format, id, std::string(size - bare, 'r'));
}

size_t CountCalls(const std::vector<Record>& records) {
  return std::count_if(records.begin(), records.end(),
                       [](const Record& record) { return record.kind == RecordKind::kCall; });
}

void Append(std::vector<Record> more, std::vector<Record>* records) {
  for (Record& record : more) {
    records->push_back(std::move(record));
  }
}

std::vector<std::string> Lines(const std::vector<Record>& records) {
  std::vector<std::string> lines;
  for (const Record& record : records) {
    lines.push_back(Describe(record));
  }
  return lines;
}

::testing::AssertionResult SameLines(const std::vector<std::string>& actual,
                                     const std::vector<std::string>& expected) {
  if (actual == expected) {
    return ::testing::AssertionSuccess();
  }
  const size_t common = std::min(actual.size(), expected.size());
  size_t first = 0;
  while (first < common && actual[first] == expected[first]) {
    ++first;
  }
  return ::testing::AssertionFailure()
         << actual.size() << " records, expected " << expected.size()
         << "; the first difference is at record " << first
         << "\n  actual:   " << (first < actual.size() ? actual[first] : "(none)")
         << "\n  expected: " << (first < expected.size() ? expected[first] : "(none)");
}

// Whether the records are the expected ones, in any order. A call is one record of what two sides
// sent, so that the records are not compared side by side, as SameRecords() does it. Their order
// says nothing: the table that they go to is in the order of their times.
::testing::AssertionResult SameInAnyOrder(const std::vector<Record>& actual,
                                          const std::vector<Record>& expected) {
  std::vector<std::string> actual_lines = Lines(actual);
  std::vector<std::string> expected_lines = Lines(expected);
  std::sort(actual_lines.begin(), actual_lines.end());
  std::sort(expected_lines.begin(), expected_lines.end());
  return SameLines(actual_lines, expected_lines);
}

// The sizes of the events that a connection is cut into. One byte in an event is tried for the
// connections that do not take too long that way.
std::vector<size_t> EventSizes(size_t longest) {
  if (longest <= 6000) {
    return {1, 3, 126, 1000};
  }
  if (longest <= 200000) {
    return {251, 4096, 30720};
  }
  return {30720, 65536};
}

class CallOracleTest : public ::testing::Test {
 protected:
  void SetUp() override {
    payload_limit_ = FLAGS_websocket_payload_limit_bytes;
    reconstruction_limit_ = FLAGS_websocket_reconstruction_limit_bytes;
    FLAGS_stirling_websocket_reconstruct_messages = true;
  }

  void TearDown() override {
    FLAGS_stirling_websocket_reconstruct_messages = false;
    FLAGS_websocket_payload_limit_bytes = payload_limit_;
    FLAGS_websocket_reconstruction_limit_bytes = reconstruction_limit_;
  }

  // The records that the model makes of the connection, with the limits that the flags give.
  static std::vector<Record> Expected(const Talk& talk) {
    return CallRecords(talk.messages(), talk.conn(), CurrentLimits());
  }

  static std::vector<Record> Run(const Talk& talk, const std::vector<Chunk>& chunks,
                                 Pipeline::Processing processing) {
    Pipeline pipeline(talk.conn());
    std::vector<Record> records = pipeline.Run(chunks, processing);
    EXPECT_EQ(pipeline.error_count(), 0);
    EXPECT_EQ(pipeline.invalid_frames(), 0);
    return records;
  }

  // Gives the tracer the connection whole and in events of many sizes, has it make records at
  // the end and after each event, and expects the records of the model each time. The seeds
  // are for events of random sizes after which records are made at random.
  static void ExpectModel(const Talk& talk, std::string_view name, uint64_t seeds = 3) {
    const std::vector<Record> expected = Expected(talk);
    const std::vector<Chunk> whole = talk.Events();
    for (const Pipeline::Processing processing : kProcessings) {
      ASSERT_TRUE(SameInAnyOrder(Run(talk, whole, processing), expected))
          << name << ": whole writes, records " << magic_enum::enum_name(processing);
    }

    const size_t longest = std::max(StreamSize(whole, kClient), StreamSize(whole, kServer));
    for (const size_t size : EventSizes(longest)) {
      const std::vector<Chunk> chunks = CutEvery(whole, size);
      for (const Pipeline::Processing processing : kProcessings) {
        ASSERT_TRUE(SameInAnyOrder(Run(talk, chunks, processing), expected))
            << name << ": events of " << size << " bytes, records "
            << magic_enum::enum_name(processing);
      }
    }

    for (uint64_t seed = 1; seed <= seeds; ++seed) {
      Rng rng(seed);
      const size_t max_size = longest <= 6000 ? rng.Between(1, 64) : rng.Between(200, 40000);
      const std::vector<Chunk> chunks = CutAtRandom(whole, max_size, &rng);
      Pipeline pipeline(talk.conn());
      const std::vector<Record> records = pipeline.RunAtRandom(chunks, rng.Between(1, 8), &rng);
      ASSERT_EQ(pipeline.error_count(), 0) << name << ": events of random sizes, seed " << seed;
      ASSERT_TRUE(SameInAnyOrder(records, expected))
          << name << ": events of random sizes, seed " << seed;
    }
  }

  uint32_t payload_limit_ = 0;
  uint32_t reconstruction_limit_ = 0;
};

//-----------------------------------------------------------------------------
// Requests and responses in the orders that the table gives
//-----------------------------------------------------------------------------

struct Step {
  message_type_t side = kClient;
  std::string payload;
  uint8_t opcode = kOpText;
  // The sizes of the frames of the message before the last one, and whether the message is
  // compressed with permessage-deflate.
  std::vector<size_t> frame_sizes;
  bool deflated = false;
};

Step FromClient(std::string_view payload, uint8_t opcode = kOpText) {
  Step step;
  step.side = kClient;
  step.payload = std::string(payload);
  step.opcode = opcode;
  return step;
}

Step FromServer(std::string_view payload, uint8_t opcode = kOpText) {
  Step step = FromClient(payload, opcode);
  step.side = kServer;
  return step;
}

Step InFrames(Step step, std::vector<size_t> frame_sizes) {
  step.frame_sizes = std::move(frame_sizes);
  return step;
}

Step Deflated(Step step) {
  step.deflated = true;
  return step;
}

struct Case {
  std::string name;
  std::vector<Step> steps;
  // How many calls the steps hold. This is counted by hand, and the model is held to it.
  size_t calls = 0;
  // Whether the two sides agreed on permessage-deflate.
  bool deflate = false;
};

// The payload of a close frame: the status code of a normal closure (RFC 6455, section 7.4.1),
// and a reason.
constexpr std::string_view kClosePayload(
    "\x03\xe8"
    "bye",
    5);

// How many cases there are. A test is made for each of them when the tests are listed, which is
// before the cases are.
constexpr size_t kCases = 35;

const std::vector<Case>& Cases() {
  static const auto* const cases = new std::vector<Case>{
      {"a call", {FromClient(Call("1")), FromServer(Reply("1"))}, 1},
      {"a call of the server", {FromServer(Call("1")), FromClient(Reply("1"))}, 1},
      {"the same id in both directions",
       {FromClient(Call("1", "a")), FromServer(Call("1", "b")), FromClient(Reply("1", R"("to b")")),
        FromServer(Reply("1", R"("to a")"))},
       2},
      {"the same id in both directions, answered in the other order",
       {FromClient(Call("1", "a")), FromServer(Call("1", "b")), FromServer(Reply("1", R"("to a")")),
        FromClient(Reply("1", R"("to b")"))},
       2},
      {"a response without a request", {FromServer(Reply("7"))}, 0},
      {"a response of the side that asked", {FromClient(Call("1")), FromClient(Reply("1"))}, 0},
      {"two responses to one request",
       {FromClient(Call("1")), FromServer(Reply("1", R"("first")")),
        FromServer(Reply("1", R"("second")"))},
       1},
      {"a response before its request", {FromServer(Reply("1")), FromClient(Call("1"))}, 0},
      {"an id that is used again",
       {FromClient(Call("1", "first")), FromClient(Call("1", "second")), FromServer(Reply("1"))},
       1},
      {"an id that is used again after its response",
       {FromClient(Call("1", "first")), FromServer(Reply("1", "1")),
        FromClient(Call("1", "second")), FromServer(Reply("1", "2"))},
       2},
      {"an id that each side uses again",
       {FromClient(Call("1", "a")), FromServer(Call("1", "b")), FromServer(Call("1", "c")),
        FromClient(Call("1", "d")), FromClient(Reply("1", R"("to c")")),
        FromServer(Reply("1", R"("to d")"))},
       2},
      {"responses in another order than their requests",
       {FromClient(Call("1")), FromClient(Call("2")), FromClient(Call("3")),
        FromServer(Reply("2", "2")), FromServer(Reply("3", "3")), FromServer(Reply("1", "1"))},
       3},
      {"notifications",
       {FromClient(R"({"jsonrpc":"2.0","method":"notify","params":[1]})"),
        FromServer(R"({"method":"event"})"), FromClient(Call("1")),
        FromServer(R"({"method":"progress","params":{"id":1,"result":0}})"),
        FromServer(Reply("1"))},
       1},
      {"batches",
       {FromClient(R"([{"id":1,"method":"a"},{"id":2,"method":"b"}])"),
        FromServer(R"([{"id":1,"result":1},{"id":2,"result":2}])"), FromClient(Call("1")),
        FromServer(R"([{"id":1,"result":0}])"), FromServer(Reply("1"))},
       1},
      {"an error",
       {FromClient(Call("1")),
        FromServer(R"({"jsonrpc":"2.0","error":{"code":-32601,"message":"no"},"id":1})")},
       1},
      {"an error without an id",
       {FromClient(Call("1")),
        FromServer(R"({"jsonrpc":"2.0","error":{"code":-32700,"message":"no"},"id":null})")},
       0},
      {"binary messages", {FromClient(Call("1"), kOpBinary), FromServer(Reply("1"), kOpBinary)}, 1},
      {"a text request and a binary response",
       {FromClient(Call("1")), FromServer(Reply("1"), kOpBinary), FromServer(Call("2"), kOpBinary),
        FromClient(Reply("2"))},
       2},
      {"messages in fragments",
       {InFrames(FromClient(Call("1", "a.method.with.a.long.name")), {1, 5, 3}),
        InFrames(FromServer(Reply("1", R"({"a":[1,2,3]})")), {10})},
       1},
      {"control frames in between",
       {FromClient(Call("1")), FromClient("ping", kOpPing), FromServer("ping", kOpPong),
        FromServer("", kOpPing), FromServer(Reply("1")), FromClient(Call("2")),
        FromClient(kClosePayload, kOpClose), FromServer(kClosePayload, kOpClose)},
       1},
      {"messages that are no calls",
       {FromClient("hello"), FromServer(""), FromClient("{}"), FromServer("[]"),
        FromClient(R"({"id":1})"), FromServer(R"({"id":1})"), FromClient("null"),
        FromServer(R"({"id":)"), FromClient(std::string("\x00\x01\x02", 3), kOpBinary),
        FromServer(R"("id")"), FromClient(R"({"result":1})")},
       0},
      {"a number and a string that are written alike",
       {FromClient(Call("1", "number")), FromClient(Call(R"("1")", "string")),
        FromServer(Reply(R"("1")", R"("to the string")")),
        FromServer(Reply("1", R"("to the number")"))},
       2},
      {"ids of many kinds at once",
       {FromClient(Call("0")), FromClient(Call("-1")), FromClient(Call(R"("")")),
        FromClient(Call(R"("0")")), FromClient(Call("1.5")), FromServer(Reply("1.5", "1")),
        FromServer(Reply(R"("0")", "2")), FromServer(Reply(R"("")", "3")),
        FromServer(Reply("-1", "4")), FromServer(Reply("0", "5"))},
       5},
      {"ids that are no ids",
       {FromClient(Call("null")), FromServer(Reply("null")), FromClient(Call("true")),
        FromServer(Reply("true")), FromClient(Call("false")), FromServer(Reply("false")),
        FromClient(Call("{}")), FromServer(Reply("{}")), FromClient(Call("[1]")),
        FromServer(Reply("[1]"))},
       0},
      {"members in another order",
       {FromClient(R"({"method":"m","params":[],"id":3})"),
        FromServer(R"({"result":[{"id":9,"method":"x"}],"jsonrpc":"2.0","id":3})")},
       1},
      {"members below the top level",
       {FromClient(R"({"params":{"id":1,"method":"m"}})"),
        FromServer(R"({"data":{"id":1,"result":1}})"),
        FromClient(R"({"id":{"id":1},"method":"m"})"), FromServer(Reply("1"))},
       0},
      {"whitespace",
       {FromClient(" \t\r\n{ \"id\" : 4 , \"method\" : \"m\" } "),
        FromServer("\n{\n  \"id\": 4,\n  \"result\": null\n}\n")},
       1},
      {"a method and a result in one message",
       {FromClient(R"({"id":1,"method":"m","result":1})"),
        FromServer(R"({"id":1,"result":1,"method":"m"})")},
       1},
      {"a method that is no string",
       {FromClient(R"({"id":1,"method":1})"), FromServer(Reply("1")),
        FromClient(R"({"id":2,"method":null,"result":true})")},
       0},
      {"strings that are equal once their escapes are resolved",
       {FromClient(Call(R"("\u0061\n\/")")), FromServer(Reply(R"("a\u000a/")")),
        FromServer(Call(R"("\ud83d\ude00")")), FromClient(Reply("\"\xf0\x9f\x98\x80\""))},
       2},
      {"events of a protocol between a request and its response",
       {FromClient(R"({"id":1,"method":"Page.enable"})"),
        FromServer(R"({"method":"Page.frameNavigated","params":{"frame":{"id":"F1"}}})"),
        FromServer(R"({"id":1,"result":{}})")},
       1},
      {"requests that wait when the connection is closed",
       {FromClient(Call("1")), FromServer(Call("3")), FromClient(Call("2")),
        FromServer(Reply("2"))},
       1},
      {"messages that are compressed with permessage-deflate",
       {Deflated(FromClient(Call("1"))), Deflated(FromServer(Reply("1"))), FromClient(Call("2")),
        Deflated(
            InFrames(FromServer(Reply("2", R"({"text":"aaaaaaaaaaaaaaaaaaaaaaaaaaaa"})")), {3, 4})),
        Deflated(FromServer(Call("1", "of the server"), kOpBinary)), FromClient(Reply("1"))},
       3,
       true},
      {"messages that are no calls, compressed with permessage-deflate",
       {Deflated(FromClient("hello")), Deflated(FromServer("")),
        Deflated(FromClient(R"({"method":"notify"})")), Deflated(FromServer(Reply("5")))},
       0,
       true},
      {"a response to a request that gave way to a request with its id",
       {FromClient(Call("1", "first")), FromClient(Call("2")), FromClient(Call("1", "second")),
        FromServer(Reply("1", "1")), FromServer(Reply("1", "2")), FromServer(Reply("2"))},
       2},
  };
  return *cases;
}

class CallCasesTest : public CallOracleTest, public ::testing::WithParamInterface<size_t> {};

TEST_P(CallCasesTest, RecordsOfTheModel) {
  const Case& the_case = Cases()[GetParam()];
  Talk talk(the_case.deflate ? Deflate() : Connection());
  for (const Step& step : the_case.steps) {
    talk.Send(step.side, step.opcode, step.payload, Shape{step.deflated, step.frame_sizes});
  }

  const std::vector<Record> expected = Expected(talk);
  ASSERT_EQ(CountCalls(expected), the_case.calls) << "the model";
  // A call takes the place of two messages.
  ASSERT_EQ(expected.size(), the_case.steps.size() - the_case.calls) << "the model";
  ExpectModel(talk, the_case.name);
}

std::string CaseName(const ::testing::TestParamInfo<size_t>& info) {
  std::string name = Cases()[info.param].name;
  for (char& c : name) {
    if (!std::isalnum(static_cast<unsigned char>(c))) {
      c = '_';
    }
  }
  return name;
}

INSTANTIATE_TEST_SUITE_P(Cases, CallCasesTest, ::testing::Range<size_t>(0, kCases), CaseName);

TEST(CallCasesListTest, AllCasesAreRun) { EXPECT_EQ(Cases().size(), kCases); }

//-----------------------------------------------------------------------------
// Ids
//-----------------------------------------------------------------------------

// The id of a request, the id of a response of the other side, and whether the two are one
// call. The ids are given as they are written in JSON.
struct IdPair {
  std::string_view request;
  std::string_view response;
  bool joined;
};

class CallIdsTest : public CallOracleTest {
 protected:
  // Expects of the model, and then of the tracer, that the pairs are joined as they say.
  template <size_t N>
  static void ExpectPairs(const IdPair (&pairs)[N]) {
    for (const IdPair& pair : pairs) {
      for (const message_type_t asking : kSides) {
        const std::string name =
            absl::Substitute("the ids $0 and $1, asked by the $2", pair.request, pair.response,
                             magic_enum::enum_name(asking));
        Talk talk;
        talk.Send(asking, kOpText, Call(pair.request));
        talk.Send(Other(asking), kOpText, Reply(pair.response));

        const std::vector<Record> expected = Expected(talk);
        ASSERT_EQ(CountCalls(expected), pair.joined ? 1U : 0U) << "the model: " << name;
        for (const Pipeline::Processing processing : kProcessings) {
          EXPECT_TRUE(SameInAnyOrder(Run(talk, talk.Events(), processing), expected)) << name;
        }
      }
    }
  }
};

TEST_F(CallIdsTest, IdsOfEveryKind) {
  constexpr IdPair kPairs[] = {
      // Integers, to the ends of what 32 and 64 bits hold with and without a sign.
      {"0", "0", true},
      {"1", "1", true},
      {"-1", "-1", true},
      {"1", "2", false},
      {"1", "-1", false},
      {"10", "1", false},
      {"2147483647", "2147483647", true},
      {"2147483648", "2147483648", true},
      {"2147483647", "2147483648", false},
      {"-2147483648", "-2147483648", true},
      {"-2147483649", "-2147483649", true},
      {"-2147483648", "-2147483649", false},
      {"4294967295", "4294967295", true},
      {"4294967296", "4294967296", true},
      {"4294967295", "4294967296", false},
      {"9007199254740992", "9007199254740993", false},
      {"9223372036854775807", "9223372036854775807", true},
      {"9223372036854775808", "9223372036854775808", true},
      {"9223372036854775807", "9223372036854775808", false},
      {"-9223372036854775808", "-9223372036854775808", true},
      {"-9223372036854775807", "-9223372036854775808", false},
      {"18446744073709551615", "18446744073709551615", true},
      {"18446744073709551614", "18446744073709551615", false},
      // Numbers that are equal, and are written in another way.
      {"0", "-0", true},
      {"1", "1.0", true},
      {"1", "1e0", true},
      {"1", "10e-1", true},
      {"10", "1e1", true},
      {"1000", "1.0E+3", true},
      {"0.5", "5e-1", true},
      {"1.5", "1.5", true},
      {"1.5", "15E-1", true},
      {"-2.25", "-225e-2", true},
      {"1.5", "2.5", false},
      {"1.5", "-1.5", false},
      {"1", "1.5", false},
      // Strings.
      {R"("")", R"("")", true},
      {R"("a")", R"("a")", true},
      {R"("a")", R"("A")", false},
      {R"("a")", R"("a ")", false},
      {R"("")", R"(" ")", false},
      {R"("a b")", R"("a b")", true},
      {R"("3f2c9a52-6d1e-4d0b-9a4e-0e0a8e7f1b22")", R"("3f2c9a52-6d1e-4d0b-9a4e-0e0a8e7f1b22")",
       true},
      {R"("3f2c9a52-6d1e-4d0b-9a4e-0e0a8e7f1b22")", R"("3f2c9a52-6d1e-4d0b-9a4e-0e0a8e7f1b23")",
       false},
      // A string is not the number that it looks like.
      {"1", R"("1")", false},
      {R"("1")", "1", false},
      {R"("1")", R"("1")", true},
      {R"("1")", R"("1.0")", false},
      {R"("01")", R"("1")", false},
      {"0", R"("")", false},
      {R"("null")", "null", false},
      {R"("true")", "true", false},
      // Strings that are equal once their escapes are resolved (RFC 8259, section 8.3).
      {R"("a")", R"("\u0061")", true},
      {R"("/")", R"("\/")", true},
      {R"("a\nb")", R"("a\u000Ab")", true},
      {R"("a\\b")", R"("a\u005Cb")", true},
      {R"("\"")", R"("\u0022")", true},
      {R"("\u00e9")", "\"\xc3\xa9\"", true},
      {R"("\ud83d\ude00")", "\"\xf0\x9f\x98\x80\"", true},
      {R"("a\u0000b")", R"("a\u0000b")", true},
      {R"("a\u0000b")", R"("a\u0000c")", false},
      {R"("a\u0000b")", R"("a")", false},
      {R"("\\u0061")", R"("a")", false},
      // What is no id. JSON-RPC 2.0 lets an id be null, which is the id of no request that can
      // be told from another one (section 4).
      {"null", "null", false},
      {"true", "true", false},
      {"false", "false", false},
      {"{}", "{}", false},
      {R"({"id":1})", "1", false},
      {"[]", "[]", false},
      {"[1]", "1", false},
      {"1", "null", false},
  };
  ExpectPairs(kPairs);
}

// A number is the same id however it is written: RFC 8259 gives a number no meaning but its
// value, and JSON-RPC 2.0 asks for the id of the request in the response (section 5), which a
// side may write in its own way.
TEST_F(CallIdsTest, ANumberIsTheSameIdHoweverItIsWritten) {
  constexpr IdPair kPairs[] = {
      {"1000000", "1e6", true},
      {"1000000", "1000000.0", true},
      {"1234567", "1234567.0", true},
      {"1700000000000", "1.7e12", true},
      {"1700000000000", "1700000000000.0", true},
      {"123456789012", "1.23456789012E11", true},
      {"-1000000", "-1e6", true},
      {"0", "-0.0", true},
      {"0", "0e0", true},
      {"1e21", "1000000000000000000000", true},
  };
  ExpectPairs(kPairs);
}

// Numbers that differ are different ids, also where they differ behind their sixth digit. All
// of these numbers are ones that binary64 tells apart.
TEST_F(CallIdsTest, NumbersThatDifferAreDifferentIds) {
  constexpr IdPair kPairs[] = {
      {"1234567.5", "1234568.5", false}, {"0.1234561", "0.1234562", false},
      {"1.0000001", "1", false},         {"1700000000000.5", "1700000000001.5", false},
      {"1e21", "1.000001e21", false},    {"1000001e15", "1000002e15", false},
      {"-0.5", "-0.5000001", false},     {"1e-7", "1.0000001e-7", false},
  };
  ExpectPairs(kPairs);
}

//-----------------------------------------------------------------------------
// Sessions that a seed makes
//-----------------------------------------------------------------------------

// Fills a connection with requests and responses of both sides, responses that nothing asked
// for, responses that come twice, and messages that are no calls, in an order that the seed
// decides. Now and then time passes, so that requests wait for too long.
void FillAtRandom(uint64_t seed, Talk* talk) {
  const std::vector<std::string> ids = {"1",      "2",      "3",     "1.0", "0",
                                        R"("1")", R"("a")", R"("")", "-7",  "4294967296"};
  Rng rng(seed);
  const bool deflate = DeflateNegotiated(talk->conn());
  // The requests that were not answered: the side that asked, and the id.
  std::vector<std::pair<message_type_t, std::string>> asked;

  const uint64_t steps = rng.Between(20, 50);
  for (uint64_t step = 0; step < steps; ++step) {
    message_type_t side = rng.OneIn(2) ? kClient : kServer;
    uint8_t opcode = rng.OneIn(4) ? kOpBinary : kOpText;
    std::string payload;
    if (rng.OneIn(8)) {
      talk->Wait(11 * kSecondNs);
    }

    const uint64_t what = rng.Below(20);
    if (what < 7) {
      const std::string& id = rng.Pick(ids);
      payload = Call(id, absl::StrCat("method", step));
      asked.emplace_back(side, id);
    } else if (what < 14 && !asked.empty()) {
      const size_t which = rng.Below(asked.size());
      side = Other(asked[which].first);
      payload = Reply(asked[which].second, absl::StrCat(step));
      // Once in a while the request is answered again later.
      if (!rng.OneIn(6)) {
        asked.erase(asked.begin() + which);
      }
    } else if (what < 15) {
      payload = Reply(rng.Pick(ids), R"("of no request")");
    } else if (what < 16) {
      payload = absl::Substitute(R"({"method":"event$0","params":{"id":$0}})", step);
    } else if (what < 17) {
      payload = absl::Substitute(R"([{"id":$0,"method":"batched"}])", step);
    } else if (what < 18) {
      payload = rng.Text(rng.Below(40));
    } else {
      opcode = rng.OneIn(2) ? kOpPing : kOpPong;
      payload = rng.Text(rng.Below(10));
    }

    Shape shape;
    if (opcode == kOpText || opcode == kOpBinary) {
      shape.compressed = deflate && rng.OneIn(2);
      if (rng.OneIn(3)) {
        const uint64_t frames = rng.Between(1, 3);
        for (uint64_t i = 0; i < frames; ++i) {
          shape.frame_sizes.push_back(rng.Between(1, 12));
        }
      }
    }
    talk->Send(side, opcode, payload, shape);
  }
}

class CallSessionsTest : public CallOracleTest, public ::testing::WithParamInterface<uint64_t> {};

TEST_P(CallSessionsTest, RecordsOfTheModel) {
  constexpr uint64_t kSeedsOfAShard = 10;
  const uint64_t first = GetParam() * kSeedsOfAShard + 1;
  for (uint64_t seed = first; seed < first + kSeedsOfAShard; ++seed) {
    Talk talk(seed % 3 == 0 ? Deflate() : Connection(), seed);
    FillAtRandom(seed, &talk);
    ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, absl::StrCat("session of seed ", seed), 2));
  }
}

INSTANTIATE_TEST_SUITE_P(Seeds, CallSessionsTest, ::testing::Range<uint64_t>(0, 8));

// The sessions hold what they are meant to hold: calls that are joined, requests that wait for
// too long, and requests that give way to a request with their id.
TEST_F(CallOracleTest, SessionsOfSeedsHoldCallsAndRequestsWithoutResponses) {
  constexpr size_t kSessions = 80;
  size_t calls = 0;
  size_t requests_alone = 0;
  for (uint64_t seed = 1; seed <= kSessions; ++seed) {
    Talk talk(Connection(), seed);
    FillAtRandom(seed, &talk);
    for (const Record& record : Expected(talk)) {
      const CallScan scan = ScanCall(record.msg.payload);
      calls += record.kind == RecordKind::kCall;
      requests_alone += record.kind == RecordKind::kFrame && scan.role == CallRole::kRequest;
    }
  }
  // One of each for a session is far below what the sessions hold.
  EXPECT_GT(calls, kSessions);
  EXPECT_GT(requests_alone, kSessions);
}

//-----------------------------------------------------------------------------
// How many requests wait, how large they are, and for how long they wait
//-----------------------------------------------------------------------------

TEST_F(CallOracleTest, AsManyRequestsWaitAsTheLimitAllows) {
  for (const size_t requests :
       {kMaxWaitingCalls - 1, kMaxWaitingCalls, kMaxWaitingCalls + 1, 2 * kMaxWaitingCalls + 3}) {
    Talk talk;
    for (size_t i = 0; i < requests; ++i) {
      talk.Client(Call(absl::StrCat(i)));
    }
    for (size_t i = 0; i < requests; ++i) {
      talk.Server(Reply(absl::StrCat(i)));
    }
    ASSERT_EQ(CountCalls(Expected(talk)), std::min(requests, kMaxWaitingCalls)) << "the model";
    ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, absl::StrCat(requests, " requests"), 1));
  }
}

// The requests of both sides wait together.
TEST_F(CallOracleTest, TheRequestsOfBothSidesWaitTogether) {
  for (const size_t requests : {kMaxWaitingCalls, kMaxWaitingCalls + 1}) {
    Talk talk;
    for (size_t i = 0; i < requests; ++i) {
      // Both sides use the same ids.
      talk.Send(kSides[i % 2], kOpText, Call(absl::StrCat(i / 2)));
    }
    for (size_t i = 0; i < requests; ++i) {
      talk.Send(kSides[(i + 1) % 2], kOpText, Reply(absl::StrCat(i / 2)));
    }
    ASSERT_EQ(CountCalls(Expected(talk)), std::min(requests, kMaxWaitingCalls)) << "the model";
    ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, absl::StrCat(requests, " requests"), 1));
  }
}

// Requests that hold 1 MiB together wait, and one byte more makes the oldest give way.
TEST_F(CallOracleTest, AsManyBytesWaitAsTheLimitAllows) {
  const size_t limit = CurrentLimits().kept();
  ASSERT_EQ(kMaxWaitingBytes % limit, 0U);
  const size_t requests = kMaxWaitingBytes / limit;
  const size_t small = Call("9").size();

  for (const size_t over : {0, 1}) {
    Talk talk;
    std::vector<std::string> ids;
    for (size_t i = 0; i + 1 < requests; ++i) {
      ids.push_back(absl::StrCat(i));
      talk.Client(LongCall(ids.back(), limit));
    }
    ids.push_back("7");
    talk.Client(LongCall("7", limit - small + over));
    ids.push_back("9");
    talk.Client(Call("9"));
    for (const std::string& id : ids) {
      talk.Server(Reply(id));
    }
    ASSERT_EQ(CountCalls(Expected(talk)), ids.size() - over) << "the model";
    ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, absl::StrCat(over, " bytes too many"), 1));
  }
}

// A request counts with as much of its payload as its record holds.
TEST_F(CallOracleTest, RequestsCountWithWhatIsKeptOfThem) {
  const size_t limit = CurrentLimits().kept();
  ASSERT_EQ(kMaxWaitingBytes % limit, 0U);
  const size_t requests = kMaxWaitingBytes / limit;

  Talk talk;
  for (size_t i = 0; i < requests; ++i) {
    talk.Send(kSides[i % 2], kOpText, LongCall(absl::StrCat(i), limit + 50000));
  }
  for (size_t i = 0; i < requests; ++i) {
    talk.Send(kSides[(i + 1) % 2], kOpText, Reply(absl::StrCat(i)));
  }
  ASSERT_EQ(CountCalls(Expected(talk)), requests) << "the model";
  ExpectModel(talk, "requests that are longer than what is kept", 1);
}

// A request that alone holds more than may wait does not wait.
TEST_F(CallOracleTest, ARequestThatIsLargerThanAllThatMayWait) {
  FLAGS_websocket_reconstruction_limit_bytes = 2 * kMaxWaitingBytes;
  for (const size_t over : {0, 1}) {
    Talk talk;
    // Two requests that hold all that may wait together, or a byte more: then the first one
    // gives way.
    talk.Client(Call("0"));
    talk.Client(LongCall("1", kMaxWaitingBytes - Call("0").size() + over));
    talk.Server(Reply("0"));
    talk.Server(Reply("1"));
    // One request that holds all that may wait, or a byte more: then it gives way itself.
    talk.Client(LongCall("2", kMaxWaitingBytes + over));
    talk.Server(Reply("2"));
    ASSERT_EQ(CountCalls(Expected(talk)), over == 0 ? 3U : 1U) << "the model";
    ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, absl::StrCat(over, " bytes too many"), 1));
  }
}

// A message at a time after the one before it, in a table of times.
struct TimedStep {
  uint64_t after_ns;
  message_type_t side;
  uint8_t opcode;
  std::string payload;
};

struct TimedCase {
  std::string name;
  std::vector<TimedStep> steps;
  size_t calls;
};

TEST_F(CallOracleTest, ARequestWaitsForThirtySeconds) {
  const std::string notification = R"({"method":"tick"})";
  const std::vector<TimedCase> cases = {
      {"a response just in time",
       {{kStepNs, kClient, kOpText, Call("1")}, {kMaxWaitNs - 1, kServer, kOpText, Reply("1")}},
       1},
      {"a response after 30 seconds",
       {{kStepNs, kClient, kOpText, Call("1")}, {kMaxWaitNs, kServer, kOpText, Reply("1")}},
       1},
      {"a response after 30 seconds and a nanosecond",
       {{kStepNs, kClient, kOpText, Call("1")}, {kMaxWaitNs + 1, kServer, kOpText, Reply("1")}},
       0},
      {"a response after minutes",
       {{kStepNs, kClient, kOpText, Call("1")}, {20 * kMaxWaitNs, kServer, kOpText, Reply("1")}},
       0},
      {"a call of the server that is answered too late",
       {{kStepNs, kServer, kOpBinary, Call("1")}, {kMaxWaitNs + 1, kClient, kOpBinary, Reply("1")}},
       0},
      {"an old request and a new one",
       {{kStepNs, kClient, kOpText, Call("1")},
        {20 * kSecondNs, kClient, kOpText, Call("2")},
        {10 * kSecondNs + 1, kServer, kOpText, Reply("2")},
        {kStepNs, kServer, kOpText, Reply("1")}},
       1},
      {"requests that grow old one after the other",
       {{kStepNs, kClient, kOpText, Call("1")},
        {10 * kSecondNs, kServer, kOpText, Call("2")},
        {10 * kSecondNs, kClient, kOpText, Call("3")},
        {10 * kSecondNs + 1, kServer, kOpText, Reply("3")},
        {10 * kSecondNs, kClient, kOpText, Reply("2")},
        {kStepNs, kServer, kOpText, Reply("1")}},
       1},
      {"a message of the side that waits ends the wait",
       {{kStepNs, kClient, kOpText, Call("1")},
        {kMaxWaitNs + 1, kClient, kOpText, notification},
        {kStepNs, kServer, kOpText, Reply("1")}},
       0},
      {"a message that is no call ends the wait",
       {{kStepNs, kClient, kOpText, Call("1")},
        {kMaxWaitNs + 1, kServer, kOpBinary, "not a call"},
        {kStepNs, kServer, kOpText, Reply("1")}},
       0},
      {"a request ends the wait of an older one",
       {{kStepNs, kClient, kOpText, Call("1")},
        {kMaxWaitNs + 1, kClient, kOpText, Call("2")},
        {kStepNs, kServer, kOpText, Reply("1")},
        {kStepNs, kServer, kOpText, Reply("2")}},
       1},
      {"a control frame does not end the wait",
       {{kStepNs, kClient, kOpText, Call("1")},
        {kMaxWaitNs + 1, kServer, kOpPing, "late"},
        {kStepNs, kClient, kOpPong, "late"}},
       0},
      {"a control frame, and then a response that is too late",
       {{kStepNs, kClient, kOpText, Call("1")},
        {kMaxWaitNs - 1, kServer, kOpPing, ""},
        {2, kServer, kOpText, Reply("1")}},
       0},
      {"a control frame, and then a response just in time",
       {{kStepNs, kClient, kOpText, Call("1")},
        {kMaxWaitNs - 1, kServer, kOpPing, ""},
        {1, kServer, kOpText, Reply("1")}},
       1},
      {"an id that is used again after its request grew old",
       {{kStepNs, kClient, kOpText, Call("1", "old")},
        {kMaxWaitNs + 1, kClient, kOpText, Call("1", "new")},
        {kStepNs, kServer, kOpText, Reply("1")}},
       1},
  };

  for (const TimedCase& timed : cases) {
    Talk talk;
    for (const TimedStep& step : timed.steps) {
      talk.NextAfter(step.after_ns);
      talk.Send(step.side, step.opcode, step.payload);
    }
    ASSERT_EQ(CountCalls(Expected(talk)), timed.calls) << "the model: " << timed.name;
    ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, timed.name));
  }
}

//-----------------------------------------------------------------------------
// Payloads of which the tracer keeps a part
//-----------------------------------------------------------------------------

// A request and its response, one of which is as long as what is kept of a payload, or longer.
struct LongPair {
  std::string name;
  std::string request;
  std::string response;
  size_t calls;
};

TEST_F(CallOracleTest, PayloadsAtTheLimitAndBeyond) {
  constexpr size_t kLimit = 4096;
  FLAGS_websocket_reconstruction_limit_bytes = kLimit;
  ASSERT_EQ(CurrentLimits().kept(), kLimit);

  const std::string key = R"("k")";
  const std::vector<LongPair> pairs = {
      {"a request of the limit, id first", LongCall("1", kLimit), Reply("1"), 1},
      {"a request of the limit, id last", LongCall(key, kLimit, false), Reply(key), 1},
      {"a request of a byte more, id first", LongCall("1", kLimit + 1), Reply("1"), 1},
      // The cut takes the closing brace only, and the id is whole.
      {"a request of a byte more, id last", LongCall(key, kLimit + 1, false), Reply(key), 1},
      // The cut takes the closing quote of the id.
      {"a request of two bytes more, id last", LongCall(key, kLimit + 2, false), Reply(key), 0},
      {"a long request, id first", LongCall("1", 3 * kLimit), Reply("1"), 1},
      {"a long request, id last", LongCall("1", 3 * kLimit, false), Reply("1"), 0},
      {"a response of the limit, id first", Call("1"), LongReply("1", kLimit), 1},
      {"a response of the limit, id last", Call(key), LongReply(key, kLimit, false), 1},
      {"a response of a byte more, id first", Call("1"), LongReply("1", kLimit + 1), 1},
      {"a response of a byte more, id last", Call(key), LongReply(key, kLimit + 1, false), 1},
      {"a response of two bytes more, id last", Call(key), LongReply(key, kLimit + 2, false), 0},
      {"a long response, id first", Call("1"), LongReply("1", 3 * kLimit), 1},
      {"a long response, id last", Call("1"), LongReply("1", 3 * kLimit, false), 0},
      {"both long, ids first", LongCall("1", 2 * kLimit), LongReply("1", 5 * kLimit), 1},
      {"both long, the id of the request last", LongCall("1", 2 * kLimit, false),
       LongReply("1", 5 * kLimit), 0},
  };

  // Each pair is sent in one frame for a message, in several, and compressed.
  const std::vector<Shape> shapes = {Shape{false, {}}, Shape{false, {7, 9}}, Shape{true, {}},
                                     Shape{true, {7}}};
  for (const LongPair& pair : pairs) {
    for (const Shape& shape : shapes) {
      for (const message_type_t asking : kSides) {
        const std::string name = absl::Substitute("$0, asked by the $1, $2 frames, compressed: $3",
                                                  pair.name, magic_enum::enum_name(asking),
                                                  shape.frame_sizes.size() + 1, shape.compressed);
        Talk talk(shape.compressed ? Deflate() : Connection());
        talk.Send(asking, kOpText, pair.request, shape);
        talk.Send(Other(asking), kOpBinary, pair.response, shape);
        ASSERT_EQ(CountCalls(Expected(talk)), pair.calls) << "the model: " << name;
        ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, name, 1));
      }
    }
  }
}

// The same with the limit that the tracer has if it is not given another one.
TEST_F(CallOracleTest, PayloadsAtTheDefaultLimitAndBeyond) {
  const size_t limit = CurrentLimits().kept();
  const std::string key = R"("k")";
  const std::vector<LongPair> pairs = {
      {"a request of the limit, id last", LongCall(key, limit, false), Reply(key), 1},
      {"a request of a byte more, id last", LongCall(key, limit + 1, false), Reply(key), 1},
      {"a request of two bytes more, id last", LongCall(key, limit + 2, false), Reply(key), 0},
      {"a long request, id first", LongCall("1", limit + 70000), Reply("1"), 1},
      {"a response of a byte more, id last", Call(key), LongReply(key, limit + 1, false), 1},
      {"a long response, id first", Call("1"), LongReply("1", limit + 70000), 1},
      {"a long response, id last", Call("1"), LongReply("1", limit + 70000, false), 0},
  };
  for (const LongPair& pair : pairs) {
    Talk talk;
    talk.Client(pair.request);
    talk.Server(pair.response);
    ASSERT_EQ(CountCalls(Expected(talk)), pair.calls) << "the model: " << pair.name;
    ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, pair.name, 1));
  }
}

// A response says that it is one where its result begins, however much of the result is kept:
// a result that is one long string is the result of a call like one that is an object.
TEST_F(CallOracleTest, AResultThatIsALongStringIsTheResultOfItsCall) {
  constexpr size_t kLimit = 4096;
  FLAGS_websocket_reconstruction_limit_bytes = kLimit;

  Talk talk;
  talk.Client(Call("1"));
  talk.Server(Reply("1", absl::StrCat("\"", std::string(3 * kLimit, 'r'), "\"")));
  ASSERT_EQ(CountCalls(Expected(talk)), 1U) << "the model";
  ExpectModel(talk, "a result that is a long string");
}

// An id of which the tracer keeps the first digits only is not the id that these digits are.
TEST_F(CallOracleTest, AnIdThatIsCutIsNotTakenForAnotherId) {
  constexpr size_t kLimit = 4096;
  FLAGS_websocket_reconstruction_limit_bytes = kLimit;

  // The long request ends with its id and a closing brace. Of the six digits of the id, the
  // first three are kept.
  Talk talk;
  talk.Client(Call("123", "short"));
  talk.Client(LongCall("123456", kLimit + 4, false));
  talk.Server(Reply("123", R"("to the short request")"));
  talk.Server(Reply("123456", R"("to the long request")"));

  const std::vector<Record> expected = Expected(talk);
  ASSERT_EQ(talk.messages()[1].sent.payload.substr(kLimit - 3, 3), "123");
  ASSERT_EQ(talk.messages()[1].sent.payload.substr(kLimit, 3), "456");
  // The long request is no request for the model, so that the short one waits for its response.
  ASSERT_EQ(CountCalls(expected), 1U) << "the model";
  ExpectModel(talk, "an id that is cut");
}

//-----------------------------------------------------------------------------
// The order in which events arrive
//-----------------------------------------------------------------------------

// The events of the two sides can arrive in any order before the tracer makes records: the
// messages are taken in the order of their times.
TEST_F(CallOracleTest, EventsOfTheTwoSidesArriveInAnotherOrder) {
  for (uint64_t seed = 1; seed <= 30; ++seed) {
    Talk talk(Connection(), seed);
    FillAtRandom(seed, &talk);
    Rng rng(seed);
    std::vector<Chunk> events = CutAtRandom(talk.Events(), rng.Between(1, 64), &rng);
    for (size_t i = events.size(); i > 1; --i) {
      std::swap(events[i - 1], events[rng.Below(i)]);
    }
    ASSERT_TRUE(SameInAnyOrder(Run(talk, events, Pipeline::Processing::kAtTheEnd), Expected(talk)))
        << "seed " << seed;
  }
}

// A response whose event arrives one round of making records ahead of the event of its request
// is still the response to it.
TEST_F(CallOracleTest, AResponseThatArrivesARoundAheadOfItsRequest) {
  for (const message_type_t asking : kSides) {
    Talk talk;
    talk.Send(asking, kOpText, Call("1"));
    talk.Send(Other(asking), kOpText, Reply("1"));
    const std::vector<Chunk> events = talk.Events();
    ASSERT_EQ(events.size(), 2U);

    Pipeline pipeline(talk.conn());
    std::vector<Record> records;
    pipeline.Add(events[1]);
    Append(pipeline.Process(), &records);
    pipeline.Add(events[0]);
    Append(pipeline.Process(), &records);
    Append(pipeline.Close(), &records);

    const std::vector<Record> expected = Expected(talk);
    ASSERT_EQ(CountCalls(expected), 1U) << "the model";
    EXPECT_TRUE(SameInAnyOrder(records, expected))
        << "asked by the " << magic_enum::enum_name(asking);
  }
}

// A request and a response of the same nanosecond have no order that follows from their times.
// The tracer may take them either way, which the model is asked for both ways.
TEST_F(CallOracleTest, ARequestAndAResponseAtTheSameTime) {
  for (const message_type_t asking : kSides) {
    Talk request_first;
    request_first.Send(asking, kOpText, Call("1"));
    request_first.NextAfter(0);
    request_first.Send(Other(asking), kOpText, Reply("1"));

    Talk response_first;
    response_first.Send(Other(asking), kOpText, Reply("1"));
    response_first.NextAfter(0);
    response_first.Send(asking, kOpText, Call("1"));

    ASSERT_EQ(CountCalls(Expected(request_first)), 1U) << "the model";
    ASSERT_EQ(CountCalls(Expected(response_first)), 0U) << "the model";
    for (const Pipeline::Processing processing : kProcessings) {
      const std::vector<Record> records = Run(request_first, request_first.Events(), processing);
      EXPECT_TRUE(SameInAnyOrder(records, Expected(request_first)) ||
                  SameInAnyOrder(records, Expected(response_first)))
          << "asked by the " << magic_enum::enum_name(asking) << ", records "
          << magic_enum::enum_name(processing) << ": " << records.size() << " records, "
          << CountCalls(records) << " calls";
    }
  }
}

//-----------------------------------------------------------------------------
// Content that an application compressed by itself
//-----------------------------------------------------------------------------

class CallContentTest : public CallOracleTest {
 protected:
  const std::string call_ = Call("1", "content.get");
  const std::string reply_ = Reply("1", R"({"content":"hello hello hello hello hello"})");
};

TEST_F(CallContentTest, EachMessageAGzipMember) {
  Talk talk;
  talk.SendPacked(kClient, Gzip(call_), call_);
  talk.SendPacked(kServer, Gzip(reply_), reply_);
  // Every level of compression, of which the first one stores the content as it is.
  for (const int level : {0, 1, 9}) {
    talk.SendPacked(kServer, Gzip(call_, level), call_);
    talk.SendPacked(kClient, Gzip(reply_, level), reply_, Shape{false, {1, 2, 10}});
  }
  talk.SendPacked(kClient, GzipWithAFullHeader(call_), call_);
  talk.SendPacked(kServer, GzipWithAFullHeader(reply_), reply_);
  // A member can hold nothing.
  talk.SendPacked(kClient, Gzip(""), "");

  ASSERT_EQ(CountCalls(Expected(talk)), 5U) << "the model";
  ExpectModel(talk, "gzip members");
}

TEST_F(CallContentTest, EachMessageAZlibStream) {
  Talk talk;
  // Every size of the window that a zlib stream can name in its header, and levels of
  // compression that give each value of the two bits of the header that say how the content
  // was compressed (RFC 1950, section 2.2).
  size_t calls = 0;
  for (int window_bits = 9; window_bits <= MAX_WBITS; ++window_bits) {
    for (const int level : {0, 1, 2, 6, 9}) {
      talk.SendPacked(kSides[calls % 2], Zlib(call_, level, window_bits), call_);
      talk.SendPacked(kSides[(calls + 1) % 2], Zlib(reply_, level, window_bits), reply_);
      ++calls;
    }
  }
  talk.SendPacked(kServer, Zlib(""), "");

  ASSERT_EQ(CountCalls(Expected(talk)), calls) << "the model";
  ExpectModel(talk, "zlib streams");
}

TEST_F(CallContentTest, OneZlibStreamOverTheMessagesOfASide) {
  Talk talk;
  Packer client(kZlibFormat);
  Packer server(kZlibFormat);
  constexpr size_t kCalls = 6;
  for (size_t i = 0; i < kCalls; ++i) {
    const std::string call = Call(absl::StrCat(i), "stream.next");
    const std::string reply = Reply(absl::StrCat(i), absl::StrCat("[", i, ",", i, ",", i, "]"));
    // Both ways of flushing end a message on a byte boundary with the same four bytes.
    talk.SendPacked(kClient, client.Pack(call, i % 2 == 0 ? Z_SYNC_FLUSH : Z_FULL_FLUSH), call,
                    Shape{false, i == 3 ? std::vector<size_t>{1, 1, 5} : std::vector<size_t>{}});
    // Text does not take part in the stream.
    talk.Client(absl::StrCat("text ", i));
    talk.SendPacked(kServer, server.Pack(reply, Z_SYNC_FLUSH), reply);
  }
  // The stream of the client ends, and the client goes on with a member of gzip and with a new
  // stream.
  talk.SendPacked(kClient, client.Pack(call_, Z_FINISH), call_);
  talk.SendPacked(kServer, server.Pack(reply_, Z_SYNC_FLUSH), reply_);
  talk.SendPacked(kClient, Gzip(call_), call_);
  talk.SendPacked(kServer, server.Pack(reply_, Z_SYNC_FLUSH), reply_);
  Packer next(kZlibFormat);
  talk.SendPacked(kClient, next.Pack(call_, Z_SYNC_FLUSH), call_);
  talk.SendPacked(kServer, server.Pack(reply_, Z_SYNC_FLUSH), reply_);
  talk.SendPacked(kClient, next.Pack(call_, Z_SYNC_FLUSH), call_);
  talk.SendPacked(kServer, server.Pack(reply_, Z_FINISH), reply_);

  ASSERT_EQ(CountCalls(Expected(talk)), kCalls + 4) << "the model";
  ExpectModel(talk, "one zlib stream for a side");
}

TEST_F(CallContentTest, CompressedAndPlainMessagesTogether) {
  Talk talk;
  talk.SendPacked(kClient, Gzip(Call("1")), Call("1"));
  talk.Server(Reply("1"));
  talk.Client(Call("2"));
  talk.SendPacked(kServer, Zlib(Reply("2")), Reply("2"));
  talk.Send(kClient, kOpBinary, Call("3"));
  talk.SendPacked(kServer, Gzip(Reply("3")), Reply("3"));
  talk.SendPacked(kServer, Zlib(Call("4")), Call("4"));
  talk.Send(kClient, kOpBinary, Reply("4"));
  // Compressed content in a text message is not what an application sends, as text is UTF-8
  // (RFC 6455, section 5.6), and it is left alone.
  talk.Send(kClient, kOpText, Gzip(Call("5")));
  talk.Send(kServer, kOpText, Zlib(Reply("5")));

  ASSERT_EQ(CountCalls(Expected(talk)), 4U) << "the model";
  ExpectModel(talk, "compressed and plain messages");
}

// A binary message that does not go on with the stream of its side ends the stream for the
// tracer, which cannot follow it from there. A new stream is followed again.
TEST_F(CallContentTest, AMessageThatIsNotOfTheStreamEndsIt) {
  Talk talk;
  Packer server(kZlibFormat);
  talk.Client(Call("1"));
  talk.SendPacked(kServer, server.Pack(Reply("1"), Z_SYNC_FLUSH), Reply("1"));
  talk.Client(Call("2"));
  talk.Send(kServer, kOpBinary, Reply("2"));
  talk.Client(Call("3"));
  talk.Send(kServer, kOpBinary, server.Pack(Reply("3"), Z_SYNC_FLUSH));
  talk.Client(Call("4"));
  talk.SendPacked(kServer, Gzip(Reply("4")), Reply("4"));
  Packer next(kZlibFormat);
  talk.Client(Call("5"));
  talk.SendPacked(kServer, next.Pack(Reply("5"), Z_SYNC_FLUSH), Reply("5"));

  ASSERT_EQ(CountCalls(Expected(talk)), 4U) << "the model";
  ExpectModel(talk, "a message that is not of the stream");
}

// A part of a stream that is not flushed where its message ends is not shown, as the tracer
// does not know how much of the content the message holds.
TEST_F(CallContentTest, APartOfAStreamThatIsNotFlushedEndsIt) {
  Talk talk;
  Packer server(kZlibFormat);
  const std::string packed = server.Pack(Reply("1"), Z_SYNC_FLUSH);
  const std::string second = server.Pack(Reply("2", R"("0123456789")"), Z_SYNC_FLUSH);
  ASSERT_GT(second.size(), 8U);
  talk.Client(Call("1"));
  talk.SendPacked(kServer, packed, Reply("1"));
  talk.Client(Call("2"));
  talk.Send(kServer, kOpBinary, second.substr(0, 5));
  talk.Send(kServer, kOpBinary, second.substr(5));

  ASSERT_EQ(CountCalls(Expected(talk)), 1U) << "the model";
  ExpectModel(talk, "a part of a stream that is not flushed");
}

TEST_F(CallContentTest, BytesThatOnlyBeginLikeCompressedContent) {
  Rng rng(7);
  const std::string gzip = Gzip(call_);
  const std::string zlib = Zlib(call_);
  const std::vector<std::string> payloads = {
      // The first bytes of a gzip member, and of a zlib stream, and no more.
      gzip.substr(0, 1),
      gzip.substr(0, 2),
      gzip.substr(0, 3),
      gzip.substr(0, 10),
      zlib.substr(0, 1),
      zlib.substr(0, 2),
      zlib.substr(0, 3),
      // A member and a stream without their last byte, without the checks at their ends, and
      // half of them.
      gzip.substr(0, gzip.size() - 1),
      gzip.substr(0, gzip.size() - 8),
      gzip.substr(0, gzip.size() / 2),
      zlib.substr(0, zlib.size() - 1),
      zlib.substr(0, zlib.size() - 4),
      zlib.substr(0, zlib.size() / 2),
      // The first bytes of a member and of a stream, and bytes that are not compressed content.
      gzip.substr(0, 3) + rng.Bytes(40),
      gzip.substr(0, 10) + rng.Bytes(40),
      zlib.substr(0, 2) + rng.Bytes(40),
      zlib.substr(0, 2) + call_,
      // A member and a stream with a byte of the compressed content that is not theirs.
      WithAnotherByteAt(12, gzip),
      WithAnotherByteAt(4, zlib),
      // A member whose check of the content is not right, one whose size of the content is not
      // right, and a stream whose check of the content is not right.
      WithAnotherByteAt(gzip.size() - 8, gzip),
      WithAnotherByteAt(gzip.size() - 1, gzip),
      WithAnotherByteAt(zlib.size() - 1, zlib),
      // A stream that needs a dictionary, which the tracer does not have.
      ZlibWithADictionary(call_),
      // Nothing.
      "",
  };

  Talk talk;
  talk.Client(Call("1"));
  for (const std::string& payload : payloads) {
    talk.Send(kServer, kOpBinary, payload);
    // The same in two frames, if there is a byte for each of them.
    Shape shape;
    if (payload.size() > 1) {
      shape.frame_sizes.push_back(1);
    }
    talk.Send(kClient, kOpBinary, payload, shape);
  }
  talk.Server(Reply("1"));
  // After all of that, content that is compressed is still shown.
  talk.SendPacked(kClient, Gzip(Call("2")), Call("2"));
  talk.SendPacked(kServer, Zlib(Reply("2")), Reply("2"));

  ASSERT_EQ(CountCalls(Expected(talk)), 2U) << "the model";
  ExpectModel(talk, "bytes that only begin like compressed content");
}

// Compressed content of which the tracer does not keep all the bytes cannot be inflated, and
// is shown as far as it is kept. That ends a stream over the messages of a side too.
TEST_F(CallContentTest, CompressedContentThatIsLongerThanWhatIsKept) {
  constexpr size_t kLimit = 4096;
  FLAGS_websocket_reconstruction_limit_bytes = kLimit;
  Rng rng(11);

  // A member that stores its content as it is (level 0) is as much longer than the content as
  // a member of nothing is long. That gives a member of exactly the size that is kept, and one
  // of a byte more.
  constexpr int kStored = 0;
  const std::string content_of_the_limit = rng.Bytes(kLimit - Gzip("", kStored).size());
  const std::string longer = content_of_the_limit + "x";
  ASSERT_EQ(Gzip(content_of_the_limit, kStored).size(), kLimit);
  ASSERT_EQ(Gzip(longer, kStored).size(), kLimit + 1);
  const std::string long_content = rng.Bytes(3 * kLimit);

  Talk talk;
  talk.SendPacked(kClient, Gzip(content_of_the_limit, kStored), content_of_the_limit);
  talk.Send(kClient, kOpBinary, Gzip(longer, kStored));
  talk.Send(kServer, kOpBinary, Gzip(long_content), Shape{false, {1000, 5000}});
  talk.Send(kServer, kOpBinary, Zlib(long_content));

  Packer server(kZlibFormat);
  talk.Client(Call("1"));
  talk.SendPacked(kServer, server.Pack(Reply("1"), Z_SYNC_FLUSH), Reply("1"));
  talk.Send(kServer, kOpBinary, server.Pack(long_content, Z_SYNC_FLUSH));
  talk.Client(Call("2"));
  talk.Send(kServer, kOpBinary, server.Pack(Reply("2"), Z_SYNC_FLUSH));

  ASSERT_EQ(CountCalls(Expected(talk)), 1U) << "the model";
  ExpectModel(talk, "compressed content that is longer than what is kept");
}

TEST_F(CallContentTest, ContentThatInflatesToTheLimitAndBeyond) {
  constexpr size_t kLimit = 4096;
  FLAGS_websocket_reconstruction_limit_bytes = kLimit;

  for (const size_t size : {kLimit - 1, kLimit, kLimit + 1, 4 * kLimit, 300 * kLimit}) {
    const std::string name = absl::StrCat("content of ", size, " bytes");
    // Content of one letter deflates to less than what is kept, whatever its size is here.
    const std::string text(size, 't');
    ASSERT_LE(Gzip(text).size(), kLimit);
    const std::string call = LongCall("1", size);
    const std::string reply = LongReply("1", size);
    const std::string call_id_last = LongCall(R"("k")", size, false);

    Talk talk;
    Packer client(kZlibFormat);
    talk.SendPacked(kClient, Gzip(text), text);
    talk.SendPacked(kServer, Zlib(text), text, Shape{false, {10}});
    talk.SendPacked(kClient, Gzip(call), call);
    talk.SendPacked(kServer, Zlib(reply), reply);
    talk.SendPacked(kClient, client.Pack(call, Z_SYNC_FLUSH), call);
    talk.SendPacked(kClient, client.Pack(text, Z_SYNC_FLUSH), text);
    talk.Server(Reply("1"));
    // The stream is followed over content of which a part is kept.
    talk.SendPacked(kClient, client.Pack(call_id_last, Z_SYNC_FLUSH), call_id_last);
    talk.Server(Reply(R"("k")"));

    // The id that comes last is kept as long as the cut takes no more than the closing brace.
    ASSERT_EQ(CountCalls(Expected(talk)), size <= kLimit + 1 ? 3U : 2U) << "the model: " << name;
    ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, name, 1));
  }
}

// A message that permessage-deflate compressed is shown as what the extension compressed. The
// tracer does not look for content that the application compressed before that.
TEST_F(CallContentTest, MessagesThatPermessageDeflateCompressedAreNotInflatedAgain) {
  Talk talk(Deflate());
  talk.Send(kClient, kOpBinary, Gzip(call_), Shape{true, {}});
  talk.Send(kServer, kOpBinary, Zlib(reply_), Shape{true, {4}});
  // On the same connection, a message that the extension did not compress is inflated.
  talk.SendPacked(kClient, Gzip(call_), call_);
  talk.SendPacked(kServer, Zlib(reply_), reply_);

  ASSERT_EQ(CountCalls(Expected(talk)), 1U) << "the model";
  ExpectModel(talk, "content in messages that are compressed");
}

// A side that sends each message in its own way, with calls in what it sends.
TEST_F(CallContentTest, SessionsOfSeedsWithCompressedContent) {
  for (uint64_t seed = 1; seed <= 40; ++seed) {
    Rng rng(seed);
    Talk talk(Connection(), seed);
    Packer client(kZlibFormat);
    Packer server(kZlibFormat);
    // Whether a side sends all of its binary messages as one stream.
    const bool client_stream = rng.OneIn(2);
    const bool server_stream = rng.OneIn(2);

    const uint64_t steps = rng.Between(10, 30);
    for (uint64_t step = 0; step < steps; ++step) {
      const message_type_t side = rng.OneIn(2) ? kClient : kServer;
      const std::string id = absl::StrCat(rng.Below(6));
      // A message without content would be one without bytes in a stream that was flushed
      // before it.
      const std::string content = rng.OneIn(2)   ? Call(id, absl::StrCat("method", step))
                                  : rng.OneIn(4) ? rng.Text(rng.Between(1, 60))
                                                 : Reply(id, absl::StrCat(step));
      const int level = static_cast<int>(rng.Below(10));
      const int window_bits = static_cast<int>(rng.Between(9, MAX_WBITS));
      Shape shape;
      if (rng.OneIn(3)) {
        shape.frame_sizes.push_back(rng.Between(1, 9));
      }
      if (rng.OneIn(4)) {
        talk.Send(side, kOpText, content, shape);
      } else if (side == kClient ? client_stream : server_stream) {
        Packer* packer = side == kClient ? &client : &server;
        talk.SendPacked(side, packer->Pack(content, Z_SYNC_FLUSH), content, shape);
      } else if (rng.OneIn(2)) {
        talk.SendPacked(side, Gzip(content, level), content, shape);
      } else {
        talk.SendPacked(side, Zlib(content, level, window_bits), content, shape);
      }
    }
    ASSERT_NO_FATAL_FAILURE(ExpectModel(talk, absl::StrCat("session of seed ", seed), 1));
  }
}

// A gzip file is a series of members, which are the content one after the other (RFC 1952,
// section 2.2). A message that holds two of them is shown as all of its content, or it is left
// as it is: half of the content is not the message.
TEST_F(CallContentTest, AMessageOfTwoGzipMembers) {
  const std::string first = R"({"id":1,"result":"first member"})";
  const std::string second = R"({"note":"second member"})";
  const std::string packed = Gzip(first) + Gzip(second);

  Talk inflated;
  inflated.Client(Call("1"));
  inflated.SendPacked(kServer, packed, first + second);
  Talk left_alone;
  left_alone.Client(Call("1"));
  left_alone.Send(kServer, kOpBinary, packed);

  for (const Pipeline::Processing processing : kProcessings) {
    const std::vector<Record> records = Run(inflated, inflated.Events(), processing);
    EXPECT_TRUE(SameInAnyOrder(records, Expected(inflated)) ||
                SameInAnyOrder(records, Expected(left_alone)))
        << "records " << magic_enum::enum_name(processing) << ": the last of " << records.size()
        << " records is " << (records.empty() ? "(none)" : Describe(records.back()));
  }
}

// A message that holds more than a member or a stream is not one of them: the bytes behind
// the end are a part of what was sent, and the message is left as it is.
TEST_F(CallContentTest, BytesBehindTheEndOfCompressedContent) {
  Talk talk;
  talk.Client(Call("1"));
  talk.Send(kServer, kOpBinary, Gzip(Reply("1")) + "and more");
  talk.Client(Call("2"));
  talk.Send(kServer, kOpBinary, Zlib(Reply("2")) + "and more");
  talk.Client(Call("3"));
  talk.Send(kServer, kOpBinary, Zlib(Reply("3")) + Zlib(Reply("3")));

  ASSERT_EQ(CountCalls(Expected(talk)), 0U) << "the model";
  ExpectModel(talk, "bytes behind the end of compressed content");
}

// A message without bytes holds no part of the stream of its side, and the stream goes on
// after it.
TEST_F(CallContentTest, AnEmptyMessageDoesNotEndAStream) {
  Talk talk;
  Packer server(kZlibFormat);
  talk.Client(Call("1"));
  talk.SendPacked(kServer, server.Pack(Reply("1"), Z_SYNC_FLUSH), Reply("1"));
  talk.Send(kServer, kOpBinary, "");
  talk.Client(Call("2"));
  talk.SendPacked(kServer, server.Pack(Reply("2"), Z_SYNC_FLUSH), Reply("2"));

  ASSERT_EQ(CountCalls(Expected(talk)), 2U) << "the model";
  ExpectModel(talk, "an empty message in a stream");
}

// Content that was inflated is kept as far as every other payload is, also where the limit of
// reconstructed messages is set below the one of frames.
TEST_F(CallContentTest, ContentIsKeptAsFarAsOtherPayloads) {
  FLAGS_websocket_reconstruction_limit_bytes = FLAGS_websocket_payload_limit_bytes / 2;
  const size_t kept = CurrentLimits().kept();
  ASSERT_EQ(kept, FLAGS_websocket_payload_limit_bytes);
  Rng rng(17);

  for (const size_t size : {kept / 2 + 1, kept, kept + 1}) {
    const std::string text = rng.Text(size);
    Talk talk;
    talk.Send(kClient, kOpBinary, text);
    talk.SendPacked(kServer, Gzip(text), text);
    talk.SendPacked(kClient, Zlib(text), text);
    ExpectModel(talk, absl::StrCat("content of ", size, " bytes"), 1);
  }
}

}  // namespace

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
