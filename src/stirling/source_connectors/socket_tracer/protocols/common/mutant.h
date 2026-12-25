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

#include <sys/resource.h>
#include <unistd.h>

#include <cstdlib>
#include <sstream>
#include <string>

namespace px {

// The bug of a run: the entry of the list in MUTANTS that belongs to TEST_RUN_NUMBER, from run 2
// on. A bug can make a loop go on forever, so the time and the memory of the process are limited.
inline int ActiveMutant() {
  const char* run = std::getenv("TEST_RUN_NUMBER");
  const char* mutants = std::getenv("MUTANTS");
  if (run == nullptr || mutants == nullptr || std::atoi(run) < 2) {
    return 0;
  }
  std::istringstream list(mutants);
  std::string number;
  for (int i = std::atoi(run); i >= 2; --i) {
    if (!std::getline(list, number, ',')) {
      return 0;
    }
  }
  constexpr rlim_t kMaxBytes = 4ULL << 30;
  const struct rlimit limit = {kMaxBytes, kMaxBytes};
  setrlimit(RLIMIT_AS, &limit);
  alarm(170);
  return std::atoi(number.c_str());
}

inline bool Mutant(int n) {
  static const int kActive = ActiveMutant();
  return n == kActive;
}

}  // namespace px
