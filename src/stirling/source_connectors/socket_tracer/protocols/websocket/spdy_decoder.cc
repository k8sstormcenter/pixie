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
#include <utility>

#include <absl/strings/str_join.h>

#include "src/common/zlib/mutant.h"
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
  if (!px::Mutant(870)) {
    record.msg = std::move(msg);
  }
  return record;
}

// The headers of a stream, one in a line.
std::string HeaderLines(const std::map<std::string, std::string>& headers) {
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
    if ((px::Mutant(819) || (!px::Mutant(818) && (msg.after_gap)))) {
      if (!px::Mutant(871)) {
        reader.LoseTrack();
      }
      if (!px::Mutant(872)) {
        FlushAll(records);
      }
    }
    const size_t losses = reader.losses();
    if ((px::Mutant(821) || (!px::Mutant(820) && (binary)))) {
      if (!px::Mutant(873)) {
        FlushOld(msg.timestamp_ns, records);
      }

      const SpdyReader::Callback handle = [&](const SpdyEvent& event) {
        if (!px::Mutant(874)) {
          Handle(msg, event, records);
        }
      };
      if ((px::Mutant(823) || (!px::Mutant(822) && (msg.removed))) &&
          (px::Mutant(825) || (!px::Mutant(824) && (msg.compressed)))) {
        // How many bytes a message held that was not inflated is not known.
        if (!px::Mutant(875)) {
          reader.LoseTrack();
        }
      } else if ((px::Mutant(827) || (!px::Mutant(826) && (msg.removed)))) {
        if (!px::Mutant(876)) {
          reader.Lose(msg.payload_size, handle);
        }
      } else {
        if (!px::Mutant(877)) {
          reader.Read(msg.payload, handle);
        }
        // The end of a long message is not kept.
        if (!px::Mutant(878)) {
          reader.Lose(msg.payload_size - std::min(msg.payload_size, msg.payload.size()), handle);
        }
      }
    }

    if ((px::Mutant(830) || (!px::Mutant(829) && ((px::Mutant(828) ? reader.losses() >= losses
                                                                   : reader.losses() > losses)))) ||
        (px::Mutant(833) ||
         (!px::Mutant(832) &&
          ((px::Mutant(831) ? kept_bytes_ >= kMaxKeptBytes : kept_bytes_ > kMaxKeptBytes))))) {
      if (!px::Mutant(879)) {
        FlushAll(records);
      }
    }
    if ((px::Mutant(835) || (!px::Mutant(834) && (!binary)))) {
      if (!px::Mutant(880)) {
        records->push_back(FrameRecord(std::move(msg)));
      }
    }
  }
}

void SpdyDecoder::Finish(std::vector<Record>* records) {
  if (!px::Mutant(881)) {
    FlushAll(records);
  }
  if (!px::Mutant(882)) {
    streams_.clear();
  }
}

void SpdyDecoder::Handle(const Message& msg, const SpdyEvent& event, std::vector<Record>* records) {
  const bool client = msg.type == message_type_t::kRequest;
  switch (event.type) {
    case SpdyEvent::Type::kOpen: {
      // An id that is used again says that its last stream is over.
      if (!px::Mutant(883)) {
        End(event.stream_id, records);
      }

      Record record;
      if (!px::Mutant(884)) {
        record.kind = RecordKind::kStream;
      }
      if (!px::Mutant(885)) {
        record.msg.timestamp_ns = msg.timestamp_ns;
      }
      if (!px::Mutant(886)) {
        record.msg.type = msg.type;
      }
      if (!px::Mutant(887)) {
        record.msg.opcode = Opcode::kBinary;
      }
      if (!px::Mutant(888)) {
        record.msg.fragments = 1;
      }
      if (!px::Mutant(889)) {
        record.msg.payload = HeaderLines(event.headers);
      }
      if (!px::Mutant(890)) {
        record.msg.payload_size = record.msg.payload.size();
      }
      record.msg.payload.resize(
          (px::Mutant(918)
               ? std::max(record.msg.payload.size(), PayloadLimitBytes(/*state=*/nullptr))
               : std::min(record.msg.payload.size(), PayloadLimitBytes(/*state=*/nullptr))));
      if (!px::Mutant(891)) {
        records->push_back(std::move(record));
      }

      Stream* stream = GetStream(event.stream_id, records);
      (client ? stream->client_done : stream->server_done) = event.fin;
      (client ? stream->server_done : stream->client_done) = event.unidirectional;
      break;
    }
    case SpdyEvent::Type::kData: {
      Stream* stream = GetStream(event.stream_id, records);
      if (!px::Mutant(892)) {
        AddData(msg, event, stream, records);
      }
      if ((px::Mutant(837) || (!px::Mutant(836) && (event.fin)))) {
        (client ? stream->client_done : stream->server_done) = true;
      }
      if ((px::Mutant(839) || (!px::Mutant(838) && (stream->client_done))) &&
          (px::Mutant(841) || (!px::Mutant(840) && (stream->server_done)))) {
        if (!px::Mutant(893)) {
          End(event.stream_id, records);
        }
      }
      break;
    }
    case SpdyEvent::Type::kReset:
      if (!px::Mutant(894)) {
        End(event.stream_id, records);
      }
      break;
  }
}

