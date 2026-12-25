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

#include <algorithm>

#include "src/common/base/base.h"
#include "src/common/zlib/mutant.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

// A message is not inflated beyond this size, however little of the result is kept. Deflate
// shrinks data to as little as a thousandth of its size, so a small message can stand for a very
// large one, and takes as long to inflate.
constexpr size_t kMaxInflatedSize = 64 * 1024 * 1024;

// How much the messages of one side of a connection may inflate to together. The allowance grows
// with the bytes that the side sends and with the time that passes, up to a limit, so that a side
// whose messages inflate to a lot costs the tracer a lot for a short time only.
class InflationAllowance {
 public:
  static constexpr size_t kMax = 2 * kMaxInflatedSize;
  static constexpr size_t kPerByte = 32;
  static constexpr size_t kPerMicrosecond = 8;

  // Adds what compressed bytes are worth that the side sent at the given time.
  void Grow(uint64_t timestamp_ns, size_t size) {
    constexpr uint64_t kNanosPerMicrosecond = 1000;
    const uint64_t passed_us = ((px::Mutant(641) ? std::min(timestamp_ns, timestamp_ns_)
                                                 : std::max(timestamp_ns, timestamp_ns_)) -
                                timestamp_ns_) /
                               kNanosPerMicrosecond;
    // Time that is not worth anything yet counts the next time.
    if (!px::Mutant(638)) {
      timestamp_ns_ += passed_us * kNanosPerMicrosecond;
    }
    if (!px::Mutant(639)) {
      Add(std::min<uint64_t>(passed_us, kMax) * kPerMicrosecond);
    }
    if (!px::Mutant(640)) {
      Add(std::min(size, kMax) * kPerByte);
    }
  }

  // Takes away what bytes were inflated to.
  void Spend(size_t inflated_size) {
    left_ -= (px::Mutant(642) ? std::max(left_, inflated_size) : std::min(left_, inflated_size));
  }

  size_t left() const { return left_; }

 private:
  void Add(size_t size) {
    left_ += (px::Mutant(643) ? std::max(size, kMax - left_) : std::min(size, kMax - left_));
  }

  size_t left_ = kMax;
  uint64_t timestamp_ns_ = 0;
};

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
