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

#include "src/stirling/source_connectors/dynamic_bpftrace/dynamic_bpftrace_connector.h"

#include <ast/async_event_types.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <thread>
#include <utility>
#include <vector>

#include <absl/functional/bind_front.h>
#include <absl/memory/memory.h>
#include <absl/strings/ascii.h>
#include <absl/time/time.h>

#include "src/common/metrics/metrics.h"
#include "src/shared/types/typespb/wrapper/types_pb_wrapper.h"

DEFINE_int64(stirling_dynamic_bpftrace_max_events_per_min,
             gflags::Int64FromEnv("PL_STIRLING_DYNAMIC_BPFTRACE_MAX_EVENTS_PER_MIN", 0),
             "Maximum events per 60-second window accepted by a single DynamicBPFTraceConnector "
             "(<= 0 disables rate cap; default 0 so high-rate probes like dentry_cache rely on "
             "TableStore ring aging unless explicitly capped).");

DEFINE_int32(stirling_dynamic_bpftrace_poll_timeout_ms,
             gflags::Int32FromEnv("PL_STIRLING_DYNAMIC_BPFTRACE_POLL_TIMEOUT_MS", 0),
             "Timeout in milliseconds passed to epoll_wait when polling BPFTrace perf buffers "
             "in DynamicBPFTraceConnector (default 0 so idle tracepoints do not stall "
             "Stirling's single-threaded sampling loop).");

DEFINE_int32(stirling_dynamic_bpftrace_sampling_period_ms,
             gflags::Int32FromEnv("PL_STIRLING_DYNAMIC_BPFTRACE_SAMPLING_PERIOD_MS", 100),
             "Sampling period in milliseconds for DynamicBPFTraceConnector perf buffer polling "
             "(clamped to >= 1 ms).");

DEFINE_bool(stirling_dynamic_bpftrace_own_thread,
            gflags::BoolFromEnv("PL_STIRLING_DYNAMIC_BPFTRACE_OWN_THREAD", true),
            "Run perf buffer draining and TableStore pushing for each DynamicBPFTraceConnector on "
            "its own worker thread so long TransferData calls in other connectors cannot stall "
            "BPFTrace ring consumption.");

DEFINE_int32(stirling_dynamic_bpftrace_worker_period_ms,
             gflags::Int32FromEnv("PL_STIRLING_DYNAMIC_BPFTRACE_WORKER_PERIOD_MS", 10),
             "Polling interval in milliseconds for DynamicBPFTraceConnector's dedicated worker "
             "thread when event volume is below burst threshold (clamped to >= 1 ms).");

