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

#include "src/stirling/source_connectors/perf_profiler/perf_profile_connector.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include <absl/container/flat_hash_set.h>
#include <absl/functional/bind_front.h>

#include "src/common/testing/testing.h"

namespace px {
namespace stirling {

namespace {

class SyntheticSymbolizer : public Symbolizer {
 public:
  SyntheticSymbolizer(std::chrono::milliseconds create_delay,
                      std::chrono::milliseconds lookup_delay, bool create_in_get_fn)
      : create_delay_(create_delay),
        lookup_delay_(lookup_delay),
        create_in_get_fn_(create_in_get_fn) {}

  profiler::SymbolizerFn GetSymbolizerFn(const struct upid_t& upid) override {
    if (create_in_get_fn_) {
      MaybeCreate(upid);
    }
    return absl::bind_front(&SyntheticSymbolizer::Lookup, this, upid);
  }

  void IterationPreTick() override {}
  void ResetSweepStats() override { sweep_stats_ = {}; }
  SymbolizerSweepStats GetSweepStats() const override { return sweep_stats_; }
  void DeleteUPID(const struct upid_t& upid) override { created_upids_.erase(upid); }
  bool Uncacheable(const struct upid_t& /*upid*/) override { return false; }

 private:
  void MaybeCreate(const struct upid_t& upid) {
    const auto [_, inserted] = created_upids_.insert(upid);
    if (inserted) {
      ++sweep_stats_.symbolizers_created;
      const auto start = std::chrono::steady_clock::now();
      if (create_delay_ > std::chrono::milliseconds::zero()) {
        std::this_thread::sleep_for(create_delay_);
      }
      sweep_stats_.create_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - start)
                                    .count();
    }
  }

  std::string_view Lookup(const struct upid_t& upid, const uintptr_t addr) {
    if (!create_in_get_fn_) {
      MaybeCreate(upid);
    }
    const auto start = std::chrono::steady_clock::now();
    if (lookup_delay_ > std::chrono::milliseconds::zero()) {
      std::this_thread::sleep_for(lookup_delay_);
    }
    symbol_ = absl::Substitute("sym_$0_$1", upid.pid, addr);
    sweep_stats_.lookup_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - start)
                                  .count();
    return symbol_;
  }

  const std::chrono::milliseconds create_delay_;
  const std::chrono::milliseconds lookup_delay_;
  const bool create_in_get_fn_;
  absl::flat_hash_set<struct upid_t> created_upids_;
  SymbolizerSweepStats sweep_stats_;
  std::string symbol_;
};

}  // namespace

TEST(PerfProfileConnectorTest, DisabledFlagInitializesTransfersAndStopsCleanly) {
  gflags::FlagSaver flag_saver;
  FLAGS_stirling_enable_perf_profiler = false;

  auto connector = PerfProfileConnector::Create("perf_profiler_disabled_test");
  ASSERT_NE(connector, nullptr);

  DataTable data_table(/*id*/ 0, kStackTraceTable);
  connector->set_data_tables({&data_table});

  ASSERT_OK(connector->Init());
  EXPECT_GT(connector->sampling_freq_mgr().period(), std::chrono::milliseconds{0});
  EXPECT_GT(connector->push_freq_mgr().period(), std::chrono::milliseconds{0});

  SystemWideStandaloneContext ctx;
  EXPECT_NO_THROW(connector->TransferData(&ctx));

  EXPECT_TRUE(data_table.ConsumeRecords().empty());
  EXPECT_OK(connector->Stop());
}

TEST(PerfProfileConnectorTest, CachingSymbolizerSweepStatsExcludesCreateTimeFromLookupTime) {
  auto inner = std::make_unique<SyntheticSymbolizer>(
      /*create_delay*/ std::chrono::milliseconds{25},
      /*lookup_delay*/ std::chrono::milliseconds{2},
      /*create_in_get_fn*/ false);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<Symbolizer> cached_uptr,
                       CachingSymbolizer::Create(std::move(inner)));
  auto* cached = static_cast<CachingSymbolizer*>(cached_uptr.get());

  const struct upid_t upid_a = {.pid = 1001, .start_time_ticks = 10};
  const struct upid_t upid_b = {.pid = 1002, .start_time_ticks = 20};

  cached->ResetSweepStats();
  auto fn_a = cached->GetSymbolizerFn(upid_a);
  EXPECT_EQ(fn_a(0x10), "sym_1001_16");
  EXPECT_EQ(fn_a(0x20), "sym_1001_32");
  EXPECT_EQ(fn_a(0x10), "sym_1001_16");  // cache hit

  auto fn_b = cached->GetSymbolizerFn(upid_b);
  EXPECT_EQ(fn_b(0x30), "sym_1002_48");

  const Symbolizer::SymbolizerSweepStats stats = cached->GetSweepStats();
  EXPECT_EQ(stats.symbolizers_created, 2U);
  EXPECT_GE(stats.create_ns, 45'000'000ULL);
  EXPECT_GT(stats.lookup_ns, 0ULL);
  // Lookup time (3 misses * ~2ms + 1 cache hit) must exclude the ~50ms symbolizer creation time.
  EXPECT_LT(stats.lookup_ns, 35'000'000ULL);

  // ResetSweepStats clears sweep counters without evicting cached symbols.
  cached->ResetSweepStats();
  EXPECT_EQ(cached->GetNumberOfSymbolsCached(), 3U);
  const Symbolizer::SymbolizerSweepStats reset_stats = cached->GetSweepStats();
  EXPECT_EQ(reset_stats.symbolizers_created, 0U);
  EXPECT_EQ(reset_stats.create_ns, 0ULL);
  EXPECT_EQ(reset_stats.lookup_ns, 0ULL);

  auto fn_a2 = cached->GetSymbolizerFn(upid_a);
  EXPECT_EQ(fn_a2(0x10), "sym_1001_16");
  const Symbolizer::SymbolizerSweepStats hit_stats = cached->GetSweepStats();
  EXPECT_EQ(hit_stats.symbolizers_created, 0U);
  EXPECT_EQ(hit_stats.create_ns, 0ULL);
  EXPECT_GT(hit_stats.lookup_ns, 0ULL);
}

