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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/loss_model.h"

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

bool IsControlOpcode(uint8_t opcode) { return opcode & 0x8; }

// Whether the tracer inflates a message.
bool IsInflated(const Sent& sent, const Connection& conn, const Limits& limits) {
  return sent.compressed && limits.reconstruct && DeflateNegotiated(conn);
}

// What the loss of compressed bytes of a side does to the compressed messages that the side
// sends later: if each is deflated with the window that the ones before it left, none of them
// can be inflated any more.
void BreakDeflateStream(const Scenario& scenario, const Limits& limits, message_type_t type,
                        size_t first_message, std::vector<std::optional<Record>>* expected) {
  if (!DeflateOptions(scenario.conn, type).context_takeover) {
    return;
  }
  for (size_t i = first_message; i < scenario.messages.size(); ++i) {
    const Sent& sent = scenario.messages[i];
    if (sent.type != type || !IsInflated(sent, scenario.conn, limits) ||
        !(*expected)[i].has_value()) {
      continue;
    }
    Message& msg = (*expected)[i]->msg;
    msg.payload = std::string(kRemovedCompressed);
    msg.payload_size = sent.wire_payload_size;
    msg.removed = true;
  }
}

std::vector<std::optional<Record>> AllRecords(const Scenario& scenario, const Limits& limits) {
  std::vector<std::optional<Record>> expected;
  for (const Sent& sent : scenario.messages) {
    expected.push_back(FrameRecord(sent, scenario.conn, limits));
  }
  return expected;
}

std::vector<Record> Shown(const std::vector<std::optional<Record>>& expected) {
  std::vector<Record> records;
  for (const std::optional<Record>& record : expected) {
    if (record.has_value()) {
      records.push_back(record.value());
    }
  }
  return records;
}

// A header, as RFC 6455 (section 5.2) and RFC 7692 (section 6) have a peer read it.
struct ReadHeader {
  uint8_t first_byte = 0;
  size_t size = 0;
  uint64_t payload_length = 0;
};

// The header that is at a position of a stream, or nothing if none of the side can be there.
std::optional<ReadHeader> ReadHeaderAt(std::string_view stream, size_t pos, bool masked,
                                       bool compressed) {
  const auto byte = [&](size_t i) { return static_cast<uint8_t>(stream[pos + i]); };
  if (pos + 2 > stream.size()) {
    return std::nullopt;
  }
  ReadHeader header;
  header.first_byte = byte(0);
  const uint8_t opcode = header.first_byte & 0x0f;
  const bool fin = header.first_byte & 0x80;
  const bool rsv1 = header.first_byte & 0x40;
  if ((header.first_byte & 0x30) || (opcode > kOpBinary && opcode < kOpClose) || opcode > kOpPong) {
    return std::nullopt;
  }
  if (rsv1 && (!compressed || (opcode != kOpText && opcode != kOpBinary))) {
    return std::nullopt;
  }
  if (static_cast<bool>(byte(1) & 0x80) != masked) {
    return std::nullopt;
  }

  header.size = 2;
  header.payload_length = byte(1) & 0x7f;
  const size_t length_size =
      header.payload_length == 126 ? 2 : (header.payload_length == 127 ? 8 : 0);
  header.size += length_size + (masked ? kMaskingKeySize : 0);
  if (pos + header.size > stream.size()) {
    return std::nullopt;
  }
  if (length_size > 0) {
    header.payload_length = 0;
    for (size_t i = 0; i < length_size; ++i) {
      header.payload_length = (header.payload_length << 8) | byte(2 + i);
    }
  }
  if (IsControlOpcode(opcode) && (!fin || header.payload_length > 125)) {
    return std::nullopt;
  }
  return header;
}

// The bytes of a side, as they were sent, and where its frames and its events are in them.
struct Stream {
  std::string bytes;
  bool masked = false;
  bool compressed = false;
  std::set<size_t> frames;
  std::set<size_t> event_begins;
  std::set<size_t> event_ends;
};

// What the bytes from a position on read as.
struct Reading {
  // Where the first frame starts that they are taken for.
  size_t start = 0;
  // How many headers there are before the first one that was sent.
  int made_up = 0;
};

