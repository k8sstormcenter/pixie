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

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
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
    const uint64_t lookup_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - start)
                                   .count();
    sweep_stats_.lookup_ns += lookup_ns;
    sweep_stats_.max_lookup_ns = std::max(sweep_stats_.max_lookup_ns, lookup_ns);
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
  EXPECT_GT(stats.max_lookup_ns, 0ULL);
  EXPECT_LE(stats.max_lookup_ns, stats.lookup_ns);
  // Lookup time (3 misses * ~2ms + 1 cache hit) must exclude the ~50ms symbolizer creation time.
  EXPECT_LT(stats.lookup_ns, 35'000'000ULL);
  EXPECT_LT(stats.max_lookup_ns, 20'000'000ULL);

  // ResetSweepStats clears sweep counters without evicting cached symbols.
  cached->ResetSweepStats();
  EXPECT_EQ(cached->GetNumberOfSymbolsCached(), 3U);
  const Symbolizer::SymbolizerSweepStats reset_stats = cached->GetSweepStats();
  EXPECT_EQ(reset_stats.symbolizers_created, 0U);
  EXPECT_EQ(reset_stats.create_ns, 0ULL);
  EXPECT_EQ(reset_stats.lookup_ns, 0ULL);
  EXPECT_EQ(reset_stats.max_lookup_ns, 0ULL);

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

namespace {

class FakeBCCStackTable final : public bpf_tools::WrappedBCCStackTable {
 public:
  void SetStack(int stack_id, std::vector<uintptr_t> addrs) {
    stacks_[stack_id] = std::move(addrs);
  }

  std::vector<uintptr_t> GetStackAddr(const int stack_id, const bool clear_stack_id) override {
    auto it = stacks_.find(stack_id);
    std::vector<uintptr_t> addrs = (it != stacks_.end()) ? it->second : std::vector<uintptr_t>{};
    if (clear_stack_id) {
      ClearStackID(stack_id);
    }
    return addrs;
  }

  std::string GetAddrSymbol(const uintptr_t addr, const int pid) override {
    return absl::Substitute("sym_$0_$1", pid, addr);
  }

  void ClearStackID(const int stack_id) override {
    cleared_ids_.insert(stack_id);
    stacks_.erase(stack_id);
  }

  const absl::flat_hash_set<int>& cleared_ids() const { return cleared_ids_; }
  bool empty() const { return stacks_.empty(); }

 private:
  absl::flat_hash_map<int, std::vector<uintptr_t>> stacks_;
  absl::flat_hash_set<int> cleared_ids_;
};

class FakeBCCArrayTable final : public bpf_tools::WrappedBCCArrayTable<uint64_t> {
 public:
  StatusOr<uint64_t> GetValue(const uint32_t idx) override {
    if (idx >= values_.size()) {
      return error::Internal("index out of bounds");
    }
    return values_[idx];
  }

  Status SetValue(const uint32_t idx, const uint64_t& value) override {
    if (idx >= values_.size()) {
      return error::Internal("index out of bounds");
    }
    values_[idx] = value;
    ++write_counts_[idx];
    return Status::OK();
  }

  uint64_t write_count(uint32_t idx) const { return write_counts_.at(idx); }

 private:
  std::array<uint64_t, 8> values_{};
  std::array<uint64_t, 8> write_counts_{};
};

class FakeBCCWrapper final : public bpf_tools::ReplayingBCCWrapperImpl {
 public:
  using PollCallback = std::function<void(const std::string&)>;

  explicit FakeBCCWrapper(PollCallback on_poll) : on_poll_(std::move(on_poll)) {}

  Status PollPerfBuffer(const std::string& name, const int /*timeout_ms*/) override {
    polled_buffers_.push_back(name);
    if (on_poll_ != nullptr) {
      on_poll_(name);
    }
    return Status::OK();
  }

  void Close() override { closed_ = true; }

  const std::vector<std::string>& polled_buffers() const { return polled_buffers_; }
  bool closed() const { return closed_; }

 private:
  PollCallback on_poll_;
  std::vector<std::string> polled_buffers_;
  bool closed_ = false;
};

absl::flat_hash_map<std::string, uint64_t> ExtractStackCountsByUPIDAndTrace(DataTable* data_table) {
  absl::flat_hash_map<std::string, uint64_t> out;
  const auto batches = data_table->ConsumeRecords();
  for (const auto& batch : batches) {
    const auto& cols = batch.records;
    const size_t n = cols[0]->Size();
    const size_t upid_idx = kStackTraceTable.ColIndex("upid");
    const size_t stack_idx = kStackTraceTable.ColIndex("stack_trace");
    const size_t count_idx = kStackTraceTable.ColIndex("count");
    for (size_t i = 0; i < n; ++i) {
      const auto upid = cols[upid_idx]->Get<types::UInt128Value>(i);
      const std::string& trace = cols[stack_idx]->Get<types::StringValue>(i);
      const int64_t count = cols[count_idx]->Get<types::Int64Value>(i).val;
      const std::string key = absl::Substitute("$0:$1|$2", upid.High64(), upid.Low64(), trace);
      out[key] += static_cast<uint64_t>(count);
    }
  }
  return out;
}

}  // namespace

