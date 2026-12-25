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

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "src/common/base/base.h"
#include "src/common/system/system.h"
#include "src/shared/types/types.h"
#include "src/stirling/bpf_tools/bcc_wrapper.h"
#include "src/stirling/core/connector_context.h"
#include "src/stirling/core/data_table.h"
#include "src/stirling/core/frequency_manager.h"
#include "src/stirling/core/info_class_manager.h"

/**
 * These are the steps to follow to add a new data source connector.
 * 1. If required, create a new SourceConnector class.
 * 2. Add a new Create function with the following signature:
 *    static std::unique_ptr<SourceConnector> Create().
 *    In this function create an InfoClassSchema (vector of DataElement)
 * 3. Register the data source in the appropriate registry.
 */

namespace px {
namespace stirling {

// Holds InfoClassManager and DataTable.
struct SourceOutput {};

class SourceConnector : public NotCopyable {
 public:
  SourceConnector() = delete;
  virtual ~SourceConnector() = default;

  /**
   * Initializes the source connector. Can only be called once.
   * @return Status of whether initialization was successful.
   */
  Status Init();

  /**
   * Sets the initial context for the source connector.
   * Used for context specific init steps (e.g. deploying uprobes on PIDs).
   */
  void InitContext(ConnectorContext* ctx);

  /**
   * Populates local data tables.
   * For BPF based source connectors, the BPF tables will be drained and data transferred into
   * the local data tables.
   * @param ctx Shared context, e.g. ASID & tracked PIDs.
   */
  void TransferData(ConnectorContext* ctx);

  /**
   * Pushes data in data tables into table store.
   */
  void PushData(DataPushCallback agent_callback, TableReadyCallback table_ready_callback = nullptr);

  /**
   * Stops the source connector and releases any acquired resources.
   * May only be called after a successful Init().
   *
   * @return Status of whether stop was successful.
   */
  Status Stop();

  /**
   * Returns true if the source connector has been stopped or entered an error state.
   */
  bool stopped() const { return state_ == State::kStopped || state_ == State::kErrors; }

  /**
   * Returns true when this connector drains and pushes records on its own worker thread
   * rather than on Stirling's shared RunCore sampling loop.
   */
  virtual bool HasDedicatedWorker() const { return false; }

  /**
   * Starts the connector's dedicated worker thread if HasDedicatedWorker() is true.
   * Implementations must be idempotent.
   */
  virtual void StartDedicatedWorker(DataPushCallback /*agent_callback*/,
                                    TableReadyCallback /*table_ready_callback*/ = nullptr) {}

  /**
   * Returns true when a time-sliced TransferData operation has yielded mid-sweep and needs
   * follow-up TransferData slices to finish emitting buffered work.
   */
  virtual bool HasPendingTransferWork() const { return false; }

  const std::string& name() const { return source_name_; }

  const ArrayView<DataTableSchema>& table_schemas() const { return table_schemas_; }

  static constexpr uint32_t TableNum(ArrayView<DataTableSchema> tables,
                                     const DataTableSchema& key) {
    uint32_t i = 0;
    for (i = 0; i < tables.size(); i++) {
      if (tables[i].name() == key.name()) {
        break;
      }
    }

    // Check that we found the index. This prevents compilation if name is not found,
    // during constexpr evaluation (which is awesome!).
    COMPILE_TIME_ASSERT(i != tables.size(), "Could not find name");

    return i;
  }

  /**
   * Utility function to convert time as recorded by in monotonic clock to real time.
   * This is especially useful for converting times from BPF, which are all in monotonic clock.
   */
  uint64_t ConvertToRealTime(uint64_t monotonic_time) const {
    return sysconfig_.ConvertToRealTime(monotonic_time);
  }

  // Use this version of the clock, instead of CurrentTimeNS(), when generating a timestamp
  // for comparison against BPF event timestamps. This is to make sure the clocks are generated
  // in the exact same way.
  uint64_t AdjustedSteadyClockNowNS() const { return ConvertToRealTime(CurrentSteadyTimeNS()); }