namespace px {
namespace stirling {

namespace {

StatusOr<types::DataType> BPFTraceTypeToDataType(const bpftrace::Type& bpftrace_type) {
  switch (bpftrace_type) {
    case bpftrace::Type::integer:
    case bpftrace::Type::pointer:
      return types::DataType::INT64;
    case bpftrace::Type::string:
    case bpftrace::Type::inet:
    case bpftrace::Type::usym:
    case bpftrace::Type::ksym:
    case bpftrace::Type::username:
    case bpftrace::Type::probe:
    case bpftrace::Type::kstack:
    case bpftrace::Type::ustack:
    case bpftrace::Type::timestamp:
      return types::DataType::STRING;
    default:
      return error::Internal("Unhandled field type $0.", magic_enum::enum_name(bpftrace_type));
  }
}

// Returns column names from the printf_fmt_str.
// The printf_fmt_str should be formatted as below:
// <column1_name>:%d <column2_name>:%s ...
//
// NOTE:
// * Column names must not have whitespaces.
// * Use ':' to separate column name and format specifier.
std::vector<std::string_view> GetColumnNamesFromFmtStr(std::string_view printf_fmt_str) {
  std::vector<std::string_view> res;

  std::vector<std::string_view> name_and_fmts =
      absl::StrSplit(printf_fmt_str, ' ', absl::SkipEmpty());
  for (auto name_and_fmt : name_and_fmts) {
    if (!absl::StrContains(name_and_fmt, "%")) {
      // Ignore non-formatting strings.
      continue;
    }

    std::vector<std::string_view> name_fmt_pair = absl::StrSplit(name_and_fmt, ':');

    std::string_view column_name;

    if (name_fmt_pair.size() >= 2) {
      column_name = absl::StripLeadingAsciiWhitespace(name_fmt_pair[0]);
    }
    res.push_back(column_name);
  }
  return res;
}

StatusOr<BackedDataElements> ConvertFields(const std::vector<bpftrace::Field> fields,
                                           std::string_view format_str) {
  BackedDataElements columns(fields.size());

  std::vector<std::string_view> column_names = GetColumnNamesFromFmtStr(format_str);

  if (column_names.size() != fields.size()) {
    return error::Internal("Column name count ($0) and actual output count ($1) do not match!",
                           column_names.size(), fields.size());
  }

  for (size_t i = 0; i < fields.size(); ++i) {
    bpftrace::Type bpftrace_type = fields[i].type.type;

    // Check: Any integers must be an expected size.
    if (bpftrace_type == bpftrace::Type::integer) {
      size_t bpftrace_type_size = fields[i].type.size();

      switch (bpftrace_type_size) {
        case 8:
        case 4:
        case 2:
        case 1:
          break;
        default:
          return error::Internal("Perf event on column $0 contains invalid integer size: $1.", i,
                                 bpftrace_type_size);
      }
    }

    PX_ASSIGN_OR_RETURN(types::DataType col_type, BPFTraceTypeToDataType(bpftrace_type));
    std::string col_name =
        column_names[i].empty() ? absl::StrCat("Column_", i) : std::string(column_names[i]);
    // No way to set a description from BPFTrace code.
    std::string col_desc = "";

    // Special case adjustment for time.
    if (col_name == "time_") {
      if (col_type != types::DataType::INT64) {
        return error::Internal("time_ must be an integer type");
      }
      col_type = types::DataType::TIME64NS;
    }

    columns.emplace_back(std::move(col_name), std::move(col_desc), col_type);
  }

  return columns;
}

}  // namespace

StatusOr<std::unique_ptr<SourceConnector>> DynamicBPFTraceConnector::Create(
    std::string_view source_name,
    const dynamic_tracing::ir::logical::TracepointDeployment::Tracepoint& tracepoint) {
  auto bpftrace = std::make_unique<bpf_tools::BPFTraceWrapper>();
  PX_RETURN_IF_ERROR(bpftrace->CompileForPrintfOutput(tracepoint.bpftrace().program(), {}));
  const std::vector<bpftrace::Field>& fields = bpftrace->OutputFields();
  std::string_view format_str = bpftrace->OutputFmtStr();
  PX_ASSIGN_OR_RETURN(BackedDataElements columns, ConvertFields(fields, format_str));

  // Could consider making a better description, but may require more user input,
  // so punting on that for now.
  std::string desc = absl::StrCat("Dynamic table for ", tracepoint.table_name());

  std::unique_ptr<DynamicDataTableSchema> table_schema =
      DynamicDataTableSchema::Create(tracepoint.table_name(), desc, std::move(columns));

  return std::unique_ptr<SourceConnector>(
      new DynamicBPFTraceConnector(source_name, std::move(table_schema), std::move(bpftrace)));
}

DynamicBPFTraceConnector::DynamicBPFTraceConnector(
    std::string_view source_name, std::unique_ptr<DynamicDataTableSchema> table_schema,
    std::unique_ptr<bpf_tools::BPFTraceWrapper> bpftrace)
    : SourceConnector(source_name, ArrayView<DataTableSchema>(&table_schema->Get(), 1)),
      name_(source_name),
      table_name_(table_schema->Get().name()),
      table_schema_(std::move(table_schema)),
      bpftrace_(std::move(bpftrace)),
      use_dedicated_worker_(FLAGS_stirling_dynamic_bpftrace_own_thread),
      events_throttled_counter_(
          BuildCounterFamily("dynamic_bpftrace_events_throttled_total",
                             "Count of dynamic bpftrace events throttled by per-connector rate cap")
              .Add({{"table", table_name_}})) {}

DynamicBPFTraceConnector::~DynamicBPFTraceConnector() { StopWorkerThread(); }

Status DynamicBPFTraceConnector::runtime_status() const {
  absl::MutexLock lock(&runtime_status_mu_);
  return runtime_status_;
}

namespace {

// Perform some checks on the fields to see that it is well formed.
// Important because we don't want the record builder to fail half-way through,
// otherwise the data table will be badly messed up.
Status CheckOutputFields(const std::vector<bpftrace::Field>& fields,
                         const ArrayView<DataElement>& table_schema_elements) {
  if (fields.size() != table_schema_elements.size()) {
    return error::Internal(
        "Number of fields from BPFTrace ($0) does not match number of fields from specified schema "
        "($1).",
        fields.size(), table_schema_elements.size());
  }

  for (size_t i = 0; i < fields.size(); ++i) {
    bpftrace::Type bpftrace_type = fields[i].type.type;
    types::DataType table_type = table_schema_elements[i].type();

    PX_ASSIGN_OR_RETURN(types::DataType expected_type, BPFTraceTypeToDataType(bpftrace_type));

    if (table_schema_elements[i].name() == "time_") {
      expected_type = types::DataType::TIME64NS;
    }

    // Check #1: Type must be consistent with specified schema.
    if (table_type != expected_type) {
      return error::Internal(
          "Column $0, name=$1 (bpftrace type = $2) does not match expected output type ($3 vs $4).",
          i, table_schema_elements[i].name(), magic_enum::enum_name(bpftrace_type),
          magic_enum::enum_name(table_type), magic_enum::enum_name(expected_type));
    }

    // Check #2: Any integers must be an expected size.
    if (bpftrace_type == bpftrace::Type::integer) {
      size_t bpftrace_type_size = fields[i].type.size();

      switch (bpftrace_type_size) {
        case 8:
        case 4:
        case 2:
        case 1:
          break;
        default:
          return error::Internal("Perf event on column $0 contains invalid integer size: $1.", i,
                                 bpftrace_type_size);
      }
    }
  }

  return Status::OK();
}

}  // namespace

std::chrono::milliseconds DynamicBPFTraceConnector::EffectiveSamplingPeriod(int32_t configured_ms) {
  return std::chrono::milliseconds{std::max<int32_t>(1, configured_ms)};
}

Status DynamicBPFTraceConnector::InitImpl() {
  const auto sampling_period =
      EffectiveSamplingPeriod(FLAGS_stirling_dynamic_bpftrace_sampling_period_ms);
  sampling_freq_mgr_.set_period(sampling_period);
  push_freq_mgr_.set_period(kPushPeriod);

  auto callback_fn = absl::bind_front(&DynamicBPFTraceConnector::HandleEvent, this);
  bpftrace_->SetLostEventsCallback(
      [this](uint64_t lost) { RecordPerfBufferEventsLost("dynamic_bpftrace", table_name_, lost); });
  output_fields_ = bpftrace_->OutputFields();
  PX_RETURN_IF_ERROR(CheckOutputFields(output_fields_, table_schema_->Get().elements()));
  PX_RETURN_IF_ERROR(bpftrace_->Deploy(callback_fn));
  return Status::OK();
}

void DynamicBPFTraceConnector::StartDedicatedWorker(DataPushCallback agent_callback,
                                                    TableReadyCallback table_ready_callback) {
  absl::MutexLock lock(&worker_mu_);
  if (!use_dedicated_worker_ || worker_started_ || stopped() || agent_callback == nullptr) {
    return;
  }
  worker_push_cb_ = std::move(agent_callback);
  worker_ready_cb_ = std::move(table_ready_callback);
  worker_stop_ = false;
  worker_started_ = true;
  worker_thread_ = std::thread(&DynamicBPFTraceConnector::RunDedicatedWorker, this);
}

void DynamicBPFTraceConnector::StopWorkerThread() {
  {
    absl::MutexLock lock(&worker_mu_);
    worker_stop_ = true;
  }
  if (worker_thread_.joinable() && std::this_thread::get_id() != worker_thread_.get_id()) {
    worker_thread_.join();
  }
}

Status DynamicBPFTraceConnector::StopImpl() {
  StopWorkerThread();
  if (bpftrace_ != nullptr) {
    bpftrace_->Stop();
  }
  return Status::OK();
}

void DynamicBPFTraceConnector::PollPerfBuffers() {
  bpftrace_->PollPerfBuffers(std::max<int32_t>(0, FLAGS_stirling_dynamic_bpftrace_poll_timeout_ms));
}

bool DynamicBPFTraceConnector::DrainPerfBuffersOnce(bool from_worker) {
  {
    absl::MutexLock lock(&runtime_status_mu_);
    if (!runtime_status_.ok()) {
      return false;
    }
  }
  DCHECK_EQ(data_tables_.size(), 1U) << "Only one table is allowed per DynamicBPFTraceConnector.";
  data_table_ = data_tables_[0];
  if (data_table_ == nullptr) {
    return false;
  }
  events_handled_in_poll_ = 0;

  // This triggers callbacks for each BPFTrace printf event in the perf buffers.
  // Store data_table_ so the Handle function has the appropriate context.
  Status runtime_err = Status::OK();
  try {
    PollPerfBuffers();
    if (bpftrace_ != nullptr) {
      const uint64_t total_lost = bpftrace_->events_lost();
      if (total_lost > prev_events_lost_) {
        LOG(WARNING) << absl::Substitute(
            "BPFTrace perf buffer lost $0 event(s) on table '$1' (total_lost=$2, perf_rb_pages=$3)",
            total_lost - prev_events_lost_, table_name_, total_lost, bpftrace_->perf_rb_pages());
        prev_events_lost_ = total_lost;
      }
    }
  } catch (const std::exception& e) {
    data_table_ = nullptr;
    runtime_err = error::Internal("Dynamic BPFTrace tap '$0' runtime failure: $1", name_, e.what());
  } catch (...) {
    data_table_ = nullptr;
    runtime_err = error::Internal("Dynamic BPFTrace tap '$0' unknown runtime failure", name_);
  }
  data_table_ = nullptr;

  if (!runtime_err.ok()) {
    {
      absl::MutexLock lock(&runtime_status_mu_);
      runtime_status_ = runtime_err;
    }
    LOG(ERROR) << runtime_err.msg();
    if (from_worker) {
      if (bpftrace_ != nullptr) {
        bpftrace_->Stop();
      }
    } else {
      Status stop_status = Stop();
      LOG_IF(ERROR, !stop_status.ok()) << absl::Substitute(
          "Failed to stop dynamic BPFTrace tap '$0': $1", name_, stop_status.msg());
    }
    NotifyRuntimeFailure(runtime_err);
    return false;
  }
  return true;
}

void DynamicBPFTraceConnector::RunDedicatedWorker() {
  auto last_drain_time = std::chrono::steady_clock::now();
  auto last_summary_time = last_drain_time;
  auto next_push = last_drain_time + kPushPeriod;
  int64_t max_drain_gap_ms = 0;
  uint64_t polls_in_window = 0;
  uint64_t events_in_window = 0;
  uint64_t prev_summary_lost = perf_buffer_events_lost();

  while (!stopped()) {
    {
      absl::MutexLock lock(&worker_mu_);
      if (worker_stop_) {
        break;
      }
    }

    const int64_t gap_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - last_drain_time)
                               .count();
    max_drain_gap_ms = std::max(max_drain_gap_ms, gap_ms);

    if (!DrainPerfBuffersOnce(/*from_worker=*/true)) {
      break;
    }

    last_drain_time = std::chrono::steady_clock::now();
    ++polls_in_window;
    events_in_window += events_handled_in_poll_;

    const auto now = last_drain_time;
    if (data_tables_.size() == 1 && data_tables_[0] != nullptr &&
        (now >= next_push || events_handled_in_poll_ >= kBurstDrainEventsThreshold ||
         data_tables_[0]->Occupancy() > kBurstDrainEventsThreshold ||
         data_tables_[0]->OccupancyPct() >= 1.0)) {
      PushData(worker_push_cb_, worker_ready_cb_);
      next_push = std::chrono::steady_clock::now() + kPushPeriod;
    }

    if (now - last_summary_time >= std::chrono::minutes{1}) {
      const uint64_t cur_lost = perf_buffer_events_lost();
      const uint64_t lost_delta =
          cur_lost >= prev_summary_lost ? (cur_lost - prev_summary_lost) : cur_lost;
      LOG(INFO) << absl::Substitute(
          "DynamicBPFTrace worker 1m summary: table=$0 polls=$1 events=$2 max_drain_gap_ms=$3 "
          "lost_delta=$4",
          table_name_, polls_in_window, events_in_window, max_drain_gap_ms, lost_delta);
      polls_in_window = 0;
      events_in_window = 0;
      max_drain_gap_ms = 0;
      prev_summary_lost = cur_lost;
      last_summary_time = now;
    }

    if (events_handled_in_poll_ >= kBurstDrainEventsThreshold) {
      continue;
    }

    const int32_t wait_ms = std::max<int32_t>(1, FLAGS_stirling_dynamic_bpftrace_worker_period_ms);
    absl::MutexLock lock(&worker_mu_);
    worker_mu_.AwaitWithTimeout(absl::Condition(&worker_stop_), absl::Milliseconds(wait_ms));
  }

