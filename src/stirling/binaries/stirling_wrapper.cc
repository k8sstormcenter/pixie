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

#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <absl/base/internal/spinlock.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/strings/str_split.h>
#include <absl/strings/strip.h>
#include <google/protobuf/text_format.h>

#include "src/common/base/base.h"
#include "src/common/base/utils.h"
#include "src/common/fs/fs_wrapper.h"
#include "src/common/perf/profiler.h"
#include "src/common/signal/signal.h"
#include "src/common/system/proc_parser.h"
#include "src/stirling/core/output.h"
#include "src/stirling/core/pub_sub_manager.h"
#include "src/stirling/core/source_registry.h"
#include "src/stirling/source_connectors/dynamic_tracer/dynamic_tracing/dynamic_tracer.h"
#include "src/stirling/stirling.h"

#ifdef TCMALLOC
#include <gperftools/malloc_extension.h>
#endif

#ifdef PXL_SUPPORT
#include "src/carnot/planner/probes/tracepoint_generator.h"
#include "src/shared/tracepoint_translation/translation.h"
#endif

using ::px::ProcessStatsMonitor;

using ::px::Status;
using ::px::StatusOr;

using ::px::stirling::CreateSourceRegistryFromFlag;
using ::px::stirling::IndexPublication;
using ::px::stirling::SourceConnectorGroup;
using ::px::stirling::SourceRegistry;
using ::px::stirling::Stirling;
using ::px::stirling::ToString;
using ::px::stirling::stirlingpb::InfoClass;
using ::px::stirling::stirlingpb::Publish;
using ::px::types::ColumnWrapperRecordBatch;
using ::px::types::TabletID;

using DynamicTracepointDeployment =
    ::px::stirling::dynamic_tracing::ir::logical::TracepointDeployment;

DEFINE_string(trace, "",
              "Dynamic trace to deploy. Either (1) the path to a file containing PxL or IR trace "
              "spec, or (2) <path to object file>:<symbol_name> for full-function tracing.");
DEFINE_string(print_record_batches,
              "http_events,mysql_events,pgsql_events,redis_events,cql_events,dns_events,tls_events",
              "Comma-separated list of tables to print.");
DEFINE_bool(init_only, false, "If true, only runs the init phase and exits. For testing.");
DEFINE_int32(timeout_secs, -1,
             "If non-negative, only runs for the specified amount of time and exits.");
DEFINE_bool(color_output, true, "If true, output logs will use colors.");
DEFINE_bool(enable_cpu_profiler, false,
            "If true, gperftools CPU profiling is enabled after Stirling init completes.");
DEFINE_string(cpu_profile_prefix, "stirling_cpu",
              "Output file path or prefix (.prof appended if missing) for CPU profile.");
DEFINE_bool(enable_heap_profiler, false, "If true, heap profiling is enabled.");
DEFINE_string(heap_profile_prefix, "stirling_heap",
              "Output file prefix for gperftools heap profiles when --enable_heap_profiler is "
              "enabled.");
DEFINE_bool(heap_profile_include_init, false,
            "Start gperftools heap profiler before Stirling::Create() instead of post-Init.");
DEFINE_bool(print_memory_stats, false,
            "If true, prints structured /proc, smaps_rollup, tcmalloc, and BPF/perf_event memory "
            "telemetry at pre-init, post-init, and pre-stop, plus a PEM_KPI line at exit.");

// Put this in global space, so we can kill it in the signal handler.
Stirling* g_stirling = nullptr;
ProcessStatsMonitor* g_process_stats_monitor = nullptr;

