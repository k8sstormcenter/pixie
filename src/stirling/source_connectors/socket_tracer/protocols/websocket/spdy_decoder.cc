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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/spdy_decoder.h"

#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/str_join.h>
#include <absl/strings/str_split.h>

#include "src/stirling/source_connectors/socket_tracer/protocols/http/credentials.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

// How many streams are followed, and how much their exchanges hold in total. Beyond that, the
// exchanges become records before they are over.
constexpr size_t kMaxStreams = 256;
constexpr size_t kMaxKeptBytes = 1024 * 1024;
// How long an exchange waits for more, and how often that is looked at.
constexpr uint64_t kMaxExchangeNs = 30ULL * 1000 * 1000 * 1000;
constexpr uint64_t kFlushPeriodNs = 1000ULL * 1000 * 1000;

Record FrameRecord(Message msg) {
  Record record;
  record.msg = std::move(msg);
  return record;
}

// The headers of a stream, one in a line, with the credentials in them redacted.
std::string HeaderLines(std::map<std::string, std::string> headers) {
  // A header can have more than one value, with a zero between them (section 2.6.10).
  constexpr std::string_view kBetweenValues("\0", 1);
  for (auto& [name, value] : headers) {
    std::vector<std::string> values = absl::StrSplit(value, kBetweenValues);
    for (std::string& v : values) {
      if (auto redacted = http::RedactCredentialHeader(name, v); redacted.has_value()) {
        v = std::move(redacted.value());
      }
    }
    value = absl::StrJoin(values, kBetweenValues);
  }
  return absl::StrJoin(headers, "\n", absl::PairFormatter(": "));
}

}  // namespace

void SpdyDecoder::Decode(std::vector<Message> messages, std::vector<Record>* records) {
  for (Message& msg : messages) {
    const bool binary = msg.opcode == Opcode::kBinary;
    SpdyReader& reader = msg.type == message_type_t::kRequest ? client_ : server_;
    // Messages that carried bytes of the connection can have been among the bytes that were
    // lost, whatever the message is that comes after them. What comes after lost frames does not
    // go on where an exchange stopped.
    if (msg.after_gap) {
      reader.LoseTrack();
      FlushAll(records);
    }
    const size_t losses = reader.losses();
    if (binary) {
      FlushOld(msg.timestamp_ns, records);

      const SpdyReader::Callback handle = [&](const SpdyEvent& event) {
        Handle(msg, event, records);
      };
      if (msg.removed && msg.compressed) {
        // How many bytes a message held that was not inflated is not known.
        reader.LoseTrack();
      } else if (msg.removed) {
        reader.Lose(msg.payload_size, handle);
      } else {
        reader.Read(msg.payload, handle);
        // The end of a long message is not kept.
        reader.Lose(msg.payload_size - std::min(msg.payload_size, msg.payload.size()), handle);
      }
    }

    if (reader.losses() > losses || kept_bytes_ > kMaxKeptBytes) {
      FlushAll(records);
    }
    if (!binary) {
      records->push_back(FrameRecord(std::move(msg)));
    }
  }
}

void SpdyDecoder::Finish(std::vector<Record>* records) {
  FlushAll(records);
  streams_.clear();
}

void SpdyDecoder::Handle(const Message& msg, const SpdyEvent& event, std::vector<Record>* records) {
  const bool client = msg.type == message_type_t::kRequest;
  switch (event.type) {
    case SpdyEvent::Type::kOpen: {
      // An id that is used again says that its last stream is over.
      End(event.stream_id, records);

      Record record;
      record.kind = RecordKind::kStream;
      record.msg.timestamp_ns = msg.timestamp_ns;
      record.msg.end_timestamp_ns = msg.end_timestamp_ns;
      record.msg.type = msg.type;
      record.msg.opcode = Opcode::kBinary;
      record.msg.fragments = 1;
      record.msg.payload = HeaderLines(event.headers);
      record.msg.payload_size = record.msg.payload.size();
      record.msg.payload.resize(
          std::min(record.msg.payload.size(), PayloadLimitBytes(/*state=*/nullptr)));
      records->push_back(std::move(record));

      Stream* stream = GetStream(event.stream_id, records);
      (client ? stream->client_done : stream->server_done) = event.fin;
      (client ? stream->server_done : stream->client_done) = event.unidirectional;
      break;
    }
    case SpdyEvent::Type::kData: {
      Stream* stream = GetStream(event.stream_id, records);
      AddData(msg, event, stream, records);
      if (event.fin) {
        (client ? stream->client_done : stream->server_done) = true;
      }
      if (stream->client_done && stream->server_done) {
        End(event.stream_id, records);
      }
      break;
    }
    case SpdyEvent::Type::kReset:
      End(event.stream_id, records);
      break;
  }
}