// Reads the bytes from a position on as frames, and returns nothing if they do not show enough of
// them. This asks for less than the tracer does, which also looks at the order of the frames and at
// their masking keys: it finds all that the tracer can take for frames, and a little more.
std::optional<Reading> ReadAsFrames(const Stream& stream, size_t begin, bool from_event) {
  Reading reading;
  reading.start = begin;
  int headers = 0;
  bool sent = false;
  size_t pos = begin;
  while (true) {
    if (pos > begin && stream.event_ends.count(pos) != 0 &&
        (headers + 1 >= kHeadersThatShowFrames || (from_event && headers > 0))) {
      return reading;
    }
    const std::optional<ReadHeader> header =
        ReadHeaderAt(stream.bytes, pos, stream.masked, stream.compressed);
    if (!header.has_value()) {
      return std::nullopt;
    }
    // A frame that neither starts nor ends a message does not count.
    if (header->first_byte != 0) {
      ++headers;
    } else if (pos == begin && !from_event) {
      return std::nullopt;
    }
    sent = sent || stream.frames.count(pos) != 0;
    reading.made_up += sent ? 0 : 1;
    if (headers >= kHeadersThatShowFrames) {
      return reading;
    }
    if (header->payload_length > stream.bytes.size() - pos - header->size) {
      return std::nullopt;
    }
    const size_t next = pos + header->size + header->payload_length;
    if (pos == begin && !from_event && header->payload_length < 126) {
      reading.start = next;
    }
    pos = next;
  }
}

Stream StreamOf(const Scenario& scenario, message_type_t type, const std::vector<Chunk>& events) {
  Stream stream;
  stream.masked = type == message_type_t::kRequest;
  stream.compressed = !scenario.conn.extensions.empty();
  for (const Sent& write : scenario.writes) {
    if (write.type == type) {
      stream.bytes += write.wire;
    }
  }
  for (const PlacedFrame& frame : FramesOf(scenario, type)) {
    stream.frames.insert(frame.begin);
  }
  for (const Chunk& event : events) {
    if (event.type == type) {
      stream.event_begins.insert(event.pos);
      stream.event_ends.insert(event.pos + event.bytes.size());
    }
  }
  return stream;
}

// The first frame that was sent from the given position on, and that starts or ends a message.
size_t NextFrame(const Stream& stream, size_t pos) {
  for (auto it = stream.frames.lower_bound(pos); it != stream.frames.end(); ++it) {
    if (stream.bytes[*it] != 0) {
      return *it;
    }
  }
  return stream.bytes.size();
}

// A message of the side that lost bytes, and what is expected of its record.
struct ExpectedMessage {
  std::string line;
  bool required = true;
  // Whether bytes of the message were lost.
  bool touched = false;
};

bool Matches(const ExpectedMessage& message, const Record& record) {
  return Describe(record) == message.line ||
         (message.touched && record.msg.removed && record.msg.payload == kRemovedIncomplete);
}

::testing::AssertionResult MatchesInOrder(const std::vector<Record>& records, message_type_t type,
                                          const std::vector<ExpectedMessage>& messages) {
  size_t next = 0;
  for (const Record& record : records) {
    if (record.msg.type != type) {
      continue;
    }
    while (next < messages.size() && !Matches(messages[next], record)) {
      if (messages[next].required) {
        return ::testing::AssertionFailure()
               << "expected: " << messages[next].line << "\n  actual:   " << Describe(record);
      }
      ++next;
    }
    if (next == messages.size()) {
      return ::testing::AssertionFailure() << "not expected: " << Describe(record);
    }
    ++next;
  }
  for (; next < messages.size(); ++next) {
    if (messages[next].required) {
      return ::testing::AssertionFailure() << "missing: " << messages[next].line;
    }
  }
  return ::testing::AssertionSuccess();
}

}  // namespace

std::vector<Chunk> Lose(const std::vector<Chunk>& chunks, Loss loss, message_type_t type,
                        size_t begin, size_t end) {
  return loss == Loss::kNotCaptured ? Blank(chunks, type, begin, end)
                                    : Drop(chunks, type, begin, end);
}

std::vector<PlacedFrame> FramesOf(const Scenario& scenario, message_type_t type) {
  std::vector<PlacedFrame> frames;
  size_t offset = 0;
  for (size_t i = 0; i < scenario.messages.size(); ++i) {
    const Sent& sent = scenario.messages[i];
    if (sent.type != type) {
      continue;
    }
    for (size_t f = 0; f < sent.frame_spans.size(); ++f) {
      const FrameSpan& span = sent.frame_spans[f];
      PlacedFrame frame;
      frame.message = i;
      frame.index = f;
      frame.begin = offset + span.begin;
      frame.payload = offset + span.payload;
      frame.end = offset + span.end;
      frames.push_back(frame);
    }
    offset += sent.wire.size();
  }
  return frames;
}