namespace {

std::atomic<bool> g_finalized_telemetry{false};
std::atomic<bool> g_steady_stats_started{false};
std::chrono::steady_clock::time_point g_steady_start_time;
struct rusage g_steady_start_rusage = {};
double g_init_compile_cpu_sec = 0.0;

struct MemorySnapshot {
  int64_t vm_rss_bytes = 0;
  int64_t vm_hwm_bytes = 0;
  int64_t rss_anon_bytes = 0;
  int64_t rss_file_bytes = 0;
  int64_t rss_shmem_bytes = 0;
  size_t pss_bytes = 0;
  size_t tcmalloc_allocated_bytes = 0;
  size_t tcmalloc_heap_size_bytes = 0;
  size_t tcmalloc_pageheap_free_bytes = 0;
  size_t tcmalloc_pageheap_unmapped_bytes = 0;
  uint64_t bpf_map_memlock_bytes = 0;
  uint64_t perf_buffer_mmap_bytes = 0;
  int64_t bpf_map_fds = 0;
  int64_t bpf_prog_fds = 0;
  int64_t perf_event_fds = 0;
};

double BytesToMiB(uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }

double BytesToMiB(int64_t bytes) {
  return bytes > 0 ? static_cast<double>(bytes) / (1024.0 * 1024.0) : 0.0;
}

std::string ResolveCPUProfilePath(std::string_view prefix) {
  if (absl::EndsWith(prefix, ".prof")) {
    return std::string(prefix);
  }
  return absl::StrCat(prefix, ".prof");
}

double RUsageTotalSeconds(const struct rusage& start_u, const struct rusage& end_u) {
  auto to_sec = [](const struct timeval& tv) -> double {
    return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) * 1e-6;
  };
  const double u_sec = to_sec(end_u.ru_utime) - to_sec(start_u.ru_utime);
  const double s_sec = to_sec(end_u.ru_stime) - to_sec(start_u.ru_stime);
  const double total = u_sec + s_sec;
  return total > 0.0 ? total : 0.0;
}

double ComputeSteadyStateCPUPct() {
  if (!g_steady_stats_started.load()) {
    return 0.0;
  }
  const auto stop_time = std::chrono::steady_clock::now();
  const auto run_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(stop_time - g_steady_start_time).count();
  if (run_ns <= 0) {
    return 0.0;
  }
  struct rusage end_usage = {};
  if (getrusage(RUSAGE_SELF, &end_usage) != 0) {
    return 0.0;
  }
  const double total_ns = RUsageTotalSeconds(g_steady_start_rusage, end_usage) * 1e9;
  return total_ns > 0.0 ? (100.0 * total_ns / static_cast<double>(run_ns)) : 0.0;
}

uint64_t ReadFDInfoMemlockBytes(int fd) {
  std::ifstream ifs(absl::StrCat("/proc/self/fdinfo/", fd));
  if (!ifs) {
    return 0;
  }
  std::string line;
  while (std::getline(ifs, line)) {
    if (absl::StartsWith(line, "memlock:")) {
      std::string_view val = absl::StripAsciiWhitespace(absl::StripPrefix(line, "memlock:"));
      uint64_t bytes = 0;
      if (absl::SimpleAtoi(val, &bytes)) {
        return bytes;
      }
    }
  }
  return 0;
}

void PopulateSelfStatusFallback(MemorySnapshot* snap) {
  std::ifstream ifs("/proc/self/status");
  if (!ifs) {
    return;
  }
  std::string line;
  while (std::getline(ifs, line)) {
    std::vector<std::string_view> parts = absl::StrSplit(line, ':', absl::SkipWhitespace());
    if (parts.size() < 2) {
      continue;
    }
    std::string_view key = parts[0];
    std::string_view val = absl::StripAsciiWhitespace(parts[1]);
    if (!absl::EndsWith(val, " kB")) {
      continue;
    }
    int64_t kb = 0;
    if (!absl::SimpleAtoi(absl::StripAsciiWhitespace(absl::StripSuffix(val, " kB")), &kb)) {
      continue;
    }
    const int64_t bytes = kb * 1024;
    if (key == "VmRSS") {
      snap->vm_rss_bytes = bytes;
    } else if (key == "VmHWM") {
      snap->vm_hwm_bytes = bytes;
    } else if (key == "RssAnon") {
      snap->rss_anon_bytes = bytes;
    } else if (key == "RssFile") {
      snap->rss_file_bytes = bytes;
    } else if (key == "RssShmem") {
      snap->rss_shmem_bytes = bytes;
    }
  }
}

size_t ReadSelfPssFallback() {
  std::ifstream ifs("/proc/self/smaps_rollup");
  if (!ifs) {
    return 0;
  }
  std::string line;
  while (std::getline(ifs, line)) {
    if (absl::StartsWith(line, "Pss:")) {
      std::vector<std::string_view> toks = absl::StrSplit(line, ' ', absl::SkipWhitespace());
      size_t pss_kb = 0;
      if (toks.size() >= 2 && absl::SimpleAtoi(toks[1], &pss_kb)) {
        return pss_kb * 1024;
      }
    }
  }
  return 0;
}

