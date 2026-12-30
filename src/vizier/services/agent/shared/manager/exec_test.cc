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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sole.hpp>

#include "src/carnot/carnot.h"
#include "src/common/event/api_impl.h"
#include "src/common/metrics/metrics.h"
#include "src/common/testing/event/simulated_time_system.h"
#include "src/common/testing/testing.h"
#include "src/common/uuid/uuid.h"
#include "src/vizier/messages/messagespb/messages.pb.h"
#include "src/vizier/services/agent/shared/manager/exec.h"
#include "src/vizier/services/agent/shared/manager/test_utils.h"

namespace px {
namespace vizier {
namespace agent {

namespace {

class GatedFakeCarnot final : public carnot::Carnot {
 public:
  Status ExecuteQuery(const std::string&, const sole::uuid&, types::Time64NSValue, bool) override {
    return Status::OK();
  }

  Status ExecutePlan(const carnot::planpb::Plan&, const sole::uuid&, bool) override {
    int active = active_.fetch_add(1) + 1;
    int prev_max = max_active_.load();
    while (active > prev_max && !max_active_.compare_exchange_weak(prev_max, active)) {
    }

    {
      std::unique_lock<std::mutex> lk(mu_);
      ++entered_;
      cv_.notify_all();
      cv_.wait(lk, [this]() { return release_permits_ > 0 || release_all_; });
      if (!release_all_) {
        --release_permits_;
      }
    }

    active_.fetch_sub(1);
    completed_.fetch_add(1);
    return Status::OK();
  }

  Status RejectPlan(const carnot::planpb::Plan&, const sole::uuid&, const Status& err) override {
    std::lock_guard<std::mutex> lk(mu_);
    ++rejected_;
    last_rejected_code_ = err.code();
    cv_.notify_all();
    return Status::OK();
  }

  void RegisterAgentMetadataCallback(AgentMetadataCallbackFunc) override {}
  const carnot::udf::Registry* FuncRegistry() const override { return nullptr; }
  carnot::EngineState* GetEngineState() override { return nullptr; }

  bool WaitForEntered(int target, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, timeout, [this, target]() { return entered_ >= target; });
  }

  bool WaitForRejected(int target, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, timeout, [this, target]() { return rejected_ >= target; });
  }

  void ReleaseAll() {
    std::lock_guard<std::mutex> lk(mu_);
    release_all_ = true;
    cv_.notify_all();
  }

  int max_active() const { return max_active_.load(); }
  int completed() const { return completed_.load(); }
  int rejected() {
    std::lock_guard<std::mutex> lk(mu_);
    return rejected_;
  }
  statuspb::Code last_rejected_code() {
    std::lock_guard<std::mutex> lk(mu_);
    return last_rejected_code_;
  }

 private:
  std::atomic<int> active_{0};
  std::atomic<int> max_active_{0};
  std::atomic<int> completed_{0};

  std::mutex mu_;
  std::condition_variable cv_;
  int entered_ = 0;
  int rejected_ = 0;
  statuspb::Code last_rejected_code_ = statuspb::OK;
  int release_permits_ = 0;
  bool release_all_ = false;
};

std::unique_ptr<messages::VizierMessage> MakeExecuteQueryMsg() {
  auto msg = std::make_unique<messages::VizierMessage>();
  ToProto(sole::uuid4(), msg->mutable_execute_query_request()->mutable_query_id());
  return msg;
}

double GetMetricValue(const std::string& metric_name, bool is_counter) {
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name == metric_name && !family.metric.empty()) {
      return is_counter ? family.metric[0].counter.value : family.metric[0].gauge.value;
    }
  }
  return 0.0;
}

}  // namespace