TEST(PerfProfileConnectorTest, TimeSlicedSweepYieldsContinuesAndMatchesUnslicedSweep) {
  const md::UPID upid_1(/*asid*/ 0, /*pid*/ 3001, /*start_ts*/ 11);
  const md::UPID upid_2(/*asid*/ 0, /*pid*/ 3002, /*start_ts*/ 22);
  const md::UPID upid_3(/*asid*/ 0, /*pid*/ 3003, /*start_ts*/ 33);
  StandaloneContext ctx({upid_1, upid_2, upid_3});

  const std::vector<stack_trace_key_t> sample_keys = {
      {.upid = {.pid = 3001, .start_time_ticks = 11}, .user_stack_id = 1, .kernel_stack_id = 10},
      {.upid = {.pid = 3001, .start_time_ticks = 11}, .user_stack_id = 1, .kernel_stack_id = 10},
      {.upid = {.pid = 3002, .start_time_ticks = 22}, .user_stack_id = 2, .kernel_stack_id = 10},
      {.upid = {.pid = 3002, .start_time_ticks = 22}, .user_stack_id = 3, .kernel_stack_id = 11},
      {.upid = {.pid = 3003, .start_time_ticks = 33},
       .user_stack_id = 4,
       .kernel_stack_id = -EFAULT},
      // Out-of-context UPID: user stack 5 cleared immediately, kernel stack 12 cleared at sweep
      // end.
      {.upid = {.pid = 9999, .start_time_ticks = 99}, .user_stack_id = 5, .kernel_stack_id = 12},
  };

  auto populate_stack_table = [](FakeBCCStackTable* table) {
    table->SetStack(1, {0x101, 0x100});
    table->SetStack(2, {0x201, 0x200});
    table->SetStack(3, {0x203, 0x202});
    table->SetStack(4, {0x301, 0x300});
    table->SetStack(5, {0x901});
    table->SetStack(10, {0xffff10});
    table->SetStack(11, {0xffff11});
    table->SetStack(12, {0xffff12});
  };

  auto setup_connector = [&](PerfProfileConnector* conn, std::chrono::milliseconds lookup_delay,
                             FakeBCCStackTable** out_table_a, FakeBCCStackTable** out_table_b,
                             FakeBCCArrayTable** out_state, FakeBCCWrapper** out_bcc) {
    {
      gflags::FlagSaver init_flag_saver;
      FLAGS_stirling_enable_perf_profiler = false;
      PX_CHECK_OK(conn->Init());
    }

    auto u_inner = std::make_unique<SyntheticSymbolizer>(
        /*create_delay*/ std::chrono::milliseconds{0}, lookup_delay, /*create_in_get_fn*/ false);
    auto k_inner = std::make_unique<SyntheticSymbolizer>(
        /*create_delay*/ std::chrono::milliseconds{0}, lookup_delay, /*create_in_get_fn*/ false);
    conn->u_symbolizer_ = CachingSymbolizer::Create(std::move(u_inner)).ConsumeValueOrDie();
    conn->k_symbolizer_ = CachingSymbolizer::Create(std::move(k_inner)).ConsumeValueOrDie();

    auto table_a = std::make_unique<FakeBCCStackTable>();
    auto table_b = std::make_unique<FakeBCCStackTable>();
    populate_stack_table(table_a.get());
    *out_table_a = table_a.get();
    *out_table_b = table_b.get();
    conn->stack_traces_a_ = std::move(table_a);
    conn->stack_traces_b_ = std::move(table_b);

    auto state = std::make_unique<FakeBCCArrayTable>();
    PX_UNUSED(state->SetValue(kSampleCountAIdx, sample_keys.size()));
    *out_state = state.get();
    conn->profiler_state_ = std::move(state);

    auto bcc = std::make_unique<FakeBCCWrapper>([conn, &sample_keys](const std::string& buf_name) {
      if (buf_name == kHistogramAName) {
        for (auto key : sample_keys) {
          conn->AcceptStackTraceKey(&key);
        }
      }
    });
    *out_bcc = bcc.get();
    conn->bcc_ = std::move(bcc);
    conn->expected_stack_traces_ = 100;
    conn->bpf_initialized_ = true;
  };

  // 1. Reference unsliced sweep (max_sweep_ms = 0).
  absl::flat_hash_map<std::string, uint64_t> unsliced_records;
  absl::flat_hash_set<int> unsliced_cleared_ids;
  {
    gflags::FlagSaver flag_saver;
    FLAGS_stirling_profiler_max_sweep_ms = 0;

    auto ref_conn = PerfProfileConnector::Create("perf_profiler_unsliced_ref");
    DataTable ref_table(/*id*/ 0, kStackTraceTable);
    ref_conn->set_data_tables({&ref_table});

    FakeBCCStackTable* ref_a = nullptr;
    FakeBCCStackTable* ref_b = nullptr;
    FakeBCCArrayTable* ref_state = nullptr;
    FakeBCCWrapper* ref_bcc = nullptr;
    setup_connector(ref_conn.get(), std::chrono::milliseconds{0}, &ref_a, &ref_b, &ref_state,
                    &ref_bcc);

    ref_conn->TransferData(&ctx);
    EXPECT_FALSE(ref_conn->HasPendingTransferWork());
    EXPECT_EQ(ref_conn->last_sweep_slices_, 1U);
    EXPECT_TRUE(ref_a->empty());
    unsliced_cleared_ids = ref_a->cleared_ids();
    unsliced_records = ExtractStackCountsByUPIDAndTrace(&ref_table);
    EXPECT_EQ(unsliced_records.size(), 5U);
    ASSERT_OK(ref_conn->Stop());
  }

  // 2. Time-sliced sweep (15 ms per uncached symbol lookup across 10 unique symbols = ~150 ms
  // total symbolization work, sliced with max_sweep_ms = 25).
  {
    gflags::FlagSaver flag_saver;
    FLAGS_stirling_profiler_max_sweep_ms = 25;

    auto sliced_conn = PerfProfileConnector::Create("perf_profiler_sliced_test");
    DataTable sliced_table(/*id*/ 1, kStackTraceTable);
    sliced_conn->set_data_tables({&sliced_table});

    FakeBCCStackTable* table_a = nullptr;
    FakeBCCStackTable* table_b = nullptr;
    FakeBCCArrayTable* state = nullptr;
    FakeBCCWrapper* bcc = nullptr;
    setup_connector(sliced_conn.get(), std::chrono::milliseconds{15}, &table_a, &table_b, &state,
                    &bcc);

    // Slice 1: must yield after ~25-60 ms with sweep_in_progress_ == true and 10 ms period.
    const auto slice1_start = std::chrono::steady_clock::now();
    sliced_conn->TransferData(&ctx);
    const auto slice1_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - slice1_start)
                               .count();

    EXPECT_TRUE(sliced_conn->HasPendingTransferWork());
    EXPECT_TRUE(sliced_conn->sweep_in_progress_);
    EXPECT_GT(sliced_conn->raw_histo_cursor_, 0U);
    EXPECT_LT(sliced_conn->raw_histo_cursor_, sample_keys.size());
    EXPECT_EQ(sliced_conn->sampling_freq_mgr().period(), std::chrono::milliseconds{10});
    EXPECT_GE(slice1_ms, 25);
    EXPECT_LT(slice1_ms, 500);
    EXPECT_TRUE(sliced_table.ConsumeRecords().empty());
    EXPECT_EQ(state->GetValue(kTransferCountIdx).ValueOrDie(), 1U);
    EXPECT_EQ(state->write_count(kTransferCountIdx), 1U);

    // Drive remaining continuation slices until the sweep completes.
    int total_calls = 1;
    size_t prev_cursor = sliced_conn->raw_histo_cursor_;
    while (sliced_conn->HasPendingTransferWork() && total_calls < 20) {
      sliced_conn->TransferData(&ctx);
      ++total_calls;
      if (sliced_conn->HasPendingTransferWork()) {
        EXPECT_GT(sliced_conn->raw_histo_cursor_, prev_cursor);
        prev_cursor = sliced_conn->raw_histo_cursor_;
        EXPECT_EQ(sliced_conn->sampling_freq_mgr().period(), std::chrono::milliseconds{10});
        EXPECT_TRUE(sliced_table.ConsumeRecords().empty());
      }
    }

    EXPECT_FALSE(sliced_conn->HasPendingTransferWork());
    EXPECT_GE(total_calls, 3);
    EXPECT_EQ(sliced_conn->last_sweep_slices_, static_cast<uint32_t>(total_calls));
    EXPECT_GE(sliced_conn->last_max_symbol_lookup_ms_, 12U);
    EXPECT_LE(sliced_conn->last_max_symbol_lookup_ms_, sliced_conn->last_symbol_lookup_ms_);
    EXPECT_EQ(sliced_conn->sampling_freq_mgr().period(), sliced_conn->SamplingPeriod());

    // BPF transfer_count_ and histogram perf buffer must only have been switched/polled once!
    EXPECT_EQ(state->GetValue(kTransferCountIdx).ValueOrDie(), 1U);
    EXPECT_EQ(state->write_count(kTransferCountIdx), 1U);
    EXPECT_EQ(bcc->polled_buffers().size(), 1U);
    EXPECT_EQ(sliced_conn->stats().Get(PerfProfileConnector::StatKey::kBPFMapSwitchoverEvent), 1U);
    EXPECT_EQ(
        sliced_conn->stats().Get(PerfProfileConnector::StatKey::kCumulativeSumOfAllStackTraces),
        sample_keys.size());

    // Exact parity of aggregated stack_traces records and cleared stack IDs vs max_sweep_ms = 0.
    EXPECT_TRUE(table_a->empty());
    EXPECT_TRUE(table_b->cleared_ids().empty());
    EXPECT_EQ(table_a->cleared_ids(), unsliced_cleared_ids);
    EXPECT_EQ(ExtractStackCountsByUPIDAndTrace(&sliced_table), unsliced_records);

    ASSERT_OK(sliced_conn->Stop());
    EXPECT_TRUE(bcc->closed());
  }
}

