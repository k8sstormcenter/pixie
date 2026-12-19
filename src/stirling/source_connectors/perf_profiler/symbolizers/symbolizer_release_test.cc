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

#include <gtest/gtest.h>

#include <memory>

#include <absl/strings/str_format.h>

#include "src/common/perf/tcmalloc.h"
#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/perf_profiler/symbolizers/bcc_symbolizer.h"
#include "src/stirling/source_connectors/perf_profiler/symbolizers/caching_symbolizer.h"

namespace px {
namespace stirling {

TEST(SymbolizerReleaseTest, M2_SymbolizerCaches_ReleasesMapsAndHeapWithAndWithoutExitSignal) {
  constexpr size_t kNumUPIDs = 512;
  constexpr size_t kHeapToleranceBytes = 256 * 1024;

  ASSERT_OK_AND_ASSIGN(std::unique_ptr<Symbolizer> inner_uptr, BCCSymbolizer::Create());
  auto* raw_bcc_symbolizer = static_cast<BCCSymbolizer*>(inner_uptr.get());
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<Symbolizer> symbolizer_uptr,
                       CachingSymbolizer::Create(std::move(inner_uptr)));
  CachingSymbolizer& caching_sym = *static_cast<CachingSymbolizer*>(symbolizer_uptr.get());

  const size_t baseline_bcc_buckets = raw_bcc_symbolizer->sym_caches_bucket_count();
  EXPECT_LE(baseline_bcc_buckets, 1U);

  px::ReleaseFreeMemory();
  size_t baseline_inuse = 0;
  const bool has_tcmalloc = px::GetTcmallocInUseBytes(&baseline_inuse);

  caching_sym.SetUPIDLivenessFn([](const struct upid_t&) { return true; });
  for (size_t i = 0; i < kNumUPIDs; ++i) {
    const struct upid_t upid = {.pid = static_cast<uint32_t>(200000 + i),
                                .start_time_ticks = 1000 + i};
    auto sym_fn = caching_sym.GetSymbolizerFn(upid);
    EXPECT_EQ(sym_fn(0x12345678ULL + i), absl::StrFormat("0x%016llx", 0x12345678ULL + i));
  }
  ASSERT_EQ(kNumUPIDs, caching_sym.num_upid_caches());
  ASSERT_EQ(kNumUPIDs, raw_bcc_symbolizer->num_sym_caches());
  EXPECT_GT(raw_bcc_symbolizer->sym_caches_bucket_count(), 256U);

  for (size_t i = 0; i < kNumUPIDs; ++i) {
    const struct upid_t upid = {.pid = static_cast<uint32_t>(200000 + i),
                                .start_time_ticks = 1000 + i};
    caching_sym.DeleteUPID(upid);
  }
  caching_sym.IterationPostTick();
  px::ReleaseFreeMemory();

  EXPECT_EQ(0U, raw_bcc_symbolizer->num_sym_caches());
  EXPECT_EQ(baseline_bcc_buckets, raw_bcc_symbolizer->sym_caches_bucket_count());
  EXPECT_EQ(0U, caching_sym.num_upid_caches());
  EXPECT_EQ(0U, caching_sym.upid_cache_bucket_count());
  if (has_tcmalloc) {
    size_t after_exit_inuse = 0;
    ASSERT_TRUE(px::GetTcmallocInUseBytes(&after_exit_inuse));
    EXPECT_LE(after_exit_inuse, baseline_inuse + kHeapToleranceBytes);
  }

  for (size_t i = 0; i < kNumUPIDs; ++i) {
    const struct upid_t upid = {.pid = static_cast<uint32_t>(300000 + i),
                                .start_time_ticks = 5000 + i};
    auto sym_fn = caching_sym.GetSymbolizerFn(upid);
    EXPECT_EQ(sym_fn(0x87654321ULL + i), absl::StrFormat("0x%016llx", 0x87654321ULL + i));
  }
  ASSERT_EQ(kNumUPIDs, caching_sym.num_upid_caches());
  ASSERT_EQ(kNumUPIDs, raw_bcc_symbolizer->num_sym_caches());

  caching_sym.SetUPIDLivenessFn([](const struct upid_t&) { return false; });
  caching_sym.IterationPostTick();
  px::ReleaseFreeMemory();

  EXPECT_EQ(0U, raw_bcc_symbolizer->num_sym_caches());
  EXPECT_EQ(baseline_bcc_buckets, raw_bcc_symbolizer->sym_caches_bucket_count());
  EXPECT_EQ(0U, caching_sym.num_upid_caches());
  EXPECT_EQ(0U, caching_sym.upid_cache_bucket_count());
  if (has_tcmalloc) {
    size_t after_withheld_inuse = 0;
    ASSERT_TRUE(px::GetTcmallocInUseBytes(&after_withheld_inuse));
    EXPECT_LE(after_withheld_inuse, baseline_inuse + kHeapToleranceBytes);
  }
}

}  // namespace stirling
}  // namespace px
