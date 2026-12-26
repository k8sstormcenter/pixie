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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/pipeline.h"

#include <memory>
#include <utility>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/stitcher.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

namespace {

// How many times the tracer makes records of a closed connection before it gives out the ones
// that it holds back.
constexpr int kIterationsAfterClose = 3;

void Append(std::vector<Record> more, std::vector<Record>* records) {
  for (Record& record : more) {
    records->push_back(std::move(record));
  }
}

}  // namespace

Pipeline::Pipeline(const Connection& conn) {
  request_stream_.set_protocol(kProtocolWebSocket);
  response_stream_.set_protocol(kProtocolWebSocket);
  state_.global.path = conn.path;
  state_.global.subprotocol = conn.subprotocol;
  state_.global.extensions = conn.extensions;
}

void Pipeline::Add(const Chunk& chunk) {
  auto event = std::make_unique<SocketDataEvent>();
  event->attr.timestamp_ns = chunk.timestamp_ns;
  event->attr.protocol = kProtocolWebSocket;
  event->attr.pos = chunk.pos;
  event->attr.msg_size = chunk.bytes.size();
  event->attr.msg_buf_size = chunk.bytes.size();
  // The stream copies the bytes.
  event->msg = chunk.bytes;
  event->filler = chunk.filler;

  DataStream& stream = chunk.type == message_type_t::kRequest ? request_stream_ : response_stream_;
  stream.AddData(std::move(event));
}

std::vector<Record> Pipeline::Process() {
  request_stream_.ProcessBytesToFrames<stream_id_t, Frame>(message_type_t::kRequest, &state_);
  response_stream_.ProcessBytesToFrames<stream_id_t, Frame>(message_type_t::kResponse, &state_);

  RecordsWithErrorCount<Record> result =
      StitchFrames<Record>(&request_stream_.Frames<stream_id_t, Frame>()[0],
                           &response_stream_.Frames<stream_id_t, Frame>()[0], &state_);
  error_count_ += result.error_count;
  return std::move(result.records);
}

std::vector<Record> Pipeline::Close() {
  state_.global.conn_closed = true;
  request_stream_.set_conn_closed();
  response_stream_.set_conn_closed();

  std::vector<Record> records;
  for (int i = 0; i < kIterationsAfterClose; ++i) {
    Append(Process(), &records);
  }
  return records;
}

std::vector<Record> Pipeline::Run(const std::vector<Chunk>& chunks, Processing processing) {
  std::vector<Record> records;
  for (const Chunk& chunk : chunks) {
    Add(chunk);
    if (processing == Processing::kAfterEachEvent) {
      Append(Process(), &records);
    }
  }
  Append(Process(), &records);
  Append(Close(), &records);
  return records;
}

std::vector<Record> Pipeline::RunAtRandom(const std::vector<Chunk>& chunks, uint64_t times,
                                          Rng* rng) {
  std::vector<Record> records;
  for (const Chunk& chunk : chunks) {
    Add(chunk);
    if (rng->OneIn(times)) {
      Append(Process(), &records);
    }
  }
  Append(Process(), &records);
  Append(Close(), &records);
  return records;
}

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
