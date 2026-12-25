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

#include <memory>

#include "src/common/zlib/stream_inflater.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/inflation_allowance.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

// Inflates the binary messages of one side of a connection that an application compressed by
// itself: each message a gzip member or a zlib stream, or all messages one zlib stream that is
// flushed where a message ends.
class ContentInflater {
 public:
  // Replaces the payload of a message by what it inflates to, of which it keeps as much as the
  // limit allows. Returns false, and leaves the message as it is, if the message is not
  // compressed in one of these ways.
  bool Inflate(size_t payload_limit, Message* msg);

 private:
  std::unique_ptr<zlib::StreamInflater> gzip_;
  std::unique_ptr<zlib::StreamInflater> zlib_;
  InflationAllowance allowance_;
  // Whether the next message continues the zlib stream of the messages before it.
  bool in_zlib_stream_ = false;
};

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
