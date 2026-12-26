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

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/inflation_allowance.h"

#include <algorithm>
#include <limits>
#include <random>

#include <absl/numeric/int128.h>

#include "src/common/testing/testing.h"

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {

namespace {

constexpr size_t kMax = InflationAllowance::kMax;
constexpr uint64_t kSecond = 1000ULL * 1000 * 1000;

}  // namespace

TEST(InflationAllowanceTest, StartsFull) {
  InflationAllowance allowance;
  EXPECT_EQ(allowance.left(), kMax);
  allowance.Grow(kSecond, 1000);
  EXPECT_EQ(allowance.left(), kMax);
}

TEST(InflationAllowanceTest, NoMoreIsSpentThanThereIs) {
  InflationAllowance allowance;
  allowance.Spend(1);
  EXPECT_EQ(allowance.left(), kMax - 1);
  allowance.Spend(kMax);
  EXPECT_EQ(allowance.left(), 0U);
  allowance.Spend(std::numeric_limits<size_t>::max());
  EXPECT_EQ(allowance.left(), 0U);
}

TEST(InflationAllowanceTest, GrowsWithTheBytes) {
  InflationAllowance allowance;
  allowance.Spend(kMax);
  allowance.Grow(0, 0);
  EXPECT_EQ(allowance.left(), 0U);
  allowance.Grow(0, 1);
  EXPECT_EQ(allowance.left(), 32U);
  allowance.Grow(0, 100);
  EXPECT_EQ(allowance.left(), 32U + 3200U);
  allowance.Grow(0, std::numeric_limits<size_t>::max());
  EXPECT_EQ(allowance.left(), kMax);
}

TEST(InflationAllowanceTest, GrowsWithTheTime) {
  InflationAllowance allowance;
  allowance.Grow(kSecond, 0);
  allowance.Spend(kMax);
  allowance.Grow(kSecond, 0);
  EXPECT_EQ(allowance.left(), 0U);
  allowance.Grow(2 * kSecond, 0);
  EXPECT_EQ(allowance.left(), 8U * 1000 * 1000);
  allowance.Grow(std::numeric_limits<uint64_t>::max(), 0);
  EXPECT_EQ(allowance.left(), kMax);
}

TEST(InflationAllowanceTest, TimeThatComesInSmallPiecesCounts) {
  InflationAllowance allowance;
  allowance.Grow(kSecond, 0);
  allowance.Spend(kMax);
  for (uint64_t ns = 0; ns <= 10000; ns += 100) {
    allowance.Grow(kSecond + ns, 0);
  }
  EXPECT_EQ(allowance.left(), 80U);
}

TEST(InflationAllowanceTest, TimeThatWasPassedBeforeIsWorthNothing) {
  InflationAllowance allowance;
  allowance.Grow(2 * kSecond, 0);
  allowance.Spend(kMax);
  allowance.Grow(kSecond, 0);
  allowance.Grow(2 * kSecond, 0);
  EXPECT_EQ(allowance.left(), 0U);
}

// Compares the allowance with one that is computed in numbers that cannot overflow, for bytes,
// times and sizes from none at all to the largest ones that there are.
TEST(InflationAllowanceTest, IsWhatTheRuleGives) {
  constexpr int kSeeds = 200;
  constexpr int kSteps = 500;
  using Number = absl::uint128;
  for (int seed = 0; seed < kSeeds; ++seed) {
    std::mt19937_64 rng(seed);
    // Numbers of any magnitude.
    const auto number = [&] { return rng() >> (rng() % 64); };
    InflationAllowance allowance;
    Number left = kMax;
    uint64_t worth_until_us = 0;
    uint64_t now_ns = 0;
    for (int step = 0; step < kSteps; ++step) {
      if (rng() % 2 == 0) {
        const size_t size = rng() % 4 == 0 ? number() : number() % kMax;
        allowance.Spend(size);
        left -= std::min<Number>(left, size);
      } else {
        const uint64_t passed_ns = rng() % 50 == 0 ? number() : number() % kSecond;
        // Now and then, an event is older than the one before it.
        now_ns = rng() % 10 == 0 ? now_ns - std::min(now_ns, passed_ns)
                                 : now_ns + std::min(~uint64_t{0} - now_ns, passed_ns);
        const size_t size = rng() % 20 == 0 ? number() : number() % 100000;
        allowance.Grow(now_ns, size);
        const uint64_t now_us = now_ns / 1000;
        if (now_us > worth_until_us) {
          left += static_cast<Number>(now_us - worth_until_us) * 8;
          worth_until_us = now_us;
        }
        left = std::min<Number>(left + static_cast<Number>(size) * 32, kMax);
      }
      ASSERT_EQ(allowance.left(), static_cast<size_t>(left)) << "seed " << seed << " step " << step;
    }
  }
}

}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
