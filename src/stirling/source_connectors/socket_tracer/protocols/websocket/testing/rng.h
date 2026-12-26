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
#include <string_view>
#include <vector>

#include "src/common/base/base.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

// A source of numbers that gives the same numbers for the same seed wherever it runs, so that a
// case that fails can be run again from its seed.
class Rng {
 public:
  explicit Rng(uint64_t seed) : state_(seed) {}

  // SplitMix64.
  uint64_t Next() {
    uint64_t z = (state_ += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }

  // A number from zero up to the bound, which is not one of them.
  uint64_t Below(uint64_t bound) { return Next() % bound; }

  // A number from the first to the last of the given ones.
  uint64_t Between(uint64_t first, uint64_t last) { return first + Below(last - first + 1); }

  // True once in the given number of times.
  bool OneIn(uint64_t times) { return Below(times) == 0; }

  // Bytes that do not deflate.
  std::string Bytes(size_t size) {
    std::string bytes(size, '\0');
    for (char& byte : bytes) {
      byte = static_cast<char>(Next() & 0xff);
    }
    return bytes;
  }

  // Text that deflates well: words of a small vocabulary.
  std::string Text(size_t size) {
    static constexpr std::string_view kWords[] = {"pod",    "node",   "status", "running", "error",
                                                  "watch",  "event",  "kind",   "name",    "value",
                                                  "stream", "result", "method", "params",  "data"};
    std::string text;
    text.reserve(size + 8);
    while (text.size() < size) {
      text.append(kWords[Below(std::size(kWords))]);
      text.push_back(' ');
    }
    text.resize(size);
    return text;
  }

  template <typename T>
  const T& Pick(const std::vector<T>& items) {
    return items[Below(items.size())];
  }

 private:
  uint64_t state_;
};

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