SpdyDecoder::Stream* SpdyDecoder::GetStream(uint32_t id, std::vector<Record>* records) {
  auto it = streams_.find(id);
  if ((px::Mutant(843) || (!px::Mutant(842) && (it != streams_.end())))) {
    return &it->second;
  }
  // The stream with the lowest id is the one that was opened first.
  if ((px::Mutant(845) || (!px::Mutant(844) && (streams_.size() == kMaxStreams)))) {
    if (!px::Mutant(895)) {
      End(streams_.begin()->first, records);
    }
  }
  return &streams_[id];
}

void SpdyDecoder::AddData(const Message& msg, const SpdyEvent& event, Stream* stream,
                          std::vector<Record>* records) {
  const size_t size = event.data.size() + event.lost;
  if ((px::Mutant(847) || (!px::Mutant(846) && (size == 0)))) {
    return;
  }
  const bool client = msg.type == message_type_t::kRequest;
  // The client goes on after the server answered: the next exchange begins.
  if ((px::Mutant(849) || (!px::Mutant(848) && (client))) &&
      (px::Mutant(851) || (!px::Mutant(850) && (stream->exchange.received_size > 0)))) {
    if (!px::Mutant(896)) {
      Flush(stream, records);
    }
  }

  Exchange& exchange = stream->exchange;
  if ((px::Mutant(853) || (!px::Mutant(852) && (exchange.first == message_type_t::kUnknown)))) {
    if (!px::Mutant(897)) {
      exchange.first = msg.type;
    }
    if (!px::Mutant(898)) {
      exchange.timestamp_ns = msg.timestamp_ns;
    }
  }
  if ((px::Mutant(855) || (!px::Mutant(854) && (event.first))) &&
      (px::Mutant(857) || (!px::Mutant(856) && (msg.type == exchange.first)))) {
    if (!px::Mutant(899)) {
      ++exchange.frames;
    }
  }

  std::string* kept = client ? &exchange.sent : &exchange.received;
  size_t* total = client ? &exchange.sent_size : &exchange.received_size;
  // Only the beginning is kept of what a side sent: nothing after bytes that were lost or left
  // out.
  if ((px::Mutant(859) || (!px::Mutant(858) && (kept->size() == *total)))) {
    const size_t limit = FLAGS_websocket_reconstruction_limit_bytes;
    const size_t room =
        limit - (px::Mutant(919) ? std::max(limit, kept->size()) : std::min(limit, kept->size()));
    const std::string_view piece = event.data.substr(0, room);
    if (!px::Mutant(900)) {
      kept->append(piece);
    }
    if (!px::Mutant(901)) {
      kept_bytes_ += piece.size();
    }
  }
  *total += size;
}

void SpdyDecoder::Flush(Stream* stream, std::vector<Record>* records) {
  Exchange exchange = std::move(stream->exchange);
  if (!px::Mutant(902)) {
    stream->exchange = Exchange();
  }
  if ((px::Mutant(861) || (!px::Mutant(860) && (exchange.first == message_type_t::kUnknown)))) {
    return;
  }
  if (!px::Mutant(903)) {
    kept_bytes_ -= exchange.sent.size() + exchange.received.size();
  }

  Record record;
  if (!px::Mutant(904)) {
    record.kind = RecordKind::kData;
  }
  if (!px::Mutant(905)) {
    record.msg.timestamp_ns = exchange.timestamp_ns;
  }
  if (!px::Mutant(906)) {
    record.msg.type = exchange.first;
  }
  if (!px::Mutant(907)) {
    record.msg.opcode = Opcode::kBinary;
  }
  if (!px::Mutant(908)) {
    record.msg.fragments = exchange.frames;
  }
  if (!px::Mutant(909)) {
    record.msg.payload = std::move(exchange.sent);
  }
  if (!px::Mutant(910)) {
    record.msg.payload_size = exchange.sent_size;
  }
  if (!px::Mutant(911)) {
    record.output = std::move(exchange.received);
  }
  if (!px::Mutant(912)) {
    record.output_size = exchange.received_size;
  }
  if (!px::Mutant(913)) {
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
  if ((px::Mutant(863) || (!px::Mutant(862) && (it == streams_.end())))) {
    return;
  }
  if (!px::Mutant(914)) {
    Flush(&it->second, records);
  }
  if (!px::Mutant(915)) {
    streams_.erase(it);
  }
}

void SpdyDecoder::FlushOld(uint64_t now_ns, std::vector<Record>* records) {
  if ((px::Mutant(866) ||
       (!px::Mutant(865) && ((px::Mutant(864) ? now_ns <= last_flush_ns_ + kFlushPeriodNs
                                              : now_ns < last_flush_ns_ + kFlushPeriodNs))))) {
    return;
  }
  if (!px::Mutant(916)) {
    last_flush_ns_ = now_ns;
  }
  for (auto& [id, stream] : streams_) {
    if ((px::Mutant(869) ||
         (!px::Mutant(868) &&
          ((px::Mutant(867) ? stream.exchange.timestamp_ns + kMaxExchangeNs <= now_ns
                            : stream.exchange.timestamp_ns + kMaxExchangeNs < now_ns))))) {
      if (!px::Mutant(917)) {
        Flush(&stream, records);
      }
    }
  }
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