MemorySnapshot CollectMemorySnapshot() {
  MemorySnapshot snap;
  const pid_t self_pid = getpid();
  px::system::ProcParser proc_parser;

  px::system::ProcParser::ProcessStatus proc_status;
  if (proc_parser.ParseProcPIDStatus(self_pid, &proc_status).ok()) {
    snap.vm_rss_bytes = proc_status.vm_rss_bytes;
    snap.vm_hwm_bytes = proc_status.vm_hwm_bytes;
    snap.rss_anon_bytes = proc_status.rss_anon_bytes;
    snap.rss_file_bytes = proc_status.rss_file_bytes;
    snap.rss_shmem_bytes = proc_status.rss_shmem_bytes;
  } else {
    PopulateSelfStatusFallback(&snap);
  }

  StatusOr<size_t> pss_or = proc_parser.ParseProcPIDPss(self_pid);
  if (pss_or.ok()) {
    snap.pss_bytes = pss_or.ValueOrDie();
  } else {
    snap.pss_bytes = ReadSelfPssFallback();
  }

#ifdef TCMALLOC
  auto* malloc_ext = MallocExtension::instance();
  if (malloc_ext != nullptr) {
    malloc_ext->GetNumericProperty("generic.current_allocated_bytes",
                                   &snap.tcmalloc_allocated_bytes);
    malloc_ext->GetNumericProperty("generic.heap_size", &snap.tcmalloc_heap_size_bytes);
    malloc_ext->GetNumericProperty("tcmalloc.pageheap_free_bytes",
                                   &snap.tcmalloc_pageheap_free_bytes);
    malloc_ext->GetNumericProperty("tcmalloc.pageheap_unmapped_bytes",
                                   &snap.tcmalloc_pageheap_unmapped_bytes);
  }
#endif

  std::vector<px::system::ProcParser::MapEntry> maps;
  if (proc_parser.ParseProcPIDMaps(self_pid, &maps).ok()) {
    for (const auto& entry : maps) {
      if (absl::StrContains(entry.pathname, "perf_event") ||
          absl::StrContains(entry.pathname, "bpf")) {
        if (entry.vmem_end > entry.vmem_start) {
          snap.perf_buffer_mmap_bytes += (entry.vmem_end - entry.vmem_start);
        }
      }
    }
  }

  std::error_code ec;
  for (const auto& dir_entry : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
    if (ec) {
      break;
    }
    int fd = -1;
    if (!absl::SimpleAtoi(dir_entry.path().filename().string(), &fd) || fd < 0) {
      continue;
    }
    auto link_or = px::fs::ReadSymlink(dir_entry.path());
    if (!link_or.ok()) {
      continue;
    }
    const std::string target = link_or.ValueOrDie().string();
    if (absl::StrContains(target, "bpf-map")) {
      ++snap.bpf_map_fds;
      snap.bpf_map_memlock_bytes += ReadFDInfoMemlockBytes(fd);
    } else if (absl::StrContains(target, "bpf-prog")) {
      ++snap.bpf_prog_fds;
    } else if (absl::StrContains(target, "perf_event")) {
      ++snap.perf_event_fds;
    }
  }

  return snap;
}