TEST(ExecuteQueryMessageHandlerTest, CapsConcurrentQueriesAndDrainsQueue) {
  event::SimulatedTimeSystem time_system;
  event::APIImpl api(&time_system);
  auto dispatcher = api.AllocateDispatcher("exec_test");
  FakeNATSConnector<messages::VizierMessage> nats_conn;
  Info agent_info{};
  GatedFakeCarnot carnot;

  const double baseline_queued = GetMetricValue("pem_broker_queries_queued_total", true);

  constexpr size_t kMaxConcurrent = 2;
  constexpr int kTotalQueries = 6;
  ExecuteQueryMessageHandler handler(dispatcher.get(), &agent_info, &nats_conn, &carnot,
                                     kMaxConcurrent);

  for (int i = 0; i < kTotalQueries; ++i) {
    ASSERT_OK(handler.HandleMessage(MakeExecuteQueryMsg()));
  }

  EXPECT_EQ(kMaxConcurrent, handler.num_running_queries());
  EXPECT_EQ(static_cast<size_t>(kTotalQueries) - kMaxConcurrent, handler.num_queued_queries());
  EXPECT_DOUBLE_EQ(static_cast<double>(kMaxConcurrent),
                   GetMetricValue("pem_broker_queries_in_flight", false));
  EXPECT_DOUBLE_EQ(baseline_queued + static_cast<double>(kTotalQueries - kMaxConcurrent),
                   GetMetricValue("pem_broker_queries_queued_total", true));

  ASSERT_TRUE(carnot.WaitForEntered(static_cast<int>(kMaxConcurrent), std::chrono::seconds(5)));
  EXPECT_EQ(static_cast<int>(kMaxConcurrent), carnot.max_active());

  carnot.ReleaseAll();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline &&
         (handler.num_running_queries() > 0 || handler.num_queued_queries() > 0 ||
          carnot.completed() < kTotalQueries)) {
    dispatcher->Run(event::Dispatcher::RunType::NonBlock);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  dispatcher->Run(event::Dispatcher::RunType::NonBlock);
  dispatcher->Exit();

  EXPECT_EQ(kTotalQueries, carnot.completed());
  EXPECT_LE(carnot.max_active(), static_cast<int>(kMaxConcurrent));
  EXPECT_EQ(0U, handler.num_running_queries());
  EXPECT_EQ(0U, handler.num_queued_queries());
  EXPECT_DOUBLE_EQ(0.0, GetMetricValue("pem_broker_queries_in_flight", false));
}

TEST(ExecuteQueryMessageHandlerTest, RejectsWhenMemoryAboveLimitAndRecovers) {
  event::SimulatedTimeSystem time_system;
  event::APIImpl api(&time_system);
  auto dispatcher = api.AllocateDispatcher("exec_mem_guard_test");
  FakeNATSConnector<messages::VizierMessage> nats_conn;
  Info agent_info{};
  GatedFakeCarnot carnot;
  carnot.ReleaseAll();

  constexpr uint64_t kMiB = 1024ULL * 1024ULL;
  std::atomic<uint64_t> usage_bytes{920ULL * kMiB};
  std::atomic<bool> reclaim_on_release{false};
  std::atomic<int> release_calls{0};

  const double baseline_rejected = GetMetricValue("pem_broker_queries_rejected_total", true);

  ExecuteQueryOptions opts;
  opts.max_concurrent_queries = 2;
  opts.max_pending_queries = 4;
  opts.memory_limit_ratio = 0.85;
  opts.memory_sample_fn = [&usage_bytes]() {
    return AgentMemorySample{
        .usage_bytes = usage_bytes.load(),
        .limit_bytes = 1000ULL * kMiB,
    };
  };
  opts.release_free_memory_fn = [&usage_bytes, &reclaim_on_release, &release_calls]() {
    release_calls.fetch_add(1);
    if (reclaim_on_release.load()) {
      usage_bytes.store(700ULL * kMiB);
    }
  };

  ExecuteQueryMessageHandler handler(dispatcher.get(), &agent_info, &nats_conn, &carnot, opts);

  // First query: usage stays at 920 MiB > 850 MiB even after release retry -> rejected.
  ASSERT_OK(handler.HandleMessage(MakeExecuteQueryMsg()));
  EXPECT_EQ(0U, handler.num_running_queries());
  EXPECT_GE(release_calls.load(), 1);
  ASSERT_TRUE(carnot.WaitForRejected(1, std::chrono::seconds(5)));
  EXPECT_EQ(statuspb::RESOURCE_UNAVAILABLE, carnot.last_rejected_code());
  EXPECT_DOUBLE_EQ(baseline_rejected + 1.0,
                   GetMetricValue("pem_broker_queries_rejected_total", true));

  // Second query: releasing free pages lowers usage from 920 MiB -> 700 MiB -> admitted.
  usage_bytes.store(920ULL * kMiB);
  reclaim_on_release.store(true);
  ASSERT_OK(handler.HandleMessage(MakeExecuteQueryMsg()));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline &&
         (handler.num_running_queries() > 0 || handler.num_rejecting_queries() > 0 ||
          carnot.completed() < 1)) {
    dispatcher->Run(event::Dispatcher::RunType::NonBlock);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  dispatcher->Run(event::Dispatcher::RunType::NonBlock);
  dispatcher->Exit();

  EXPECT_EQ(1, carnot.completed());
  EXPECT_EQ(1, carnot.rejected());
  EXPECT_EQ(0U, handler.num_running_queries());
  EXPECT_EQ(0U, handler.num_rejecting_queries());
}

