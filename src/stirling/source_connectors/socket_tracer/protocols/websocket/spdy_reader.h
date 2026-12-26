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

#include <functional>
#include <map>
#include <string>
#include <string_view>

#include "src/common/zlib/stream_inflater.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/inflation_allowance.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

// What a SpdyReader finds in the bytes of a connection.
struct SpdyEvent {
  enum class Type {
    // A stream was opened (SYN_STREAM).
    kOpen,
    // A part of a data frame of a stream, or the word that a side sends no more on a stream.
    kData,
    // A stream was ended by one side for both (RST_STREAM).
    kReset,
  };

  Type type = Type::kData;
  uint32_t stream_id = 0;
  // Whether the sender sends no more on the stream (FLAG_FIN).
  bool fin = false;

  // For kOpen: whether the receiver sends nothing on the stream (FLAG_UNIDIRECTIONAL), and the
  // headers of the stream, if they could be read.
  bool unidirectional = false;
  bool has_headers = false;
  std::map<std::string, std::string> headers;

  // For kData: whether a data frame begins with this part, the bytes of the part, and the number
  // of bytes of the frame that follow them and were lost.
  bool first = false;
  std::string_view data;
  size_t lost = 0;
};

// Reads the frames of one direction of a SPDY/3.1 connection ("SPDY Protocol - Draft 3.1",
// https://www.chromium.org/spdy/spdy-protocol/spdy-protocol-draft3-1/), from the pieces in which
// the bytes of the direction arrive. The payload of a data frame is passed on as it arrives, so
// that the reader holds no more than the header of a frame, or a control frame of a limited size.
class SpdyReader {
 public:
  using Callback = std::function<void(const SpdyEvent&)>;

  SpdyReader();

  // Takes the bytes that follow the ones that were taken before.
  void Read(std::string_view bytes, const Callback& callback);

  // Takes note that the given number of bytes were lost after the ones that were taken before.
  // The reader goes on behind them if they were all part of the frame that it is in.
  void Lose(size_t size, const Callback& callback);

  // Takes note that bytes were lost, and that their number is not known. The reader goes on with
  // the next bytes that begin with a control frame.
  void LoseTrack();

  // Whether the reader knows where the next frame begins.
  bool synced() const { return synced_; }

  // How many times the reader lost track of frames that it was following.
  size_t losses() const { return losses_; }

 private:
  void StartFrame(const Callback& callback);
  // Takes bytes of the frame that the reader is in, and bytes of it that were lost after them.
  void TakeBody(std::string_view piece, size_t lost, const Callback& callback);
  void EmitData(std::string_view piece, size_t lost, const Callback& callback);
  void FinishControlFrame(const Callback& callback);
  // Inflates the headers of a control frame. They are inflated even if nobody reads them, because
  // all the headers of a direction are one zlib stream (section 2.6.10.1).
  bool ReadHeaders(std::string_view block, std::map<std::string, std::string>* headers);

  bool synced_ = true;
  // Whether the next frame is the first one after lost bytes.
  bool after_loss_ = false;
  size_t losses_ = 0;
  // The bytes of the header of the next frame that arrived.
  std::string header_;

  // The frame that the reader is in: how many of its bytes are still to come (none while its header
  // is read), and what its header said.
  size_t left_ = 0;
  bool control_ = false;
  uint16_t type_ = 0;
  uint8_t flags_ = 0;
  uint32_t stream_id_ = 0;
  // Whether no part of the data frame was passed on yet.
  bool first_ = false;
  // What arrived of the control frame, unless the frame is too long, or bytes of it were lost.
  bool body_kept_ = false;
  std::string body_;

  // The zlib stream of the headers, and whether all of it was taken so far.
  zlib::StreamInflater inflater_;
  InflationAllowance allowance_;
  bool headers_ok_ = true;
};

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