SpdyDecoder::Stream* SpdyDecoder::GetStream(uint32_t id, std::vector<Record>* records) {
  auto it = streams_.find(id);
  if (it != streams_.end()) {
    return &it->second;
  }
  // The stream with the lowest id is the one that was opened first.
  if (streams_.size() == kMaxStreams) {
    End(streams_.begin()->first, records);
  }
  return &streams_[id];
}

void SpdyDecoder::AddData(const Message& msg, const SpdyEvent& event, Stream* stream,
                          std::vector<Record>* records) {
  const size_t size = event.data.size() + event.lost;
  if (size == 0) {
    return;
  }
  const bool client = msg.type == message_type_t::kRequest;
  // The client goes on after the server answered: the next exchange begins.
  if (client && stream->exchange.received_size > 0) {
    Flush(stream, records);
  }

  Exchange& exchange = stream->exchange;
  if (exchange.first == message_type_t::kUnknown) {
    exchange.first = msg.type;
    exchange.timestamp_ns = msg.timestamp_ns;
  }
  exchange.end_timestamp_ns = std::max(exchange.end_timestamp_ns, msg.end_timestamp_ns);
  if (event.first && msg.type == exchange.first) {
    ++exchange.frames;
  }

  std::string* kept = client ? &exchange.sent : &exchange.received;
  size_t* total = client ? &exchange.sent_size : &exchange.received_size;
  // Only the beginning is kept of what a side sent: nothing after bytes that were lost or left
  // out.
  if (kept->size() == *total) {
    const size_t limit = FLAGS_websocket_reconstruction_limit_bytes;
    const size_t room = limit - std::min(limit, kept->size());
    const std::string_view piece = event.data.substr(0, room);
    kept->append(piece);
    kept_bytes_ += piece.size();
  }
  *total += size;
}

void SpdyDecoder::Flush(Stream* stream, std::vector<Record>* records) {
  Exchange exchange = std::move(stream->exchange);
  stream->exchange = Exchange();
  if (exchange.first == message_type_t::kUnknown) {
    return;
  }
  kept_bytes_ -= exchange.sent.size() + exchange.received.size();

  Record record;
  record.kind = RecordKind::kData;
  record.msg.timestamp_ns = exchange.timestamp_ns;
  record.msg.end_timestamp_ns = exchange.end_timestamp_ns;
  record.msg.type = exchange.first;
  record.msg.opcode = Opcode::kBinary;
  record.msg.fragments = exchange.frames;
  record.msg.payload = std::move(exchange.sent);
  record.msg.payload_size = exchange.sent_size;
  record.output = std::move(exchange.received);
  record.output_size = exchange.received_size;
  records->push_back(std::move(record));
}

void SpdyDecoder::FlushAll(std::vector<Record>* records) {
  for (auto& [id, stream] : streams_) {
    Flush(&stream, records);
  }
}

void SpdyDecoder::End(uint32_t id, std::vector<Record>* records) {
  auto it = streams_.find(id);
  if (it == streams_.end()) {
    return;
  }
  Flush(&it->second, records);
  streams_.erase(it);
}

void SpdyDecoder::FlushOld(uint64_t now_ns, std::vector<Record>* records) {
  if (now_ns < last_flush_ns_ + kFlushPeriodNs) {
    return;
  }
  last_flush_ns_ = now_ns;
  for (auto& [id, stream] : streams_) {
    if (stream.exchange.timestamp_ns + kMaxExchangeNs < now_ns) {
      Flush(&stream, records);
    }
  }
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