  virtual void SetDebugLevel(int level) { debug_level_ = level; }
  virtual void EnablePIDTrace(int pid) { pids_to_trace_.insert(pid); }
  virtual void DisablePIDTrace(int pid) { pids_to_trace_.erase(pid); }

  FrequencyManager& sampling_freq_mgr() { return sampling_freq_mgr_; }
  FrequencyManager& push_freq_mgr() { return push_freq_mgr_; }
  const std::vector<DataTable*>& data_tables() const { return data_tables_; }

  void set_data_tables(std::vector<DataTable*> data_tables) {
    data_tables_ = std::move(data_tables);
  }

  using RuntimeFailureCallback = std::function<void(const Status&)>;
  void set_runtime_failure_callback(RuntimeFailureCallback cb) {
    on_runtime_failure_ = std::move(cb);
  }
  void NotifyRuntimeFailure(const Status& err) {
    if (on_runtime_failure_ != nullptr && !notified_runtime_failure_.exchange(true)) {
      on_runtime_failure_(err);
    }
  }

  /**
   * Records lost BPF perf ring buffer events on both this connector's atomic counter
   * and the shared stirling_perf_buffer_events_lost_total Prometheus counter family.
   */
  void RecordPerfBufferEventsLost(std::string_view connector_name, std::string_view buffer_name,
                                  uint64_t lost);

  uint64_t perf_buffer_events_lost() const {
    return perf_buffer_events_lost_->load(std::memory_order_relaxed);
  }

  std::shared_ptr<std::atomic<uint64_t>> perf_buffer_events_lost_ptr() const {
    return perf_buffer_events_lost_;
  }

 protected:
  explicit SourceConnector(std::string_view source_name,
                           const ArrayView<DataTableSchema>& table_schemas)
      : source_name_(source_name), table_schemas_(table_schemas) {}

  virtual Status InitImpl() = 0;

  // Provide a default InitContextImpl which does nothing.
  // SourceConnectors only need override if action is required on the initial context.
  virtual void InitContextImpl(ConnectorContext* /* ctx */) {}

  virtual void TransferDataImpl(ConnectorContext* /* ctx */) = 0;

  virtual Status StopImpl() = 0;

 protected:
  /**
   * Track state of connector. A connector's lifetime typically progresses sequentially
   * from kUninitialized -> kActive -> KStopped.
   *
   * kErrors is a special state to track a bad state.
   */
  enum class State { kUninitialized, kActive, kStopped, kErrors };

  // Sub-classes are allowed to inspect state.
  State state() const { return state_; }

  const system::Config& sysconfig_ = system::Config::GetInstance();

  FrequencyManager sampling_freq_mgr_;
  FrequencyManager push_freq_mgr_;

  std::vector<DataTable*> data_tables_;

  // Debug members.
  int debug_level_ = 0;
  absl::flat_hash_set<int> pids_to_trace_;

 private:
  std::atomic<State> state_ = State::kUninitialized;

  const std::string source_name_;
  const ArrayView<DataTableSchema> table_schemas_;

  RuntimeFailureCallback on_runtime_failure_;
  std::atomic<bool> notified_runtime_failure_{false};
  std::shared_ptr<std::atomic<uint64_t>> perf_buffer_events_lost_ =
      std::make_shared<std::atomic<uint64_t>>(0);
};

class BCCSourceConnector : public SourceConnector {
 public:
  bpf_tools::BCCWrapper& BCC() { return *bcc_; }

 protected:
  explicit BCCSourceConnector(std::string_view source_name,
                              const ArrayView<DataTableSchema>& table_schemas)
      : SourceConnector(source_name, table_schemas), bcc_(bpf_tools::CreateBCC()) {}
  std::unique_ptr<bpf_tools::BCCWrapper> bcc_;
};

}  // namespace stirling
}  // namespace px
