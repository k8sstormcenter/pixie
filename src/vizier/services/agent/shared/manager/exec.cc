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

namespace {
constexpr size_t kMaxConcurrentRejectTasks = 8;
}  // namespace

using ::px::event::AsyncTask;

class ExecuteQueryMessageHandler::ExecuteQueryTask : public AsyncTask {
 public:
  ExecuteQueryTask(ExecuteQueryMessageHandler* h, carnot::Carnot* carnot,
                   std::unique_ptr<messages::VizierMessage> msg, sole::uuid query_id)
      : parent_(h),
        carnot_(carnot),
        msg_(std::move(msg)),
        req_(msg_->execute_query_request()),
        query_id_(query_id) {}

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

class ExecuteQueryMessageHandler::RejectQueryTask : public AsyncTask {
 public:
  RejectQueryTask(ExecuteQueryMessageHandler* h, carnot::Carnot* carnot,
                  std::unique_ptr<messages::VizierMessage> msg, sole::uuid query_id, Status reason,
                  uint64_t reject_task_id)
      : parent_(h),
        carnot_(carnot),
        msg_(std::move(msg)),
        query_id_(query_id),
        reason_(std::move(reason)),
        reject_task_id_(reject_task_id) {}

  void Work() override {
    if (carnot_ == nullptr) {
      return;
    }
    auto s = carnot_->RejectPlan(msg_->execute_query_request().plan(), query_id_, reason_);
    LOG_IF(WARNING, !s.ok()) << absl::Substitute("Failed to report rejected query $0: $1",
                                                 query_id_.str(), s.ToString());
  }

  void Done() override { parent_->HandleQueryRejectionComplete(reject_task_id_); }

 private:
  ExecuteQueryMessageHandler* parent_;
  carnot::Carnot* carnot_;
  std::unique_ptr<messages::VizierMessage> msg_;
  sole::uuid query_id_;
  Status reason_;
  uint64_t reject_task_id_;
};

ExecuteQueryMessageHandler::ExecuteQueryMessageHandler(px::event::Dispatcher* dispatcher,
                                                       Info* agent_info,
                                                       Manager::VizierNATSConnector* nats_conn,
                                                       carnot::Carnot* carnot,
                                                       size_t max_concurrent_queries)
    : ExecuteQueryMessageHandler(
          dispatcher, agent_info, nats_conn, carnot,
          ExecuteQueryOptions{
              .max_concurrent_queries = max_concurrent_queries,
              .max_pending_queries = FLAGS_pem_max_pending_queries > 0
                                         ? static_cast<size_t>(FLAGS_pem_max_pending_queries)
                                         : 0U,
              .memory_limit_ratio = FLAGS_agent_query_memory_limit_ratio,
              .max_rss_mb = FLAGS_agent_query_max_rss_mb,
              .memory_sample_fn = nullptr,
              .release_free_memory_fn = &px::ReleaseFreeMemory,
          }) {}

ExecuteQueryMessageHandler::ExecuteQueryMessageHandler(px::event::Dispatcher* dispatcher,
                                                       Info* agent_info,
                                                       Manager::VizierNATSConnector* nats_conn,
                                                       carnot::Carnot* carnot,
                                                       ExecuteQueryOptions options)
    : MessageHandler(dispatcher, agent_info, nats_conn),
      carnot_(carnot),
      options_(std::move(options)),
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
              .Add({})),
      broker_queries_rejected_total_(
          prometheus::BuildCounter()
              .Name("pem_broker_queries_rejected_total")
              .Help("Total number of broker queries rejected due to memory or queue limits.")
              .Register(GetMetricsRegistry())
              .Add({})) {}

void ExecuteQueryMessageHandler::UpdateMetrics() {
  const double active = static_cast<double>(running_queries_.size());
  num_queries_in_flight_.Set(active);
  broker_queries_in_flight_.Set(active);
}

Status ExecuteQueryMessageHandler::CheckMemoryAdmission() const {
  return CheckAgentQueryMemoryAdmission(options_.memory_sample_fn, options_.memory_limit_ratio,
                                        options_.max_rss_mb, options_.release_free_memory_fn);
}

