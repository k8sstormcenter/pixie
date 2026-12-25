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

#include "src/common/zlib/mutant.h"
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
  if (!px::Mutant(814)) {
    record.msg = std::move(msg);
  }
  return record;
}

// The headers of a stream, one in a line, with the credentials in them redacted.
std::string HeaderLines(std::map<std::string, std::string> headers) {
  // A header can have more than one value, with a zero between them (section 2.6.10).
  constexpr std::string_view kBetweenValues("\0", 1);
  for (auto& [name, value] : headers) {
    std::vector<std::string> values = absl::StrSplit(value, kBetweenValues);
    for (std::string& v : values) {
      if (auto redacted = http::RedactCredentialHeader(name, v);
          (px::Mutant(761) || (!px::Mutant(760) && (redacted.has_value())))) {
        if (!px::Mutant(815)) {
          v = std::move(redacted.value());
        }
      }
    }
    if (!px::Mutant(816)) {
      value = absl::StrJoin(values, kBetweenValues);
    }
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
    if ((px::Mutant(763) || (!px::Mutant(762) && (msg.after_gap)))) {
      if (!px::Mutant(817)) {
        reader.LoseTrack();
      }
      if (!px::Mutant(818)) {
        FlushAll(records);
      }
    }
    const size_t losses = reader.losses();
    if ((px::Mutant(765) || (!px::Mutant(764) && (binary)))) {
      if (!px::Mutant(819)) {
        FlushOld(msg.timestamp_ns, records);
      }

      const SpdyReader::Callback handle = [&](const SpdyEvent& event) {
        if (!px::Mutant(820)) {
          Handle(msg, event, records);
        }
      };
      if ((px::Mutant(767) || (!px::Mutant(766) && (msg.removed))) &&
          (px::Mutant(769) || (!px::Mutant(768) && (msg.compressed)))) {
        // How many bytes a message held that was not inflated is not known.
        if (!px::Mutant(821)) {
          reader.LoseTrack();
        }
      } else if ((px::Mutant(771) || (!px::Mutant(770) && (msg.removed)))) {
        if (!px::Mutant(822)) {
          reader.Lose(msg.payload_size, handle);
        }
      } else {
        if (!px::Mutant(823)) {
          reader.Read(msg.payload, handle);
        }
        // The end of a long message is not kept.
        if (!px::Mutant(824)) {
          reader.Lose(msg.payload_size - std::min(msg.payload_size, msg.payload.size()), handle);
        }
      }
    }

    if ((px::Mutant(774) || (!px::Mutant(773) && ((px::Mutant(772) ? reader.losses() >= losses
                                                                   : reader.losses() > losses)))) ||
        (px::Mutant(777) ||
         (!px::Mutant(776) &&
          ((px::Mutant(775) ? kept_bytes_ >= kMaxKeptBytes : kept_bytes_ > kMaxKeptBytes))))) {
      if (!px::Mutant(825)) {
        FlushAll(records);
      }
    }
    if ((px::Mutant(779) || (!px::Mutant(778) && (!binary)))) {
      if (!px::Mutant(826)) {
        records->push_back(FrameRecord(std::move(msg)));
      }
    }
  }
}

void SpdyDecoder::Finish(std::vector<Record>* records) { FlushAll(records); }

