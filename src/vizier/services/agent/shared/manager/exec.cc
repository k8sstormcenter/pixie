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

#include "src/vizier/services/agent/shared/manager/exec.h"

#include <memory>
#include <string>
#include <utility>

#include <jwt/jwt.hpp>

#include "src/common/base/base.h"
#include "src/common/event/task.h"
#include "src/common/metrics/metrics.h"
#include "src/common/perf/perf.h"
#include "src/vizier/services/agent/shared/manager/manager.h"

DEFINE_int32(pem_max_concurrent_queries, gflags::Int32FromEnv("PL_PEM_MAX_CONCURRENT_QUERIES", 4),
             "Maximum number of concurrent broker queries executing on a PEM "
             "(<= 0 disables concurrency cap).");

namespace px {
namespace vizier {
namespace agent {

using ::px::event::AsyncTask;

class ExecuteQueryMessageHandler::ExecuteQueryTask : public AsyncTask {
 public:
  ExecuteQueryTask(ExecuteQueryMessageHandler* h, carnot::Carnot* carnot,
                   std::unique_ptr<messages::VizierMessage> msg)
      : parent_(h),
        carnot_(carnot),
        msg_(std::move(msg)),
        req_(msg_->execute_query_request()),
        query_id_(ParseUUID(req_.query_id()).ConsumeValueOrDie()) {}

  sole::uuid query_id() { return query_id_; }

  void Work() override {
    LOG(INFO) << absl::Substitute("Executing query: id=$0", query_id_.str());
    VLOG(1) << absl::Substitute("Query Plan: $0=$1", query_id_.str(), req_.plan().DebugString());

    auto s = carnot_->ExecutePlan(req_.plan(), query_id_, req_.analyze());
    if (!s.ok()) {
      if (s.code() == px::statuspb::Code::CANCELLED) {
        LOG(WARNING) << absl::Substitute("Cancelled query: $0", query_id_.str());
      } else {
        LOG(ERROR) << absl::Substitute("Query $0 failed, reason: $1", query_id_.str(),
                                       s.ToString());
      }
    } else {
      LOG(INFO) << absl::Substitute("Completed query: id=$0", query_id_.str());
    }
  }

  void Done() override { parent_->HandleQueryExecutionComplete(query_id_); }

 private:
  ExecuteQueryMessageHandler* parent_;
  carnot::Carnot* carnot_;

  std::unique_ptr<messages::VizierMessage> msg_;
  const messages::ExecuteQueryRequest& req_;
  sole::uuid query_id_;
};

ExecuteQueryMessageHandler::ExecuteQueryMessageHandler(px::event::Dispatcher* dispatcher,
                                                       Info* agent_info,
                                                       Manager::VizierNATSConnector* nats_conn,
                                                       carnot::Carnot* carnot,
                                                       size_t max_concurrent_queries)
    : MessageHandler(dispatcher, agent_info, nats_conn),
      carnot_(carnot),
      max_concurrent_queries_(max_concurrent_queries),
      num_queries_in_flight_(prometheus::BuildGauge()
                                 .Name("num_queries_in_flight")
                                 .Help("The number of queries currently running.")
                                 .Register(GetMetricsRegistry())
                                 .Add({})),
      broker_queries_in_flight_(
          prometheus::BuildGauge()
              .Name("pem_broker_queries_in_flight")
              .Help("Number of broker queries currently executing on this agent.")
              .Register(GetMetricsRegistry())
              .Add({})),
      broker_queries_queued_total_(
          prometheus::BuildCounter()
              .Name("pem_broker_queries_queued_total")
              .Help("Total number of broker queries queued due to concurrency limit.")
              .Register(GetMetricsRegistry())
              .Add({})) {}

void ExecuteQueryMessageHandler::UpdateMetrics() {
  const double active = static_cast<double>(running_queries_.size());
  num_queries_in_flight_.Set(active);
  broker_queries_in_flight_.Set(active);
}

void ExecuteQueryMessageHandler::StartQuery(std::unique_ptr<messages::VizierMessage> msg) {
  auto task = std::make_unique<ExecuteQueryTask>(this, carnot_, std::move(msg));
  auto query_id = task->query_id();
  auto runnable = dispatcher()->CreateAsyncTask(std::move(task));
  auto* runnable_ptr = runnable.get();
  running_queries_[query_id] = std::move(runnable);
  UpdateMetrics();
  LOG(INFO) << "Queries in flight: " << running_queries_.size()
            << " queued: " << pending_queries_.size();
  runnable_ptr->Run();
}

Status ExecuteQueryMessageHandler::HandleMessage(std::unique_ptr<messages::VizierMessage> msg) {
  if (max_concurrent_queries_ > 0 && running_queries_.size() >= max_concurrent_queries_) {
    pending_queries_.push_back(std::move(msg));
    broker_queries_queued_total_.Increment();
    UpdateMetrics();
    return Status::OK();
  }

  StartQuery(std::move(msg));
  return Status::OK();
}

void ExecuteQueryMessageHandler::HandleQueryExecutionComplete(sole::uuid query_id) {
  // Upon completion of the query, mark the runnable task for deletion and admit queued work.
  auto node = running_queries_.extract(query_id);
  if (node.empty()) {
    LOG(ERROR) << "Attempting to delete non-existent query: " << query_id.str();
    return;
  }
  dispatcher()->DeferredDelete(std::move(node.mapped()));

  while (!pending_queries_.empty() &&
         (max_concurrent_queries_ == 0 || running_queries_.size() < max_concurrent_queries_)) {
    auto next_msg = std::move(pending_queries_.front());
    pending_queries_.pop_front();
    StartQuery(std::move(next_msg));
  }
  UpdateMetrics();
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