void PrintMemoryStats(std::string_view stage, const MemorySnapshot& snap) {
  LOG(INFO) << absl::StrFormat(
      "Memory stats [%s]: vm_rss_mib=%0.2f vm_hwm_mib=%0.2f rss_anon_mib=%0.2f "
      "rss_file_mib=%0.2f rss_shmem_mib=%0.2f pss_mib=%0.2f "
      "tcmalloc_allocated_mib=%0.2f tcmalloc_heap_size_mib=%0.2f "
      "tcmalloc_pageheap_free_mib=%0.2f tcmalloc_pageheap_unmapped_mib=%0.2f "
      "bpf_map_memlock_mib=%0.2f perf_buffer_mmap_mib=%0.2f "
      "bpf_map_fds=%d bpf_prog_fds=%d perf_event_fds=%d",
      stage, BytesToMiB(snap.vm_rss_bytes), BytesToMiB(snap.vm_hwm_bytes),
      BytesToMiB(snap.rss_anon_bytes), BytesToMiB(snap.rss_file_bytes),
      BytesToMiB(snap.rss_shmem_bytes), BytesToMiB(static_cast<uint64_t>(snap.pss_bytes)),
      BytesToMiB(static_cast<uint64_t>(snap.tcmalloc_allocated_bytes)),
      BytesToMiB(static_cast<uint64_t>(snap.tcmalloc_heap_size_bytes)),
      BytesToMiB(static_cast<uint64_t>(snap.tcmalloc_pageheap_free_bytes)),
      BytesToMiB(static_cast<uint64_t>(snap.tcmalloc_pageheap_unmapped_bytes)),
      BytesToMiB(snap.bpf_map_memlock_bytes), BytesToMiB(snap.perf_buffer_mmap_bytes),
      snap.bpf_map_fds, snap.bpf_prog_fds, snap.perf_event_fds);
}

void FinalizeProfilingAndStats() {
  if (g_finalized_telemetry.exchange(true)) {
    return;
  }

  if (FLAGS_enable_cpu_profiler && ::px::profiler::CPU::IsProfilerStarted()) {
    LOG(INFO) << "===== Stopping CPU profiler.";
    ::px::profiler::CPU::StopProfiler();
  }

  if (FLAGS_enable_heap_profiler && ::px::profiler::Heap::IsProfilerStarted()) {
    LOG(INFO) << "===== Dumping pre-stop heap snapshot and stopping heap profiler.";
    ::px::profiler::Heap::Dump("pre_stop");
    ::px::profiler::Heap::StopProfiler();
  }

  if (FLAGS_print_memory_stats) {
    const double cpu_pct = ComputeSteadyStateCPUPct();
    const MemorySnapshot snap = CollectMemorySnapshot();
    PrintMemoryStats("pre_stop", snap);
    LOG(INFO) << absl::StrFormat(
        "PEM_KPI: pem_cpu_pct=%0.2f init_compile_cpu_sec=%0.2f pem_rss_mib=%0.2f "
        "rss_hwm_mib=%0.2f pss_mib=%0.2f heap_alloc_mib=%0.2f heap_free_mib=%0.2f "
        "bpf_map_bytes_mib=%0.2f perf_buffer_bytes_mib=%0.2f",
        cpu_pct, g_init_compile_cpu_sec, BytesToMiB(snap.vm_rss_bytes),
        BytesToMiB(snap.vm_hwm_bytes), BytesToMiB(static_cast<uint64_t>(snap.pss_bytes)),
        BytesToMiB(static_cast<uint64_t>(snap.tcmalloc_allocated_bytes)),
        BytesToMiB(static_cast<uint64_t>(snap.tcmalloc_pageheap_free_bytes)),
        BytesToMiB(snap.bpf_map_memlock_bytes), BytesToMiB(snap.perf_buffer_mmap_bytes));
  }
}

}  // namespace

//-----------------------------------------------------------------------------
// Callback/Printing Code
//-----------------------------------------------------------------------------

absl::flat_hash_set<std::string> g_table_print_enables;

absl::flat_hash_map<uint64_t, InfoClass> g_table_info_map;
absl::base_internal::SpinLock g_callback_state_lock;

Status StirlingWrapperCallback(uint64_t table_id, TabletID /* tablet_id */,
                               std::unique_ptr<ColumnWrapperRecordBatch> record_batch) {
  absl::base_internal::SpinLockHolder lock(&g_callback_state_lock);

  // Find the table info from the publications.
  auto iter = g_table_info_map.find(table_id);
  if (iter == g_table_info_map.end()) {
    return px::error::Internal("Encountered unknown table id $0", table_id);
  }
  const InfoClass& table_info = iter->second;

  if (g_table_print_enables.contains(table_info.schema().name())) {
    // Only output enabled tables (lookup by name).
    std::cout << ToString(table_info.schema().name(), table_info.schema(), *record_batch);
  }

  return Status::OK();
}

//-----------------------------------------------------------------------------
// Signal Handling Code
//-----------------------------------------------------------------------------