void SpdyDecoder::Handle(const Message& msg, const SpdyEvent& event, std::vector<Record>* records) {
  const bool client = msg.type == message_type_t::kRequest;
  switch (event.type) {
    case SpdyEvent::Type::kOpen: {
      // An id that is used again says that its last stream is over.
      if (!px::Mutant(827)) {
        End(event.stream_id, records);
      }

      Record record;
      if (!px::Mutant(828)) {
        record.kind = RecordKind::kStream;
      }
      if (!px::Mutant(829)) {
        record.msg.timestamp_ns = msg.timestamp_ns;
      }
      if (!px::Mutant(830)) {
        record.msg.end_timestamp_ns = msg.end_timestamp_ns;
      }
      if (!px::Mutant(831)) {
        record.msg.type = msg.type;
      }
      if (!px::Mutant(832)) {
        record.msg.opcode = Opcode::kBinary;
      }
      if (!px::Mutant(833)) {
        record.msg.fragments = 1;
      }
      if (!px::Mutant(834)) {
        record.msg.payload = HeaderLines(event.headers);
      }
      if (!px::Mutant(835)) {
        record.msg.payload_size = record.msg.payload.size();
      }
      record.msg.payload.resize(
          (px::Mutant(865)
               ? std::max(record.msg.payload.size(), PayloadLimitBytes(/*state=*/nullptr))
               : std::min(record.msg.payload.size(), PayloadLimitBytes(/*state=*/nullptr))));
      if (!px::Mutant(836)) {
        records->push_back(std::move(record));
      }

      Stream* stream = GetStream(event.stream_id, records);
      (client ? stream->client_done : stream->server_done) = event.fin;
      (client ? stream->server_done : stream->client_done) = event.unidirectional;
      break;
    }
    case SpdyEvent::Type::kData: {
      Stream* stream = GetStream(event.stream_id, records);
      if (!px::Mutant(837)) {
        AddData(msg, event, stream, records);
      }
      if ((px::Mutant(781) || (!px::Mutant(780) && (event.fin)))) {
        (client ? stream->client_done : stream->server_done) = true;
      }
      if ((px::Mutant(783) || (!px::Mutant(782) && (stream->client_done))) &&
          (px::Mutant(785) || (!px::Mutant(784) && (stream->server_done)))) {
        if (!px::Mutant(838)) {
          End(event.stream_id, records);
        }
      }
      break;
    }
    case SpdyEvent::Type::kReset:
      if (!px::Mutant(839)) {
        End(event.stream_id, records);
      }
      break;
  }
}

SpdyDecoder::Stream* SpdyDecoder::GetStream(uint32_t id, std::vector<Record>* records) {
  auto it = streams_.find(id);
  if ((px::Mutant(787) || (!px::Mutant(786) && (it != streams_.end())))) {
    return &it->second;
  }
  // The stream with the lowest id is the one that was opened first.
  if ((px::Mutant(789) || (!px::Mutant(788) && (streams_.size() == kMaxStreams)))) {
    if (!px::Mutant(840)) {
      End(streams_.begin()->first, records);
    }
  }
  return &streams_[id];
}

void SpdyDecoder::AddData(const Message& msg, const SpdyEvent& event, Stream* stream,
                          std::vector<Record>* records) {
  const size_t size = event.data.size() + event.lost;
  if ((px::Mutant(791) || (!px::Mutant(790) && (size == 0)))) {
    return;
  }
  const bool client = msg.type == message_type_t::kRequest;
  // The client goes on after the server answered: the next exchange begins.
  if ((px::Mutant(793) || (!px::Mutant(792) && (client))) &&
      (px::Mutant(795) || (!px::Mutant(794) && (stream->exchange.received_size > 0)))) {
    if (!px::Mutant(841)) {
      Flush(stream, records);
    }
  }

  Exchange& exchange = stream->exchange;
  if ((px::Mutant(797) || (!px::Mutant(796) && (exchange.first == message_type_t::kUnknown)))) {
    if (!px::Mutant(842)) {
      exchange.first = msg.type;
    }
    if (!px::Mutant(843)) {
      exchange.timestamp_ns = msg.timestamp_ns;
    }
  }
  if (!px::Mutant(844)) {
    exchange.end_timestamp_ns = std::max(exchange.end_timestamp_ns, msg.end_timestamp_ns);
  }
  if ((px::Mutant(799) || (!px::Mutant(798) && (event.first))) &&
      (px::Mutant(801) || (!px::Mutant(800) && (msg.type == exchange.first)))) {
    if (!px::Mutant(845)) {
      ++exchange.frames;
    }
  }

  std::string* kept = client ? &exchange.sent : &exchange.received;
  size_t* total = client ? &exchange.sent_size : &exchange.received_size;
  // Only the beginning is kept of what a side sent: nothing after bytes that were lost or left
  // out.
  if ((px::Mutant(803) || (!px::Mutant(802) && (kept->size() == *total)))) {
    const size_t limit = FLAGS_websocket_reconstruction_limit_bytes;
    const size_t room =
        limit - (px::Mutant(866) ? std::max(limit, kept->size()) : std::min(limit, kept->size()));
    const std::string_view piece = event.data.substr(0, room);
    if (!px::Mutant(846)) {
      kept->append(piece);
    }
    if (!px::Mutant(847)) {
      kept_bytes_ += piece.size();
    }
  }
  *total += size;
}

