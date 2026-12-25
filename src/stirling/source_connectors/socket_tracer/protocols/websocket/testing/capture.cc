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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"

#include <algorithm>
#include <utility>

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

enum class Loss { kDropped, kBlanked };

// A part of an event, as an event.
Chunk Piece(const Chunk& chunk, size_t offset, size_t size) {
  Chunk piece;
  piece.type = chunk.type;
  piece.timestamp_ns = chunk.timestamp_ns;
  piece.pos = chunk.pos + offset;
  piece.bytes = chunk.bytes.substr(offset, size);
  piece.filler = chunk.filler;
  return piece;
}

// The events with the bytes of one side from one position up to another one lost.
std::vector<Chunk> Lose(const std::vector<Chunk>& chunks, message_type_t type, size_t begin,
                        size_t end, Loss loss) {
  std::vector<Chunk> out;
  for (const Chunk& chunk : chunks) {
    const size_t chunk_end = chunk.pos + chunk.bytes.size();
    if (chunk.type != type || chunk_end <= begin || end <= chunk.pos) {
      out.push_back(chunk);
      continue;
    }
    const size_t lost_begin = std::max(begin, chunk.pos);
    const size_t lost_end = std::min(end, chunk_end);
    if (chunk.pos < lost_begin) {
      out.push_back(Piece(chunk, 0, lost_begin - chunk.pos));
    }
    if (loss == Loss::kBlanked) {
      Chunk filler = Piece(chunk, lost_begin - chunk.pos, lost_end - lost_begin);
      filler.bytes.assign(filler.bytes.size(), '\0');
      filler.filler = true;
      out.push_back(std::move(filler));
    }
    if (lost_end < chunk_end) {
      out.push_back(Piece(chunk, lost_end - chunk.pos, chunk_end - lost_end));
    }
  }
  return out;
}

}  // namespace

std::vector<Chunk> WholeWrites(const std::vector<Sent>& sent) {
  std::vector<Chunk> chunks;
  size_t request_pos = 0;
  size_t response_pos = 0;
  for (const Sent& message : sent) {
    size_t* pos = message.type == message_type_t::kRequest ? &request_pos : &response_pos;
    Chunk chunk;
    chunk.type = message.type;
    chunk.timestamp_ns = message.timestamp_ns;
    chunk.pos = *pos;
    chunk.bytes = message.wire;
    *pos += message.wire.size();
    if (!chunk.bytes.empty()) {
      chunks.push_back(std::move(chunk));
    }
  }
  return chunks;
}

std::vector<Chunk> CapturedWrites(const std::vector<Sent>& sent, const CaptureLimits& limits) {
  std::vector<Chunk> chunks;
  for (const Chunk& write : WholeWrites(sent)) {
    size_t offset = 0;
    for (size_t i = 0; i < limits.chunk_limit && offset < write.bytes.size(); ++i) {
      const size_t left = write.bytes.size() - offset;
      const size_t held = std::min(left, limits.max_event_size);
      chunks.push_back(Piece(write, offset, held));
      offset += held;
      // The last event of a write stands for all the bytes that are left.
      if (i == limits.chunk_limit - 1 && held < left) {
        Chunk filler = Piece(write, offset, std::min(left - held, limits.max_filler_size));
        filler.bytes.assign(filler.bytes.size(), '\0');
        filler.filler = true;
        chunks.push_back(std::move(filler));
      }
    }
  }
  return chunks;
}

size_t StreamSize(const std::vector<Chunk>& chunks, message_type_t type) {
  size_t size = 0;
  for (const Chunk& chunk : chunks) {
    if (chunk.type == type) {
      size = std::max(size, chunk.pos + chunk.bytes.size());
    }
  }
  return size;
}

std::vector<Chunk> CutAt(const std::vector<Chunk>& chunks, message_type_t type,
                         const std::vector<size_t>& positions) {
  std::vector<size_t> sorted = positions;
  std::sort(sorted.begin(), sorted.end());

  std::vector<Chunk> out;
  for (const Chunk& chunk : chunks) {
    if (chunk.type != type) {
      out.push_back(chunk);
      continue;
    }
    const size_t chunk_end = chunk.pos + chunk.bytes.size();
    size_t begin = chunk.pos;
    for (const size_t pos : sorted) {
      if (pos <= begin || pos >= chunk_end) {
        continue;
      }
      out.push_back(Piece(chunk, begin - chunk.pos, pos - begin));
      begin = pos;
    }
    out.push_back(Piece(chunk, begin - chunk.pos, chunk_end - begin));
  }
  return out;
}

std::vector<Chunk> CutEvery(const std::vector<Chunk>& chunks, size_t size) {
  std::vector<Chunk> out;
  for (const Chunk& chunk : chunks) {
    for (size_t offset = 0; offset < chunk.bytes.size(); offset += size) {
      out.push_back(Piece(chunk, offset, size));
    }
  }
  return out;
}

std::vector<Chunk> CutAtRandom(const std::vector<Chunk>& chunks, size_t max_size, Rng* rng) {
  std::vector<Chunk> out;
  for (const Chunk& chunk : chunks) {
    size_t offset = 0;
    while (offset < chunk.bytes.size()) {
      const size_t size = rng->Between(1, max_size);
      out.push_back(Piece(chunk, offset, size));
      offset += size;
    }
  }
  return out;
}

std::vector<Chunk> Join(const std::vector<Chunk>& chunks, size_t max_size) {
  std::vector<Chunk> out;
  for (const Chunk& chunk : chunks) {
    if (!out.empty()) {
      Chunk& last = out.back();
      if (last.type == chunk.type && last.filler == chunk.filler &&
          last.pos + last.bytes.size() == chunk.pos &&
          last.bytes.size() + chunk.bytes.size() <= max_size) {
        last.bytes.append(chunk.bytes);
        continue;
      }
    }
    out.push_back(chunk);
  }
  return out;
}

std::vector<Chunk> Drop(const std::vector<Chunk>& chunks, message_type_t type, size_t begin,
                        size_t end) {
  return Lose(chunks, type, begin, end, Loss::kDropped);
}

std::vector<Chunk> Blank(const std::vector<Chunk>& chunks, message_type_t type, size_t begin,
                         size_t end) {
  return Lose(chunks, type, begin, end, Loss::kBlanked);
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