// This signal handler is meant for graceful termination.
void TerminationHandler(int signum) {
  std::cerr << "\n\nStopping, might take a few seconds ..." << std::endl;
  FinalizeProfilingAndStats();

  // Important to call Stop(), because it releases BPF resources,
  // which would otherwise leak.
  if (g_stirling != nullptr) {
    g_stirling->Stop();
  }

  if (g_process_stats_monitor != nullptr) {
    g_process_stats_monitor->PrintCPUTime();
  }
  exit(signum);
}

// DeathHandler is meant for fatal errors (like seg-faults),
// where no graceful termination is performed.
class DeathHandler : public px::FatalErrorHandlerInterface {
 public:
  DeathHandler() = default;
  void OnFatalError() const override {}
};

std::unique_ptr<px::SignalAction> g_signal_action;

//-----------------------------------------------------------------------------
// DynamicTracing Specific Code
//-----------------------------------------------------------------------------

enum class TracepointFormat { kUnknown, kIR, kPXL };

struct TraceProgram {
  std::string text;
  TracepointFormat format = TracepointFormat::kUnknown;
};

constexpr std::string_view kFunctionTraceTemplate = R"(
deployment_spec {
  path: "$0"
}
tracepoints {
  program {
    probes {
      name: "probe0"
      tracepoint {
        symbol: "$1"
        type: LOGICAL
      }
    }
  }
}
)";

// Get dynamic tracing program from either flags or environment variable.
std::optional<TraceProgram> GetTraceProgram() {
  std::string env_tracepoint(gflags::StringFromEnv("STIRLING_AUTO_TRACE", ""));

  if (!env_tracepoint.empty() && !FLAGS_trace.empty()) {
    LOG(WARNING)
        << "Trace specified through flags and environment variable. Flags take precedence.";
  }

  if (!FLAGS_trace.empty()) {
    TraceProgram trace_program;
    if (absl::StrContains(FLAGS_trace, ":")) {
      std::vector<std::string_view> split = absl::StrSplit(FLAGS_trace, ":");
      if (split.size() > 2) {
        LOG(ERROR) << "Inline tracing should be of the format <path to object file>:<symbol_name>";
        exit(1);
      }
      trace_program.format = TracepointFormat::kIR;
      trace_program.text = absl::Substitute(kFunctionTraceTemplate, split[0], split[1]);
    } else {
      trace_program.format =
          (absl::EndsWith(FLAGS_trace, ".pxl")) ? TracepointFormat::kPXL : TracepointFormat::kIR;
      PX_ASSIGN_OR_EXIT(trace_program.text, px::ReadFileToString(FLAGS_trace));
    }
    return trace_program;
  }

  if (!env_tracepoint.empty()) {
    TraceProgram trace_program;
    trace_program.format = TracepointFormat::kPXL;
    trace_program.text = std::move(env_tracepoint);
    return trace_program;
  }

  return std::nullopt;
}

StatusOr<Publish> DeployTrace(Stirling* stirling, TraceProgram trace_program_str) {
  std::unique_ptr<DynamicTracepointDeployment> trace_program;

  if (trace_program_str.format == TracepointFormat::kPXL) {
#ifdef PXL_SUPPORT
    PX_ASSIGN_OR_RETURN(auto compiled_tracepoint,
                        px::carnot::planner::compiler::CompileTracepoint(trace_program_str.text));
    LOG(INFO) << compiled_tracepoint.DebugString();
    trace_program = std::make_unique<DynamicTracepointDeployment>();
    ::px::tracepoint::ConvertPlannerTracepointToStirlingTracepoint(compiled_tracepoint,
                                                                   trace_program.get());
#else
    return px::error::Internal(
        "Cannot deploy tracepoint. stirling_wrapper was not built with PxL support.");
#endif
  } else {
    trace_program = std::make_unique<DynamicTracepointDeployment>();
    bool success =
        google::protobuf::TextFormat::ParseFromString(trace_program_str.text, trace_program.get());
    if (!success) {
      return px::error::Internal("Unable to parse trace file");
    }
  }

  // Automatically enable printing of this table.
  for (const auto& tracepoint : trace_program->tracepoints()) {
    g_table_print_enables.insert(tracepoint.table_name());
  }

  sole::uuid trace_id = sole::uuid4();

  stirling->RegisterTracepoint(trace_id, std::move(trace_program));

  StatusOr<Publish> s;
  do {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    s = stirling->GetTracepointInfo(trace_id);
  } while (!s.ok() && s.code() == px::statuspb::Code::RESOURCE_UNAVAILABLE);

  return s;
}

