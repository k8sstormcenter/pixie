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

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/scenarios.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Says what the tracer is expected to make of what was sent if it lost bytes of one side. Like
// expect.h, this looks at what was sent, and not at the state that the tracer keeps.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// The two ways in which the tracer loses bytes: bytes of a write that were not captured, in whose
// place there are zeros, and events that never arrive.
enum class Loss { kNotCaptured, kMissing };

// The events after such a loss of the bytes of a side from one position of its stream up to
// another one.
std::vector<Chunk> Lose(const std::vector<Chunk>& chunks, Loss loss, message_type_t type,
                        size_t begin, size_t end);

// A frame of a message, and where it is in the stream of its side.
struct PlacedFrame {
  // Which of the messages of the scenario the frame belongs to, and which of its frames it is.
  size_t message = 0;
  size_t index = 0;
  size_t begin = 0;
  size_t payload = 0;
  size_t end = 0;
};

std::vector<PlacedFrame> FramesOf(const Scenario& scenario, message_type_t type);

// Whether each write of the scenario is a message whose frames are known.
bool HasPlacedFrames(const Scenario& scenario);

// The record of a data message of which the tracer saw the given number of frames, and then learned
// that bytes were lost.
Record IncompleteRecord(const Sent& sent, const Connection& conn, const Limits& limits,
                        size_t frames_seen);

// The records that are expected if bytes of the payload of one frame were lost, from one
// position of the stream up to another one. The header of the frame says where the frame ends,
// so that the tracer finds the frames that follow, whichever way the bytes were lost.
std::vector<Record> ExpectedWithoutPayloadBytes(const Scenario& scenario, const Limits& limits,
                                                Loss loss, const std::vector<PlacedFrame>& frames,
                                                size_t index, size_t begin, size_t end);

// The records that are expected if the frames of a side from the given one to another given
// one were lost.
std::vector<Record> ExpectedWithoutFrames(const Scenario& scenario, const Limits& limits,
                                          message_type_t type,
                                          const std::vector<PlacedFrame>& frames, size_t first,
                                          size_t last);

// If a header was lost, nothing says where the next frame starts, and the tracer has to tell from
// the bytes that follow. It asks for this many headers, each where the frame before it ends. That
// the last frame ends where an event does counts like a header. One header is enough for bytes
// that start and end where events do.
constexpr int kHeadersThatShowFrames = 5;
// The frames between the first and the last one of a message do not count for that, and the tracer
// gives up on a place if this many headers do not show enough. A message of many small frames can
// be missing for that reason if it is among the first ones after the loss.
constexpr int kHeadersLookedAt = 32;

// Whether the bytes after a loss read as something else than what they are.
enum class Doubt {
  kNone,
  // They read as frames before the first one that was sent, and a frame that was sent is where
  // these end: the tracer finds the frames from there, and misses the ones before.
  kFramesAreMissed,
  // They read as frames that were not sent.
  kFramesAreMadeUp,
};

// Tells so for the bytes of a side that follow the given position of its stream, where a loss
// ended. The events are the ones that the tracer gets.
Doubt DoubtAfterLoss(const Scenario& scenario, message_type_t type,
                     const std::vector<Chunk>& events, size_t end_of_loss);

// Whether the records of the side that lost the given bytes are what is expected:
//  - each message before the loss and each message after it is shown as if nothing was lost,
//    except that a compressed message cannot be inflated if it can refer to lost ones;
//  - the message in which the frames are found again may be missing, as far as it is a short one;
//  - a message of which bytes were lost is missing, or is said to be incomplete, or is shown if
//    the tracer keeps none of the lost bytes;
//  - and nothing else is shown.
// Where the bytes leave a doubt, only what they do not leave in doubt is compared.
::testing::AssertionResult RecordsAfterLoss(const std::vector<Record>& records,
                                            const Scenario& scenario, const Limits& limits,
                                            Loss loss, message_type_t type, size_t begin,
                                            size_t end, Doubt doubt);

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