bool HasPlacedFrames(const Scenario& scenario) {
  if (scenario.writes.size() != scenario.messages.size()) {
    return false;
  }
  return std::all_of(scenario.messages.begin(), scenario.messages.end(),
                     [](const Sent& sent) { return sent.frame_spans.size() == sent.frames; });
}

Record IncompleteRecord(const Sent& sent, const Connection& conn, const Limits& limits,
                        size_t frames_seen) {
  Record record = FrameRecord(sent, conn, limits);
  record.msg.payload = std::string(kRemovedIncomplete);
  record.msg.removed = true;
  record.msg.fragments = frames_seen;
  record.msg.payload_size = 0;
  for (size_t f = 0; f < frames_seen; ++f) {
    record.msg.payload_size += sent.frame_spans[f].end - sent.frame_spans[f].payload;
  }
  return record;
}

std::vector<Record> ExpectedWithoutPayloadBytes(const Scenario& scenario, const Limits& limits,
                                                Loss loss, const std::vector<PlacedFrame>& frames,
                                                size_t index, size_t begin, size_t end) {
  const PlacedFrame& frame = frames[index];
  const Sent& sent = scenario.messages[frame.message];
  std::vector<std::optional<Record>> expected = AllRecords(scenario, limits);

  // The tracer keeps the beginning of the payload of a frame, and all of it if it inflates the
  // message. Bytes that it does not keep are not missed.
  const size_t size = frame.end - frame.payload;
  const bool inflated = IsInflated(sent, scenario.conn, limits);
  const bool whole = IsControlOpcode(sent.opcode) || inflated;
  const size_t kept = whole ? size : std::min(size, limits.kept());
  if (begin - frame.payload >= kept) {
    return Shown(expected);
  }

  if (IsControlOpcode(sent.opcode)) {
    // A control frame says nothing without its payload.
    expected[frame.message].reset();
    return Shown(expected);
  }

  // Zeros stand in the place of bytes that were not captured, and bytes that are kept follow
  // missing ones: either way the tracer has the frame to its end, and knows that it is not
  // whole.
  const bool kept_to_the_end = loss == Loss::kNotCaptured || end - frame.payload < kept;
  if (kept_to_the_end) {
    expected[frame.message] = IncompleteRecord(sent, scenario.conn, limits, sent.frames);
    if (inflated) {
      BreakDeflateStream(scenario, limits, sent.type, frame.message + 1, &expected);
    }
    return Shown(expected);
  }

  // Nothing that the tracer keeps of the frame follows the missing bytes. The tracer learns
  // from the next frame that the message is over, and takes the bytes for lost between frames.
  if (index + 1 == frames.size()) {
    expected[frame.message].reset();
    return Shown(expected);
  }
  expected[frame.message] = IncompleteRecord(sent, scenario.conn, limits, frame.index + 1);
  BreakDeflateStream(scenario, limits, sent.type, frame.message + 1, &expected);
  return Shown(expected);
}

std::vector<Record> ExpectedWithoutFrames(const Scenario& scenario, const Limits& limits,
                                          message_type_t type,
                                          const std::vector<PlacedFrame>& frames, size_t first,
                                          size_t last) {
  std::vector<std::optional<Record>> expected = AllRecords(scenario, limits);
  // The tracer learns of the loss from the first frame that arrives after it.
  const bool frame_after = last + 1 < frames.size();

  for (size_t i = first; i <= last; ++i) {
    const PlacedFrame& frame = frames[i];
    const Sent& sent = scenario.messages[frame.message];
    // What the frames before the first lost one of its message are shown as.
    const bool first_of_message = i == first || frames[i - 1].message != frame.message;
    if (!first_of_message) {
      continue;
    }
    if (frame.index == 0 || IsControlOpcode(sent.opcode) || !frame_after) {
      expected[frame.message].reset();
    } else {
      expected[frame.message] = IncompleteRecord(sent, scenario.conn, limits, frame.index);
    }
  }
  if (frame_after) {
    BreakDeflateStream(scenario, limits, type, frames[last].message + 1, &expected);
  }
  return Shown(expected);
}

