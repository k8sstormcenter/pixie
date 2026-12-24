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

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "src/common/metrics/metrics.h"
#include "src/stirling/bpf_tools/bpftrace_wrapper.h"
#include "src/stirling/core/source_connector.h"
#include "src/stirling/source_connectors/dynamic_tracer/dynamic_tracing/ir/logicalpb/logical.pb.h"

DECLARE_int64(stirling_dynamic_bpftrace_max_events_per_min);

namespace px {
namespace stirling {

class DynamicBPFTraceConnector : public SourceConnector {
 public:
  static constexpr auto kSamplingPeriod = std::chrono::milliseconds{100};
  static constexpr auto kPushPeriod = std::chrono::milliseconds{1000};

  using RuntimeFailureCallback = std::function<void(const Status&)>;

  static StatusOr<std::unique_ptr<SourceConnector> > Create(
      std::string_view source_name,
      const dynamic_tracing::ir::logical::TracepointDeployment::Tracepoint& tracepoint);

  DynamicBPFTraceConnector() = delete;
  ~DynamicBPFTraceConnector() override = default;

  uint64_t throttled_events_total() const { return throttled_events_total_; }
  const Status& runtime_status() const { return runtime_status_; }
  void set_runtime_failure_callback(RuntimeFailureCallback cb) {
    on_runtime_failure_ = std::move(cb);
  }

 protected:
  static constexpr uint64_t kRateWindowNS = 60ULL * 1000ULL * 1000ULL * 1000ULL;

  explicit DynamicBPFTraceConnector(std::string_view source_name,
                                    std::unique_ptr<DynamicDataTableSchema> table_schema,
                                    std::unique_ptr<bpf_tools::BPFTraceWrapper> bpftrace);
  Status InitImpl() override;
  Status StopImpl() override;
  void TransferDataImpl(ConnectorContext* ctx) override;
  virtual void PollPerfBuffers();

  bool ShouldThrottleEvent(uint64_t now_ns);
  void HandleEventAt(uint8_t* data, uint64_t now_ns);
  void set_output_fields_for_testing(std::vector<bpftrace::Field> fields) {
    output_fields_ = std::move(fields);
  }
  void set_data_table_for_testing(DataTable* data_table) { data_table_ = data_table; }

 private:
  void HandleEvent(uint8_t* data);

  std::string name_;
  std::string table_name_;
  std::unique_ptr<DynamicDataTableSchema> table_schema_;
  std::unique_ptr<bpf_tools::BPFTraceWrapper> bpftrace_;
  prometheus::Counter& events_throttled_counter_;

  uint64_t rate_window_start_ns_ = 0;
  uint64_t events_in_window_ = 0;
  uint64_t throttled_events_total_ = 0;

  // The types according to the BPFTrace printf format.
  std::vector<bpftrace::Field> output_fields_;

  // Used by HandleEvent so that when a callback is triggered, HandleEvent knows the context.
  DataTable* data_table_ = nullptr;

  Status runtime_status_ = Status::OK();
  RuntimeFailureCallback on_runtime_failure_;
};

}  // namespace stirling
}  // namespace px