TEST(ExecuteQueryMessageHandlerTest, CapsPendingQueueAndRejectsOverflow) {
  event::SimulatedTimeSystem time_system;
  event::APIImpl api(&time_system);
  auto dispatcher = api.AllocateDispatcher("exec_queue_cap_test");
  FakeNATSConnector<messages::VizierMessage> nats_conn;
  Info agent_info{};
  GatedFakeCarnot carnot;

  const double baseline_rejected = GetMetricValue("pem_broker_queries_rejected_total", true);

  ExecuteQueryOptions opts;
  opts.max_concurrent_queries = 1;
  opts.max_pending_queries = 2;
  opts.memory_limit_ratio = 0.0;
  ExecuteQueryMessageHandler handler(dispatcher.get(), &agent_info, &nats_conn, &carnot, opts);

  for (int i = 0; i < 5; ++i) {
    ASSERT_OK(handler.HandleMessage(MakeExecuteQueryMsg()));
  }

  EXPECT_EQ(1U, handler.num_running_queries());
  EXPECT_EQ(2U, handler.num_queued_queries());
  ASSERT_TRUE(carnot.WaitForRejected(2, std::chrono::seconds(5)));
  EXPECT_EQ(statuspb::RESOURCE_UNAVAILABLE, carnot.last_rejected_code());
  EXPECT_DOUBLE_EQ(baseline_rejected + 2.0,
                   GetMetricValue("pem_broker_queries_rejected_total", true));

  carnot.ReleaseAll();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline &&
         (handler.num_running_queries() > 0 || handler.num_queued_queries() > 0 ||
          handler.num_rejecting_queries() > 0 || carnot.completed() < 3)) {
    dispatcher->Run(event::Dispatcher::RunType::NonBlock);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  dispatcher->Run(event::Dispatcher::RunType::NonBlock);
  dispatcher->Exit();

  EXPECT_EQ(3, carnot.completed());
  EXPECT_EQ(2, carnot.rejected());
  EXPECT_EQ(0U, handler.num_running_queries());
  EXPECT_EQ(0U, handler.num_queued_queries());
  EXPECT_EQ(0U, handler.num_rejecting_queries());
}

TEST(MemoryGuardTest, ParsesCgroupV2WorkingSetAndAncestorLimit) {
  const auto base =
      std::filesystem::temp_directory_path() / ("px_mem_guard_test_" + sole::uuid4().str());
  const auto pod_dir = base / "cgroup" / "kubepods.slice" / "pod123";
  const auto ctr_dir = pod_dir / "ctr456";
  std::filesystem::create_directories(ctr_dir);

  const auto proc_cgroup = base / "proc_cgroup";
  const auto proc_statm = base / "proc_statm";
  {
    std::ofstream(proc_cgroup) << "0::/kubepods.slice/pod123/ctr456\n";
    std::ofstream(ctr_dir / "memory.current") << (600ULL * 1024ULL * 1024ULL) << "\n";
    std::ofstream(ctr_dir / "memory.max") << "max\n";
    std::ofstream(ctr_dir / "memory.stat")
        << "anon 419430400\ninactive_file " << (100ULL * 1024ULL * 1024ULL) << "\n";
    std::ofstream(pod_dir / "memory.max") << (1024ULL * 1024ULL * 1024ULL) << "\n";
    std::ofstream(proc_statm) << "1000 500 0 0 0 0 0\n";
  }

  const AgentMemorySample sample =
      ReadAgentMemorySampleFromPaths(proc_cgroup, base / "cgroup", proc_statm);
  std::error_code ec;
  std::filesystem::remove_all(base, ec);

  EXPECT_EQ(500ULL * 1024ULL * 1024ULL, sample.usage_bytes);
  EXPECT_EQ(1024ULL * 1024ULL * 1024ULL, sample.limit_bytes);
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