  if (runtime_status().ok() && worker_push_cb_ != nullptr && data_tables_.size() == 1 &&
      data_tables_[0] != nullptr) {
    PushData(worker_push_cb_, worker_ready_cb_);
  }
}

void DynamicBPFTraceConnector::TransferDataImpl(ConnectorContext* /* ctx */) {
  PX_UNUSED(DrainPerfBuffersOnce(/*from_worker=*/false));
}

namespace {

std::string ResolveInet(int af, const uint8_t* inet) {
  switch (af) {
    case AF_INET:
      return IPv4AddrToString(*reinterpret_cast<const struct in_addr*>(inet))
          .ValueOr("<Error decoding inet>");
    case AF_INET6:
      return IPv6AddrToString(*reinterpret_cast<const struct in6_addr*>(inet))
          .ValueOr("<Error decoding inet>");
      break;
  }

  // Shouldn't ever get here.
  return "<Error decoding inet>";
}

}  // namespace

bool DynamicBPFTraceConnector::ShouldThrottleEvent(uint64_t now_ns) {
  const int64_t max_per_min = FLAGS_stirling_dynamic_bpftrace_max_events_per_min;
  if (max_per_min <= 0) {
    return false;
  }
  if (rate_window_start_ns_ == 0 || now_ns < rate_window_start_ns_ ||
      (now_ns - rate_window_start_ns_) >= kRateWindowNS) {
    rate_window_start_ns_ = now_ns;
    events_in_window_ = 0;
  }
  if (events_in_window_ >= static_cast<uint64_t>(max_per_min)) {
    ++throttled_events_total_;
    events_throttled_counter_.Increment();
    return true;
  }
  ++events_in_window_;
  return false;
}

void DynamicBPFTraceConnector::HandleEvent(uint8_t* data) {
  HandleEventAt(data, CurrentSteadyTimeNS());
}

void DynamicBPFTraceConnector::HandleEventAt(uint8_t* data, uint64_t now_ns) {
  ++events_handled_in_poll_;
  if (ShouldThrottleEvent(now_ns)) {
    return;
  }
  DataTable::DynamicRecordBuilder r(data_table_);

  const auto& columns = table_schema_->Get().elements();

  int col = 0;
  for (size_t i = 0; i < output_fields_.size(); ++i) {
    const auto& field = output_fields_[i];
    const auto& column = columns[i];

    switch (field.type.type) {
      case bpftrace::Type::integer:

#define APPEND_INTEGER(int_type, expr)                                                  \
  {                                                                                     \
    auto val = *reinterpret_cast<int_type*>(expr);                                      \
    if (column.type() == types::DataType::TIME64NS) {                                   \
      r.Append(col, types::Time64NSValue(                                               \
                        ConvertToRealTime(bpftrace_->ConvertBPFTraceTimeToMono(val)))); \
    } else {                                                                            \
      r.Append(col, types::Int64Value(val));                                            \
    }                                                                                   \
  }

        switch (field.type.size()) {
          case 8:
            APPEND_INTEGER(uint64_t, data + field.offset);
            break;
          case 4:
            APPEND_INTEGER(uint32_t, data + field.offset);
            break;
          case 2:
            APPEND_INTEGER(uint16_t, data + field.offset);
            break;
          case 1:
            APPEND_INTEGER(uint8_t, data + field.offset);
            break;
          default:
            LOG(DFATAL) << absl::Substitute(
                "[DataTable: $0, col: $1] Invalid integer size: $2. Table is now inconsistent. "
                "This is a critical error.",
                name_, col, field.type.size());
            break;
        }
        break;
#undef APPEND_INTEGER
      case bpftrace::Type::string: {
        auto p = reinterpret_cast<char*>(data + field.offset);
        r.Append(col, types::StringValue(std::string(p, strnlen(p, field.type.size()))));
        break;
      }
      case bpftrace::Type::inet: {
        int64_t af = *reinterpret_cast<int64_t*>(data + field.offset);
        uint8_t* inet = reinterpret_cast<uint8_t*>(data + field.offset + 8);
        r.Append(col, types::StringValue(ResolveInet(af, inet)));
        break;
      }
      case bpftrace::Type::usym: {
        uint64_t addr = *reinterpret_cast<uint64_t*>(data + field.offset);
        uint64_t pid = *reinterpret_cast<uint64_t*>(data + field.offset + 8);
        r.Append(col, types::StringValue(bpftrace_->mutable_bpftrace()->resolve_usym(addr, pid)));
        break;
      }
      case bpftrace::Type::ksym: {
        uint64_t addr = *reinterpret_cast<uint64_t*>(data + field.offset);
        r.Append(col, types::StringValue(bpftrace_->mutable_bpftrace()->resolve_ksym(addr)));
        break;
      }
      case bpftrace::Type::username: {
        uint64_t addr = *reinterpret_cast<uint64_t*>(data + field.offset);
        r.Append(col, types::StringValue(bpftrace_->mutable_bpftrace()->resolve_uid(addr)));
        break;
      }
      case bpftrace::Type::probe: {
        uint64_t probe_id = *reinterpret_cast<uint64_t*>(data + field.offset);
        r.Append(col, types::StringValue(bpftrace_->mutable_bpftrace()->resolve_probe(probe_id)));
        break;
      }
      case bpftrace::Type::kstack: {
        uint64_t stackidpid = *reinterpret_cast<uint64_t*>(data + field.offset);
        bool ustack = false;
        auto& stack_type = field.type.stack_type;
        r.Append(col, types::StringValue(bpftrace_->mutable_bpftrace()->get_stack(
                          stackidpid, ustack, stack_type)));
        break;
      }
      case bpftrace::Type::ustack: {
        uint64_t stackidpid = *reinterpret_cast<uint64_t*>(data + field.offset);
        bool ustack = true;
        auto& stack_type = field.type.stack_type;
        r.Append(col, types::StringValue(bpftrace_->mutable_bpftrace()->get_stack(
                          stackidpid, ustack, stack_type)));
        break;
      }
      case bpftrace::Type::timestamp: {
        auto x = reinterpret_cast<bpftrace::AsyncEvent::Strftime*>(data + field.offset);
        r.Append(col, types::StringValue(bpftrace_->mutable_bpftrace()->resolve_timestamp(
                          x->strftime_id, x->nsecs_since_boot)));
        break;
      }
      case bpftrace::Type::pointer: {
        uint64_t p = *reinterpret_cast<uint64_t*>(data + field.offset);
        r.Append(col, types::Int64Value(p));
        break;
      }
      default:
        LOG(DFATAL) << absl::Substitute(
            "[DataTable: $0, col: $1] Invalid argument type $2. Table is now inconsistent. This is "
            "a critical error.",
            name_, col, magic_enum::enum_name(field.type.type));
    }

    ++col;
  }
}

}  // namespace stirling
}  // namespace px