TEST(PerfProfileConnectorTest, StopMidSweepResetsContinuationStateCleanly) {
  gflags::FlagSaver flag_saver;
  FLAGS_stirling_profiler_max_sweep_ms = 20;

  const md::UPID upid_1(/*asid*/ 0, /*pid*/ 4001, /*start_ts*/ 11);
  StandaloneContext ctx({upid_1});

  auto conn = PerfProfileConnector::Create("perf_profiler_stop_mid_sweep");
  DataTable table(/*id*/ 0, kStackTraceTable);
  conn->set_data_tables({&table});

  {
    gflags::FlagSaver init_flag_saver;
    FLAGS_stirling_enable_perf_profiler = false;
    ASSERT_OK(conn->Init());
  }

  auto u_inner = std::make_unique<SyntheticSymbolizer>(
      /*create_delay*/ std::chrono::milliseconds{0},
      /*lookup_delay*/ std::chrono::milliseconds{15},
      /*create_in_get_fn*/ false);
  auto k_inner = std::make_unique<SyntheticSymbolizer>(
      /*create_delay*/ std::chrono::milliseconds{0},
      /*lookup_delay*/ std::chrono::milliseconds{0},
      /*create_in_get_fn*/ false);
  ASSERT_OK_AND_ASSIGN(conn->u_symbolizer_, CachingSymbolizer::Create(std::move(u_inner)));
  ASSERT_OK_AND_ASSIGN(conn->k_symbolizer_, CachingSymbolizer::Create(std::move(k_inner)));

  auto table_a = std::make_unique<FakeBCCStackTable>();
  table_a->SetStack(1, {0x10, 0x20, 0x30});
  table_a->SetStack(2, {0x40, 0x50, 0x60});
  conn->stack_traces_a_ = std::move(table_a);
  conn->stack_traces_b_ = std::make_unique<FakeBCCStackTable>();
  conn->profiler_state_ = std::make_unique<FakeBCCArrayTable>();

  auto bcc = std::make_unique<FakeBCCWrapper>([conn = conn.get()](const std::string&) {
    stack_trace_key_t k1{.upid = {.pid = 4001, .start_time_ticks = 11},
                         .user_stack_id = 1,
                         .kernel_stack_id = -EFAULT};
    stack_trace_key_t k2{.upid = {.pid = 4001, .start_time_ticks = 11},
                         .user_stack_id = 2,
                         .kernel_stack_id = -EFAULT};
    conn->AcceptStackTraceKey(&k1);
    conn->AcceptStackTraceKey(&k2);
  });
  auto* bcc_ptr = bcc.get();
  conn->bcc_ = std::move(bcc);
  conn->expected_stack_traces_ = 100;
  conn->bpf_initialized_ = true;

  conn->TransferData(&ctx);
  EXPECT_TRUE(conn->sweep_in_progress_);
  EXPECT_NE(conn->active_stringifier_, nullptr);
  EXPECT_FALSE(conn->pending_symbolic_histo_.empty());
  EXPECT_FALSE(conn->raw_histo_data_.empty());

  ASSERT_OK(conn->Stop());
  EXPECT_FALSE(conn->sweep_in_progress_);
  EXPECT_EQ(conn->active_stringifier_, nullptr);
  EXPECT_TRUE(conn->pending_symbolic_histo_.empty());
  EXPECT_TRUE(conn->raw_histo_data_.empty());
  EXPECT_TRUE(bcc_ptr->closed());
}

}  // namespace stirling
}  // namespace px