void ExecuteQueryMessageHandler::StartQuery(std::unique_ptr<messages::VizierMessage> msg) {
  auto query_id_or = ParseUUID(msg->execute_query_request().query_id());
  if (!query_id_or.ok()) {
    LOG(ERROR) << "Ignoring execute query request with invalid UUID: " << query_id_or.msg();
    return;
  }
  const sole::uuid query_id = query_id_or.ConsumeValueOrDie();
  if (running_queries_.contains(query_id)) {
    LOG(WARNING) << "Ignoring duplicate in-flight query: " << query_id.str();
    return;
  }

  auto task = std::make_unique<ExecuteQueryTask>(this, carnot_, std::move(msg), query_id);
  auto runnable = dispatcher()->CreateAsyncTask(std::move(task));
  auto* runnable_ptr = runnable.get();
  running_queries_[query_id] = std::move(runnable);
  UpdateMetrics();
  LOG(INFO) << "Queries in flight: " << running_queries_.size()
            << " queued: " << pending_queries_.size();
  runnable_ptr->Run();
}

void ExecuteQueryMessageHandler::RejectQuery(std::unique_ptr<messages::VizierMessage> msg,
                                             const Status& reason) {
  broker_queries_rejected_total_.Increment();
  auto query_id_or = ParseUUID(msg->execute_query_request().query_id());
  if (!query_id_or.ok()) {
    LOG(WARNING) << "Dropping rejected query with invalid UUID: " << reason.ToString();
    return;
  }
  const sole::uuid query_id = query_id_or.ConsumeValueOrDie();
  LOG(WARNING) << absl::Substitute("Rejecting query $0: $1", query_id.str(), reason.ToString());

  if (carnot_ == nullptr || rejecting_queries_.size() >= kMaxConcurrentRejectTasks) {
    return;
  }

  const uint64_t reject_task_id = ++next_reject_task_id_;
  auto task = std::make_unique<RejectQueryTask>(this, carnot_, std::move(msg), query_id, reason,
                                                reject_task_id);
  auto runnable = dispatcher()->CreateAsyncTask(std::move(task));
  auto* runnable_ptr = runnable.get();
  rejecting_queries_[reject_task_id] = std::move(runnable);
  runnable_ptr->Run();
}

Status ExecuteQueryMessageHandler::HandleMessage(std::unique_ptr<messages::VizierMessage> msg) {
  if (Status mem_s = CheckMemoryAdmission(); !mem_s.ok()) {
    RejectQuery(std::move(msg), mem_s);
    UpdateMetrics();
    return Status::OK();
  }

  if (options_.max_concurrent_queries > 0 &&
      running_queries_.size() >= options_.max_concurrent_queries) {
    if (options_.max_pending_queries > 0 &&
        pending_queries_.size() >= options_.max_pending_queries) {
      RejectQuery(std::move(msg),
                  error::ResourceUnavailable("Agent pending query queue ($0) is full",
                                             pending_queries_.size()));
      UpdateMetrics();
      return Status::OK();
    }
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

  while (!pending_queries_.empty() && (options_.max_concurrent_queries == 0 ||
                                       running_queries_.size() < options_.max_concurrent_queries)) {
    auto next_msg = std::move(pending_queries_.front());
    pending_queries_.pop_front();
    if (Status mem_s = CheckMemoryAdmission(); !mem_s.ok()) {
      RejectQuery(std::move(next_msg), mem_s);
      continue;
    }
    StartQuery(std::move(next_msg));
  }

  if (running_queries_.empty() && options_.release_free_memory_fn) {
    options_.release_free_memory_fn();
  }
  UpdateMetrics();
}

void ExecuteQueryMessageHandler::HandleQueryRejectionComplete(uint64_t reject_task_id) {
  auto node = rejecting_queries_.extract(reject_task_id);
  if (node.empty()) {
    return;
  }
  dispatcher()->DeferredDelete(std::move(node.mapped()));
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