//-----------------------------------------------------------------------------
// Main
//-----------------------------------------------------------------------------

int main(int argc, char** argv) {
  // Register signal handlers to gracefully clean-up on exit.
  signal(SIGINT, TerminationHandler);
  signal(SIGQUIT, TerminationHandler);
  signal(SIGTERM, TerminationHandler);
  signal(SIGHUP, TerminationHandler);

  // This handles fatal (non-graceful) errors.
  g_signal_action = std::make_unique<px::SignalAction>();
  DeathHandler err_handler;
  g_signal_action->RegisterFatalErrorHandler(err_handler);

  px::EnvironmentGuard env_guard(&argc, argv);
  // Override the default coloring set by the environment. This is useful for tests.
  FLAGS_colorlogtostderr = FLAGS_color_output;

  if (FLAGS_enable_heap_profiler && FLAGS_heap_profile_include_init) {
    if (::px::profiler::Heap::ProfilerAvailable()) {
      LOG(INFO) << "===== Enabling heap profiler (pre-init) with prefix: "
                << FLAGS_heap_profile_prefix;
      ::px::profiler::Heap::StartProfiler(FLAGS_heap_profile_prefix);
    } else {
      LOG(WARNING)
          << "Heap profiler requested (--enable_heap_profiler), but not available in this build.";
    }
  }

  LOG(INFO) << "Stirling Wrapper PID: " << getpid();

  if (!FLAGS_trace.empty()) {
    // In dynamic tracing mode, don't load any other sources.
    // Presumably, user only wants their dynamic trace.
    LOG(INFO) << "Dynamic Trace provided. All other data sources will be disabled.";
    FLAGS_stirling_sources = "";
  }

  if (!FLAGS_print_record_batches.empty()) {
    // Controls which tables are dumped to STDOUT in stirling_wrapper.
    g_table_print_enables = absl::StrSplit(FLAGS_print_record_batches, ",", absl::SkipWhitespace());
  }

  if (FLAGS_print_memory_stats) {
    PrintMemoryStats("pre_init", CollectMemorySnapshot());
  }

  struct rusage init_start_rusage = {};
  getrusage(RUSAGE_SELF, &init_start_rusage);

  // Make Stirling.
  std::unique_ptr<Stirling> stirling = Stirling::Create(CreateSourceRegistryFromFlag());
  g_stirling = stirling.get();

  struct rusage init_end_rusage = {};
  if (getrusage(RUSAGE_SELF, &init_end_rusage) == 0) {
    g_init_compile_cpu_sec = RUsageTotalSeconds(init_start_rusage, init_end_rusage);
    LOG(INFO) << absl::StrFormat("Stirling Init BCC/LLVM compile CPU time: %0.2fs",
                                 g_init_compile_cpu_sec);
  }

  // Enable use of USR1/USR2 for controlling debug.
  stirling->RegisterUserDebugSignalHandlers();

  // Get a publish proto message to subscribe from.
  Publish publication;
  stirling->GetPublishProto(&publication);
  IndexPublication(publication, &g_table_info_map);

  // Set a callback function that outputs the pushed records.
  stirling->RegisterDataPushCallback(StirlingWrapperCallback);

  if (FLAGS_print_memory_stats) {
    PrintMemoryStats("post_init", CollectMemorySnapshot());
  }

  if (FLAGS_enable_heap_profiler && ::px::profiler::Heap::IsProfilerStarted()) {
    LOG(INFO) << "===== Dumping post-init heap snapshot.";
    ::px::profiler::Heap::Dump("post_init");
  }

  if (FLAGS_init_only) {
    if (FLAGS_enable_heap_profiler && !::px::profiler::Heap::IsProfilerStarted() &&
        ::px::profiler::Heap::ProfilerAvailable()) {
      ::px::profiler::Heap::StartProfiler(FLAGS_heap_profile_prefix);
      ::px::profiler::Heap::Dump("post_init");
    }
    LOG(INFO) << "Exiting after init.";
    FinalizeProfilingAndStats();
    return 0;
  }

  // Start measuring process stats after init.
  ProcessStatsMonitor process_stats_monitor;
  g_process_stats_monitor = &process_stats_monitor;

  // Run Data Collector.
  std::thread run_thread = std::thread(&Stirling::Run, stirling.get());

  // Wait until thread starts.
  PX_CHECK_OK(stirling->WaitUntilRunning(/* timeout */ std::chrono::seconds(5)));

  std::optional<TraceProgram> trace_program = GetTraceProgram();

  if (trace_program.has_value()) {
    LOG(INFO) << "Received trace spec:\n" << trace_program.value().text;

    // Dynamic traces are sources that are enabled while Stirling is running.
    // Deploy after a brief delay to emulate how it would be used in a PEM environment.
    // Could also consider removing this altogether.
    std::this_thread::sleep_for(std::chrono::seconds(1));

    StatusOr<Publish> trace_pub_status = DeployTrace(stirling.get(), trace_program.value());
    if (!trace_pub_status.ok()) {
      LOG(ERROR) << "Failed to deploy dynamic trace:\n"
                 << trace_pub_status.status().ToProto().DebugString();
    } else {
      LOG(INFO) << "Successfully deployed dynamic trace!";

      // Get the publication, and add it to the index so it can be printed by
      // StirlingWrapperCallback.
      Publish& trace_pub = trace_pub_status.ValueOrDie();
      {
        absl::base_internal::SpinLockHolder lock(&g_callback_state_lock);
        IndexPublication(trace_pub, &g_table_info_map);
      }
    }
  }

  // Snapshot post-Init steady-state CPU baseline immediately after Stirling is running (and any
  // dynamic trace compile/attach has finished) so BCC/Clang JIT CPU is excluded from pem_cpu_pct.
  g_steady_start_time = std::chrono::steady_clock::now();
  getrusage(RUSAGE_SELF, &g_steady_start_rusage);
  g_steady_stats_started.store(true);

  // Start Heap profiler post-Init by default so gperftools MallocHook + GetStackTrace() does not
  // intercept millions of Clang/LLVM AST/IR allocations during BCC compilation in QEMU TCG.
  if (FLAGS_enable_heap_profiler && !FLAGS_heap_profile_include_init &&
      !::px::profiler::Heap::IsProfilerStarted()) {
    if (::px::profiler::Heap::ProfilerAvailable()) {
      LOG(INFO) << "===== Enabling heap profiler (post-init) with prefix: "
                << FLAGS_heap_profile_prefix;
      ::px::profiler::Heap::StartProfiler(FLAGS_heap_profile_prefix);
      ::px::profiler::Heap::Dump("post_init");
    } else {
      LOG(WARNING)
          << "Heap profiler requested (--enable_heap_profiler), but not available in this build.";
    }
  }

  // Start CPU profiler ONLY AFTER Stirling::Create() (Init / AttachKProbes) and any dynamic
  // tracepoint attachments have completed so SIGPROF never interrupts perf_event_open/ioctl with
  // EAGAIN.
  if (FLAGS_enable_cpu_profiler) {
    const std::string cpu_profile_path = ResolveCPUProfilePath(FLAGS_cpu_profile_prefix);
    if (::px::profiler::CPU::ProfilerAvailable()) {
      LOG(INFO) << "===== Enabling CPU profiler (post-init): " << cpu_profile_path;
      CHECK(::px::profiler::CPU::StartProfiler(cpu_profile_path))
          << "Failed to start CPU profiler at " << cpu_profile_path;
    } else {
      LOG(WARNING)
          << "CPU profiler requested (--enable_cpu_profiler), but not available in this build.";
    }
  }

  if (FLAGS_timeout_secs >= 0) {
    // Run for the specified amount of time, then terminate.
    LOG(INFO) << absl::Substitute("Running for $0 seconds.", FLAGS_timeout_secs);
    std::this_thread::sleep_for(std::chrono::seconds(FLAGS_timeout_secs));
    FinalizeProfilingAndStats();
    stirling->Stop();
  }

  // Wait for the thread to return.
  // This should never happen unless --timeout_secs is specified.
  run_thread.join();
  FinalizeProfilingAndStats();

  // Another model of how to run Stirling:
  // stirling->RunAsThread();
  // stirling->WaitForThreadJoin();

  return 0;
}
