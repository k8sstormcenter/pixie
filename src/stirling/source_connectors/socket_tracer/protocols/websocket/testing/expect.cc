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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include <absl/strings/ascii.h>
#include <absl/strings/escaping.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

// A payload up to this size is written out in a line that describes a record.
constexpr size_t kMaxWrittenSize = 48;
constexpr size_t kBeginningSize = 16;

// FNV-1a, 64 bits.
uint64_t Hash(std::string_view bytes) {
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (const char byte : bytes) {
    hash ^= static_cast<uint8_t>(byte);
    hash *= 0x100000001b3ULL;
  }
  return hash;
}

std::string DescribeBytes(std::string_view bytes) {
  if (bytes.size() <= kMaxWrittenSize) {
    return absl::StrCat("\"", absl::CHexEscape(bytes), "\"");
  }
  return absl::StrCat(bytes.size(), " bytes, hash ", absl::Hex(Hash(bytes)), ", begin \"",
                      absl::CHexEscape(bytes.substr(0, kBeginningSize)), "\"");
}

bool IsControlOpcode(uint8_t opcode) { return opcode & 0x8; }

::testing::AssertionResult SameSide(const std::vector<Record>& actual,
                                    const std::vector<Record>& expected, message_type_t type) {
  const std::vector<std::string> actual_lines = DescribeSide(actual, type);
  const std::vector<std::string> expected_lines = DescribeSide(expected, type);
  if (actual_lines == expected_lines) {
    return ::testing::AssertionSuccess();
  }

  const size_t common = std::min(actual_lines.size(), expected_lines.size());
  size_t first = 0;
  while (first < common && actual_lines[first] == expected_lines[first]) {
    ++first;
  }
  return ::testing::AssertionFailure()
         << magic_enum::enum_name(type) << " side: " << actual_lines.size() << " records, expected "
         << expected_lines.size() << "; the first difference is at record " << first
         << "\n  actual:   " << (first < actual_lines.size() ? actual_lines[first] : "(none)")
         << "\n  expected: " << (first < expected_lines.size() ? expected_lines[first] : "(none)");
}

::testing::AssertionResult SoundSide(const std::vector<Record>& actual,
                                     const std::vector<Record>& expected, message_type_t type,
                                     size_t* shown) {
  const std::vector<std::string> expected_lines = DescribeSide(expected, type);
  size_t next = 0;
  for (const Record& record : actual) {
    if (record.msg.type != type || record.msg.removed) {
      continue;
    }
    const std::string line = Describe(record);
    while (next < expected_lines.size() && expected_lines[next] != line) {
      ++next;
    }
    if (next == expected_lines.size()) {
      return ::testing::AssertionFailure()
             << magic_enum::enum_name(type)
             << " side: a record shows what was not sent, or what was sent before the record "
             << "ahead of it:\n  " << line;
    }
    ++next;
    ++*shown;
  }
  return ::testing::AssertionSuccess();
}

}  // namespace

size_t Limits::kept() const {
  return reconstruct ? std::max(payload_limit, reconstruction_limit) : payload_limit;
}

Limits CurrentLimits() {
  Limits limits;
  limits.reconstruct = FLAGS_stirling_websocket_reconstruct_messages;
  limits.payload_limit = FLAGS_websocket_payload_limit_bytes;
  limits.reconstruction_limit = FLAGS_websocket_reconstruction_limit_bytes;
  return limits;
}

bool DeflateNegotiated(const Connection& conn) {
  return absl::StrContains(absl::AsciiStrToLower(conn.extensions), "permessage-deflate");
}

