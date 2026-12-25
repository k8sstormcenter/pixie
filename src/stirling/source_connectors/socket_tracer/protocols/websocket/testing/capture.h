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
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Turns what the two sides of a connection wrote into the data events that the tracer gets, and
// takes bytes away from them the ways in which a tracer loses bytes.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// One data event.
struct Chunk {
  // The side that wrote the bytes.
  message_type_t type = message_type_t::kRequest;
  uint64_t timestamp_ns = 0;
  // Where the bytes are in the stream of their side.
  size_t pos = 0;
  std::string bytes;
  // Whether the bytes are zeros in the place of bytes that were not captured (see
  // SocketDataEvent::ExtractFillerEvent()).
  bool filler = false;
};

// How much of a write the tracer captures.
struct CaptureLimits {
  // MAX_MSG_SIZE of the BPF program: the bytes of one event.
  size_t max_event_size = 30720;
  // CHUNK_LIMIT of the BPF program: the events of one write. The last one stands for all the
  // bytes that are left, of which it holds the first ones (perf_submit_wrapper()).
  size_t chunk_limit = 4;
  // The bytes that stand in for the ones that the last event does not hold
  // (SocketDataEvent::ExtractFillerEvent()). The rest is missing from the stream.
  size_t max_filler_size = 1024 * 1024;
};

// The events of the given messages, each of which is one write, with all of their bytes: one
// event for a write.
std::vector<Chunk> WholeWrites(const std::vector<Sent>& sent);

// The events of the given messages, each of which is one write, as the tracer captures them.
std::vector<Chunk> CapturedWrites(const std::vector<Sent>& sent, const CaptureLimits& limits = {});

// The number of bytes that a side wrote up to the end of the last of its events.
size_t StreamSize(const std::vector<Chunk>& chunks, message_type_t type);

// The events with those of one side cut at the given positions of its stream.
std::vector<Chunk> CutAt(const std::vector<Chunk>& chunks, message_type_t type,
                         const std::vector<size_t>& positions);

// The events in pieces of at most the given size.
std::vector<Chunk> CutEvery(const std::vector<Chunk>& chunks, size_t size);

// The events in pieces of sizes from 1 to the given one.
std::vector<Chunk> CutAtRandom(const std::vector<Chunk>& chunks, size_t max_size, Rng* rng);

// The events with consecutive events of the same side joined, as long as their bytes follow one
// another and the result does not get longer than the given size.
std::vector<Chunk> Join(const std::vector<Chunk>& chunks, size_t max_size);

// The events without the bytes of one side from one position of its stream up to another one:
// the events that held them were lost.
std::vector<Chunk> Drop(const std::vector<Chunk>& chunks, message_type_t type, size_t begin,
                        size_t end);

// The events with zeros in the place of the bytes of one side from one position of its stream up
// to another one: the bytes were not captured.
std::vector<Chunk> Blank(const std::vector<Chunk>& chunks, message_type_t type, size_t begin,
                         size_t end);

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