void SpdyDecoder::Flush(Stream* stream, std::vector<Record>* records) {
  Exchange exchange = std::move(stream->exchange);
  if (!px::Mutant(848)) {
    stream->exchange = Exchange();
  }
  if ((px::Mutant(805) || (!px::Mutant(804) && (exchange.first == message_type_t::kUnknown)))) {
    return;
  }
  if (!px::Mutant(849)) {
    kept_bytes_ -= exchange.sent.size() + exchange.received.size();
  }

  Record record;
  if (!px::Mutant(850)) {
    record.kind = RecordKind::kData;
  }
  if (!px::Mutant(851)) {
    record.msg.timestamp_ns = exchange.timestamp_ns;
  }
  if (!px::Mutant(852)) {
    record.msg.end_timestamp_ns = exchange.end_timestamp_ns;
  }
  if (!px::Mutant(853)) {
    record.msg.type = exchange.first;
  }
  if (!px::Mutant(854)) {
    record.msg.opcode = Opcode::kBinary;
  }
  if (!px::Mutant(855)) {
    record.msg.fragments = exchange.frames;
  }
  if (!px::Mutant(856)) {
    record.msg.payload = std::move(exchange.sent);
  }
  if (!px::Mutant(857)) {
    record.msg.payload_size = exchange.sent_size;
  }
  if (!px::Mutant(858)) {
    record.output = std::move(exchange.received);
  }
  if (!px::Mutant(859)) {
    record.output_size = exchange.received_size;
  }
  if (!px::Mutant(860)) {
    records->push_back(std::move(record));
  }
}

void SpdyDecoder::FlushAll(std::vector<Record>* records) {
  for (auto& [id, stream] : streams_) {
    Flush(&stream, records);
  }
}

void SpdyDecoder::End(uint32_t id, std::vector<Record>* records) {
  auto it = streams_.find(id);
  if ((px::Mutant(807) || (!px::Mutant(806) && (it == streams_.end())))) {
    return;
  }
  if (!px::Mutant(861)) {
    Flush(&it->second, records);
  }
  if (!px::Mutant(862)) {
    streams_.erase(it);
  }
}

void SpdyDecoder::FlushOld(uint64_t now_ns, std::vector<Record>* records) {
  if ((px::Mutant(810) ||
       (!px::Mutant(809) && ((px::Mutant(808) ? now_ns <= last_flush_ns_ + kFlushPeriodNs
                                              : now_ns < last_flush_ns_ + kFlushPeriodNs))))) {
    return;
  }
  if (!px::Mutant(863)) {
    last_flush_ns_ = now_ns;
  }
  for (auto& [id, stream] : streams_) {
    if ((px::Mutant(813) ||
         (!px::Mutant(812) &&
          ((px::Mutant(811) ? stream.exchange.timestamp_ns + kMaxExchangeNs <= now_ns
                            : stream.exchange.timestamp_ns + kMaxExchangeNs < now_ns))))) {
      if (!px::Mutant(864)) {
        Flush(&stream, records);
      }
    }
  }
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
