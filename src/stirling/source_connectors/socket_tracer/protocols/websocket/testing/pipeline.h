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

#include <vector>

#include "src/common/base/base.h"
#include "src/stirling/source_connectors/socket_tracer/data_stream.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// The part of the tracer that turns the data events of a WebSocket connection into records: the
// stream buffers of the two sides, the parser of frames, and what makes records of the frames.
class Pipeline : public NotCopyMoveable {
 public:
  // When the tracer turns the bytes that it has into records.
  enum class Processing {
    kAtTheEnd,
    kAfterEachEvent,
  };

  explicit Pipeline(const Connection& conn);

  // Gives the tracer an event.
  void Add(const Chunk& chunk);

  // Has the tracer turn the bytes that it has into records, as it does once in an iteration.
  std::vector<Record> Process();

  // Tells the tracer that the connection was closed, and has it give out the records that it
  // holds back.
  std::vector<Record> Close();

  // Gives the tracer the events, closes the connection, and returns all the records.
  std::vector<Record> Run(const std::vector<Chunk>& chunks,
                          Processing processing = Processing::kAtTheEnd);

  // The same, with the tracer making records after an event once in the given number of times.
  std::vector<Record> RunAtRandom(const std::vector<Chunk>& chunks, uint64_t times, Rng* rng);

  const StateWrapper& state() const { return state_; }
  StateWrapper* mutable_state() { return &state_; }

  // How many errors the tracer counted.
  int error_count() const { return error_count_; }

  // How many times the parser found bytes that are not a frame.
  int invalid_frames() const {
    return request_stream_.stat_invalid_frames() + response_stream_.stat_invalid_frames();
  }

 private:
  DataStream request_stream_;
  DataStream response_stream_;
  StateWrapper state_;
  int error_count_ = 0;
};

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