Record FrameRecord(const Sent& sent, const Connection& conn, const Limits& limits) {
  Record record;
  record.kind = RecordKind::kFrame;
  record.subprotocol = conn.subprotocol;
  record.req_path = conn.path;

  Message& msg = record.msg;
  msg.timestamp_ns = sent.timestamp_ns;
  msg.end_timestamp_ns = sent.timestamp_ns;
  msg.type = sent.type;
  msg.opcode = static_cast<Opcode>(sent.opcode);
  msg.fragments = sent.frames;
  if (IsControlOpcode(sent.opcode)) {
    msg.payload = sent.payload.substr(0, limits.kept());
    msg.payload_size = sent.payload.size();
    return record;
  }

  msg.compressed = sent.compressed;
  if (!sent.compressed) {
    msg.payload = sent.payload.substr(0, limits.kept());
    msg.payload_size = sent.payload.size();
  } else if (limits.reconstruct && DeflateNegotiated(conn)) {
    msg.payload = sent.payload.substr(0, limits.kept());
    msg.payload_size = sent.payload.size();
  } else {
    msg.payload = std::string(kRemovedCompressed);
    msg.payload_size = sent.wire_payload_size;
    msg.removed = true;
  }
  return record;
}

std::vector<Record> FrameRecords(const std::vector<Sent>& sent, const Connection& conn,
                                 const Limits& limits) {
  std::vector<Record> records;
  for (const Sent& message : sent) {
    records.push_back(FrameRecord(message, conn, limits));
  }
  return records;
}

std::string Describe(const Record& record) {
  const Message& msg = record.msg;
  const std::string what = absl::StrCat(
      RecordKindName(record.kind), " ", magic_enum::enum_name(msg.type), " t=", msg.timestamp_ns,
      " to ", msg.end_timestamp_ns, " opcode=", static_cast<int>(msg.opcode),
      " compressed=", static_cast<int>(msg.compressed), " frames=", msg.fragments);
  const std::string payload =
      absl::StrCat(" size=", msg.payload_size, " removed=", static_cast<int>(msg.removed),
                   " payload=", DescribeBytes(msg.payload));
  const std::string output =
      absl::StrCat(" output_size=", record.output_size, " output=", DescribeBytes(record.output));
  return absl::StrCat(what, payload, output, " subprotocol=\"", record.subprotocol, "\" path=\"",
                      record.req_path, "\"");
}

std::vector<Record> WithoutTimestamps(std::vector<Record> records) {
  for (Record& record : records) {
    record.msg.timestamp_ns = 0;
    record.msg.end_timestamp_ns = 0;
  }
  return records;
}

std::vector<std::string> DescribeSide(const std::vector<Record>& records, message_type_t type) {
  std::vector<std::string> lines;
  for (const Record& record : records) {
    if (record.msg.type == type) {
      lines.push_back(Describe(record));
    }
  }
  return lines;
}

::testing::AssertionResult SameRecords(const std::vector<Record>& actual,
                                       const std::vector<Record>& expected) {
  ::testing::AssertionResult requests = SameSide(actual, expected, message_type_t::kRequest);
  if (!requests) {
    return requests;
  }
  return SameSide(actual, expected, message_type_t::kResponse);
}

::testing::AssertionResult SameRecordsBesideControlFrames(const std::vector<Record>& actual,
                                                          const std::vector<Record>& expected) {
  const auto select = [](const std::vector<Record>& records, bool control) {
    std::vector<Record> selected;
    std::copy_if(records.begin(), records.end(), std::back_inserter(selected),
                 [control](const Record& r) { return IsControl(r.msg.opcode) == control; });
    return selected;
  };
  ::testing::AssertionResult control = SameRecords(select(actual, true), select(expected, true));
  if (!control) {
    return control;
  }
  return SameRecords(select(actual, false), select(expected, false));
}

::testing::AssertionResult SoundRecords(const std::vector<Record>& actual,
                                        const std::vector<Record>& expected, size_t* shown) {
  size_t count = 0;
  ::testing::AssertionResult requests =
      SoundSide(actual, expected, message_type_t::kRequest, &count);
  if (!requests) {
    return requests;
  }
  ::testing::AssertionResult responses =
      SoundSide(actual, expected, message_type_t::kResponse, &count);
  if (shown != nullptr) {
    *shown = count;
  }
  return responses;
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