Doubt DoubtAfterLoss(const Scenario& scenario, message_type_t type,
                     const std::vector<Chunk>& events, size_t end_of_loss) {
  const Stream stream = StreamOf(scenario, type, events);
  const size_t next_frame = NextFrame(stream, end_of_loss);

  Doubt doubt = Doubt::kNone;
  for (size_t pos = end_of_loss; pos < next_frame; ++pos) {
    const bool from_event = pos == end_of_loss || stream.event_begins.count(pos) != 0;
    const std::optional<Reading> reading = ReadAsFrames(stream, pos, from_event);
    if (!reading.has_value()) {
      continue;
    }
    if (stream.frames.count(reading->start) == 0) {
      return Doubt::kFramesAreMadeUp;
    }
    if (reading->start > next_frame) {
      doubt = Doubt::kFramesAreMissed;
    }
  }

  // Bytes in the middle of the frames that follow can show enough headers before these do, if
  // there are more headers in them than the frames that they are in have.
  constexpr int kMoreHeaders = 2;
  size_t last_frame = next_frame;
  for (int i = 0; i < kHeadersThatShowFrames; ++i) {
    last_frame = NextFrame(stream, last_frame + 1);
  }
  for (size_t pos = next_frame + 1; pos < last_frame; ++pos) {
    if (stream.frames.count(pos) != 0) {
      continue;
    }
    const std::optional<Reading> reading = ReadAsFrames(stream, pos, /*from_event=*/false);
    if (reading.has_value() && reading->made_up >= kMoreHeaders) {
      return Doubt::kFramesAreMadeUp;
    }
  }
  return doubt;
}

::testing::AssertionResult RecordsAfterLoss(const std::vector<Record>& records,
                                            const Scenario& scenario, const Limits& limits,
                                            Loss loss, message_type_t type, size_t begin,
                                            size_t end, Doubt doubt) {
  const std::vector<PlacedFrame> frames = FramesOf(scenario, type);
  for (size_t i = 0; i < frames.size(); ++i) {
    if (frames[i].payload <= begin && end <= frames[i].end) {
      // No header was lost, so that there is nothing to search for.
      const std::vector<Record> expected =
          ExpectedWithoutPayloadBytes(scenario, limits, loss, frames, i, begin, end);
      return SameRecords(records, expected);
    }
  }
  if (doubt == Doubt::kFramesAreMadeUp) {
    return ::testing::AssertionSuccess();
  }
  if (doubt == Doubt::kFramesAreMissed) {
    return SoundRecords(records, FrameRecords(scenario.messages, scenario.conn, limits));
  }

  // The frame with which the tracer goes on: the first one after the loss that starts or ends a
  // message, and that enough others like it follow.
  const auto starts_or_ends = [&](const PlacedFrame& frame) {
    const Sent& sent = scenario.messages[frame.message];
    return sent.wire[sent.frame_spans[frame.index].begin] != 0;
  };
  const auto next = std::find_if(frames.begin(), frames.end(), [&](const PlacedFrame& frame) {
    if (frame.begin < end || !starts_or_ends(frame)) {
      return false;
    }
    const auto first = frames.begin() + (&frame - frames.data());
    return frames.end() - first <= kHeadersLookedAt ||
           std::count_if(first, first + kHeadersLookedAt, starts_or_ends) >= kHeadersThatShowFrames;
  });
  // It is only known to be one from where it is if it follows the loss, or if it is not short.
  const bool next_is_sure =
      next == frames.end() || next->begin == end || next->end - next->payload >= 126;

  std::vector<std::optional<Record>> all = AllRecords(scenario, limits);
  const auto after = std::find_if(frames.begin(), frames.end(), [&](const PlacedFrame& frame) {
    return frame.index == 0 && frame.begin >= end;
  });
  if (after != frames.end()) {
    BreakDeflateStream(scenario, limits, type, after->message, &all);
  }

  std::vector<ExpectedMessage> messages;
  for (size_t i = 0; i < frames.size(); ++i) {
    const PlacedFrame& frame = frames[i];
    if (frame.index == 0) {
      ExpectedMessage message;
      message.line = Describe(all[frame.message].value());
      messages.push_back(std::move(message));
    }
    const bool whole = frame.end <= begin || frame.begin >= end;
    const bool across = frame.index > 0 && frames[i - 1].end <= begin && frame.begin >= end;
    if (!whole || across) {
      messages.back().touched = true;
      messages.back().required = false;
    }
    const bool passed = frame.begin >= end && (next == frames.end() || frame.begin < next->begin);
    if (frame.index == 0 && (passed || (!next_is_sure && next->begin == frame.begin))) {
      messages.back().required = false;
    }
  }
  return MatchesInOrder(records, type, messages);
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
