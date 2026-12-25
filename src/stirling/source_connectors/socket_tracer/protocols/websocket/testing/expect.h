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

#include <string>
#include <vector>

#include "src/common/base/base.h"
#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

// Says what the tracer is expected to make of what was sent. This is written from what the
// records of the table are meant to hold, and it looks at whole messages only: it knows nothing
// of frames that arrive in pieces, nor of the state that the tracer keeps between them.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// What the tracer puts in the place of a payload that it does not show.
constexpr std::string_view kRemovedCompressed = "<removed: compressed>";
constexpr std::string_view kRemovedIncomplete = "<removed: incomplete>";

// What the flags of the tracer say about how much of a message a record holds.
struct Limits {
  // Whether messages are reconstructed.
  bool reconstruct = false;
  // How much of the payload of a message is kept without reconstruction, and with it.
  size_t payload_limit = 1024;
  size_t reconstruction_limit = 256 * 1024;

  // How much of the payload of a message is kept.
  size_t kept() const;
};

// The limits that the flags of the tracer have now.
Limits CurrentLimits();

// Whether the two sides agreed on permessage-deflate.
bool DeflateNegotiated(const Connection& conn);

// The record of a message that arrived whole, and that is not taken for a part of a protocol
// that the messages carry.
Record FrameRecord(const Sent& sent, const Connection& conn, const Limits& limits);

// The records of the messages of a session, in the order in which the messages were sent.
std::vector<Record> FrameRecords(const std::vector<Sent>& sent, const Connection& conn,
                                 const Limits& limits);

// A line that says all that a record holds. A long payload is given by its size, a hash of its
// bytes, and its beginning.
std::string Describe(const Record& record);

// The records without the times of their messages, for what is sent in a way that the times do
// not follow from.
std::vector<Record> WithoutTimestamps(std::vector<Record> records);

// The lines of the records of one side, in the order of the records.
std::vector<std::string> DescribeSide(const std::vector<Record>& records, message_type_t type);

// Whether the records are the expected ones. The records of a side are compared in their order;
// how the records of the two sides are ordered among one another is not compared.
::testing::AssertionResult SameRecords(const std::vector<Record>& actual,
                                       const std::vector<Record>& expected);

// As SameRecords(), but the control frames of a side and its other messages are compared apart
// from one another. A control frame can be sent inside a message: which of the two is the first
// record depends on whether they arrive in the same iteration.
::testing::AssertionResult SameRecordsBesideControlFrames(const std::vector<Record>& actual,
                                                          const std::vector<Record>& expected);

// Whether the records hold nothing that was not sent: each record of a side that shows a payload
// is the record of a message of that side, and these come in the order in which the messages
// were sent. A record whose payload was removed says nothing about the bytes of its message, and
// is not compared. If `shown` is given, it is set to the number of records that show a payload.
::testing::AssertionResult SoundRecords(const std::vector<Record>& actual,
                                        const std::vector<Record>& expected,
                                        size_t* shown = nullptr);

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
