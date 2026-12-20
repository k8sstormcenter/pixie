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

  void RegisterAgentMetadataCallback(AgentMetadataCallbackFunc) override {}
  const carnot::udf::Registry* FuncRegistry() const override { return nullptr; }
  carnot::EngineState* GetEngineState() override { return nullptr; }

  bool WaitForEntered(int target, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, timeout, [this, target]() { return entered_ >= target; });
  }

  void ReleaseAll() {
    std::lock_guard<std::mutex> lk(mu_);
    release_all_ = true;
    cv_.notify_all();
  }

  int max_active() const { return max_active_.load(); }
  int completed() const { return completed_.load(); }

 private:
  std::atomic<int> active_{0};
  std::atomic<int> max_active_{0};
  std::atomic<int> completed_{0};

  std::mutex mu_;
  std::condition_variable cv_;
  int entered_ = 0;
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

}  // namespace agent
}  // namespace vizier
}  // namespace px