TEST(PerfProfileConnectorTest, AggregateStackTracesRecordsSweepStats) {
  gflags::FlagSaver flag_saver;
  FLAGS_stirling_profiler_release_user_symcaches_after_iter = false;

  auto connector = PerfProfileConnector::Create("perf_profiler_sweep_stats_test");
  ASSERT_NE(connector, nullptr);

  auto u_inner = std::make_unique<SyntheticSymbolizer>(
      /*create_delay*/ std::chrono::milliseconds{15},
      /*lookup_delay*/ std::chrono::milliseconds{0},
      /*create_in_get_fn*/ true);
  ASSERT_OK_AND_ASSIGN(connector->u_symbolizer_, CachingSymbolizer::Create(std::move(u_inner)));
  connector->k_symbolizer_ = std::make_unique<SyntheticSymbolizer>(
      /*create_delay*/ std::chrono::milliseconds{0},
      /*lookup_delay*/ std::chrono::milliseconds{0},
      /*create_in_get_fn*/ false);

  const md::UPID md_upid_1(/*asid*/ 0, /*pid*/ 2001, /*start_ts*/ 100);
  const md::UPID md_upid_2(/*asid*/ 0, /*pid*/ 2002, /*start_ts*/ 200);
  StandaloneContext ctx({md_upid_1, md_upid_2});
  connector->u_symbolizer_->ResetSweepStats();
  static_cast<CachingSymbolizer*>(connector->u_symbolizer_.get())
      ->SetUPIDLivenessFn([](const struct upid_t&) { return true; });

  // Use negative stack IDs (-EEXIST / -EFAULT) so Stringifier exercises u_symbolizer_ without
  // needing a live BPF stack table.
  connector->raw_histo_data_ = {
      {.upid = {.pid = 2001, .start_time_ticks = 100},
       .user_stack_id = -EEXIST,
       .kernel_stack_id = -EFAULT},
      {.upid = {.pid = 2001, .start_time_ticks = 100},
       .user_stack_id = -EEXIST,
       .kernel_stack_id = -EFAULT},
      {.upid = {.pid = 2002, .start_time_ticks = 200},
       .user_stack_id = -EEXIST,
       .kernel_stack_id = -EFAULT},
      // Out-of-context UPID should not be counted in upids_looked_up or symbolizers_created.
      {.upid = {.pid = 9999, .start_time_ticks = 999},
       .user_stack_id = -EEXIST,
       .kernel_stack_id = -EFAULT},
  };

  const auto histo = connector->AggregateStackTraces(&ctx, /*stack_traces*/ nullptr);
  EXPECT_EQ(histo.size(), 3U);
  EXPECT_EQ(connector->last_raw_keys_count_, 4U);
  EXPECT_EQ(connector->last_symbolic_histo_count_, 3U);
  EXPECT_EQ(connector->last_upids_looked_up_, 2U);
  EXPECT_EQ(connector->last_symbolizers_created_, 2U);
  EXPECT_GE(connector->last_symbolizer_create_ms_, 25U);
  EXPECT_EQ(connector->last_symbol_lookup_ms_, 0U);

  // Second sweep with the same two UPIDs reuses existing symbolizers (symbolizers_created == 0).
  connector->raw_histo_data_ = {
      {.upid = {.pid = 2001, .start_time_ticks = 100},
       .user_stack_id = -EEXIST,
       .kernel_stack_id = -EFAULT},
      {.upid = {.pid = 2002, .start_time_ticks = 200},
       .user_stack_id = -EEXIST,
       .kernel_stack_id = -EFAULT},
  };
  PX_UNUSED(connector->AggregateStackTraces(&ctx, /*stack_traces*/ nullptr));
  EXPECT_EQ(connector->last_upids_looked_up_, 2U);
  EXPECT_EQ(connector->last_symbolizers_created_, 0U);
  EXPECT_EQ(connector->last_symbolizer_create_ms_, 0U);
}

}  // namespace stirling
}  // namespace px
