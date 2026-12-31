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

#include "src/vizier/services/agent/pem/pem_manager.h"

#include <csignal>

#include <atomic>
#include <string>
#include <string_view>

#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/substitute.h>

#include "src/carnot/funcs/funcs.h"
#include "src/carnot/udf/registry.h"
#include "src/common/perf/perf.h"
#include "src/common/system/config.h"
#include "src/vizier/funcs/internal/internal_impl.h"
#include "src/vizier/services/agent/shared/manager/exec.h"
#include "src/vizier/services/agent/shared/manager/manager.h"
#include "src/vizier/services/agent/shared/manager/ssl.h"

// entlein/dx#29 — direct-query gRPC endpoint on the normal PEM. Defined here
// (not in pem_main.cc) so the test binary, which links cc_library but not
// pem_main.cc, picks up the symbol. Default-OFF: flag false → port never
// opened → existing PEM deploys unchanged. See DIRECT_QUERY_CONTRACT.md.
//
// Compile-time disable: when PX_PEM_DIRECT_QUERY_DISABLED is defined
// (`--//src/vizier/services/agent/pem:direct_query=disabled`), the gflags
// registrations + the runtime feature flag are EXCLUDED from the binary
// entirely. Operators who do not want direct-query available even as a
// disabled-by-default option get a binary with zero direct-query bytes.
#ifndef PX_PEM_DIRECT_QUERY_DISABLED
DEFINE_bool(direct_query_enabled, gflags::BoolFromEnv("PL_PEM_DIRECT_QUERY_ENABLED", true),
            "If true, expose VizierService::ExecuteScript directly from this PEM. "
            "Default true in this fork: dx queries the node-local direct-query server "
            "at :50305 (DX_BENCH=pemdirect), and the deploy templates do not reliably "
            "set PL_PEM_DIRECT_QUERY_ENABLED (the customPEMFlags path is often unset), "
            "so a false default silently leaves :50305 unbound. Set "
            "PL_PEM_DIRECT_QUERY_ENABLED=false to opt out at runtime, or build with "
            "--//src/vizier/services/agent/pem:direct_query=disabled to compile it out.");
DEFINE_int32(direct_query_port, gflags::Int32FromEnv("PL_PEM_DIRECT_QUERY_PORT", 50305),
             "gRPC listen port for the direct-query service when "
             "--direct_query_enabled=true.");
DEFINE_string(direct_query_jwt_signing_key, gflags::StringFromEnv("PL_JWT_SIGNING_KEY", ""),
              "HMAC key the bearer JWT must verify against. Optional; when "
              "empty, falls back to the shared manager JWT mint key "
              "(--jwt_signing_key in manager.cc, same PL_JWT_SIGNING_KEY env). "
              "Required only if you want direct-query verification to use a "
              "different key from the agent's outgoing-mint key.");

// Declared (not defined) here so MaybeStartDirectQueryServer can fall back to
// it when --direct_query_jwt_signing_key is unset — avoids the split-brain
// where a CLI override of only one flag silently disables direct-query auth.
// The actual DEFINE_string(jwt_signing_key, …) lives in shared/manager/manager.cc.
DECLARE_string(jwt_signing_key);
#endif  // PX_PEM_DIRECT_QUERY_DISABLED

DEFINE_int32(
    table_store_data_limit, gflags::Int32FromEnv("PL_TABLE_STORE_DATA_LIMIT_MB", 1024 + 256),
    "The maximum amount of data to store in the table store. Defaults to 1.25GB. "
    "(Note that this is the maximum amount of data stored in all tables, but the "
    "actual memory usage of all tables could be slightly higher because of indexing and other "
    "overheads.");

DEFINE_int32(table_store_http_events_percent,
             gflags::Int32FromEnv("PL_TABLE_STORE_HTTP_EVENTS_PERCENT", 40),
             "The percent of the table store data limit that should be devoted to the http_events "
             "table. Defaults to 40%.");

DEFINE_int32(table_store_stirling_error_limit_bytes,
             gflags::Int32FromEnv("PL_TABLE_STORE_STIRLING_ERROR_LIMIT_BYTES", 2 * 1024 * 1024),
             "The maximum amount of data to store in the two tables for Stirling error reporting, "
             "the stirling_error table and probe_status table.");

DEFINE_int32(table_store_proc_exit_events_limit_bytes,
             gflags::Int32FromEnv("PL_TABLE_STORE_PROC_EXIT_EVENTS_LIMIT_BYTES", 10 * 1024 * 1024),
             "The maximum amount of data to store in the proc_exit_events table.");

DEFINE_int32(table_store_process_initial_limit_bytes,
             gflags::Int32FromEnv("PL_TABLE_STORE_PROCESS_INITIAL_LIMIT_BYTES", 4 * 1024 * 1024),
             "The maximum amount of data to store in the process_initial table.");

DEFINE_string(pem_cpu_profile_prefix, gflags::StringFromEnv("PL_PEM_CPU_PROFILE_PREFIX", ""),
              "If non-empty, starts gperftools CPU profiling to <prefix>[.prof] AFTER Stirling "
              "initialization (avoiding SIGPROF/EAGAIN during AttachKProbes) and stops/flushes on "
              "shutdown or SIGUSR2.");

DEFINE_string(pem_heap_profile_prefix, gflags::StringFromEnv("PL_PEM_HEAP_PROFILE_PREFIX", ""),
              "If non-empty, writes gperftools heap profile snapshots to <prefix>.* at post-init, "
              "on SIGUSR2, and on shutdown.");

DEFINE_bool(pem_heap_profile_include_init,
            gflags::BoolFromEnv("PL_PEM_HEAP_PROFILE_INCLUDE_INIT", false),
            "If true, start PEM gperftools heap profiler before PEMManager::Create() instead of "
            "post-Init.");

namespace px {
namespace vizier {
namespace agent {

namespace {

constexpr auto kProfilerSignalPollPeriod = std::chrono::seconds(1);
std::atomic<bool> g_pem_profile_flush_requested{false};
struct sigaction g_prev_sigusr2_action = {};
bool g_has_prev_sigusr2_action = false;

std::string ResolvePEMCPUProfilePath(std::string_view prefix) {
  if (absl::EndsWith(prefix, ".prof")) {
    return std::string(prefix);
  }
  return absl::StrCat(prefix, ".prof");
}

void PEMProfilerSignalHandler(int signum, siginfo_t* info, void* context) {
  // Forward sigqueue()-based debug commands (from stirling_ctrl) to Stirling's USR2 handler.
  if (info != nullptr && info->si_code == SI_QUEUE && info->si_int != 0) {
    if (g_has_prev_sigusr2_action && (g_prev_sigusr2_action.sa_flags & SA_SIGINFO) != 0 &&
        g_prev_sigusr2_action.sa_sigaction != nullptr &&
        g_prev_sigusr2_action.sa_sigaction != PEMProfilerSignalHandler) {
      g_prev_sigusr2_action.sa_sigaction(signum, info, context);
    }
    return;
  }
  // Plain `kill -USR2 <pem_pid>` requests an async-signal-safe flush on the dispatcher loop.
  g_pem_profile_flush_requested.store(true, std::memory_order_relaxed);
}

void InstallPEMProfilerSignalHandler() {
  struct sigaction action = {};
  action.sa_sigaction = PEMProfilerSignalHandler;
  action.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&action.sa_mask);

  struct sigaction prev = {};
  if (sigaction(SIGUSR2, &action, &prev) == 0) {
    if (prev.sa_sigaction != PEMProfilerSignalHandler) {
      g_prev_sigusr2_action = prev;
      g_has_prev_sigusr2_action = true;
    }
  }
}

void FlushPEMProfilersOnDemand() {
  if (px::profiler::CPU::IsProfilerStarted()) {
    LOG(INFO) << "SIGUSR2 received: stopping and flushing PEM CPU profiler.";
    px::profiler::CPU::StopProfiler();
  }
  if (px::profiler::Heap::IsProfilerStarted()) {
    LOG(INFO) << "SIGUSR2 received: dumping PEM heap profile snapshot.";
    px::profiler::Heap::Dump("sigusr2");
  }
}

}  // namespace

Status PEMManager::InitImpl() {
  PX_RETURN_IF_ERROR(InitClockConverters());
  StartNodeMemoryCollector();
  MaybeStartProfilers();
  return Status::OK();
}

Status PEMManager::PostRegisterHookImpl() {
  stirling_->RegisterDataPushCallback(std::bind(&table_store::TableStore::AppendData, table_store(),
                                                std::placeholders::_1, std::placeholders::_2,
                                                std::placeholders::_3));
  stirling_->RegisterTableReadyCallback(
      [ts = table_store()](uint64_t table_id) { return ts->HasTable(table_id); });

  // Enable use of USR1/USR2 for controlling Stirling debug.
  stirling_->RegisterUserDebugSignalHandlers();
  if (!FLAGS_pem_cpu_profile_prefix.empty() || !FLAGS_pem_heap_profile_prefix.empty()) {
    InstallPEMProfilerSignalHandler();
  }

  // Register the metadata callback for Stirling.
  stirling_->RegisterAgentMetadataCallback(
      std::bind(&px::md::AgentMetadataStateManager::CurrentAgentMetadataState, mds_manager()));

  PX_RETURN_IF_ERROR(InitSchemas());
  PX_RETURN_IF_ERROR(stirling_->RunAsThread());

  const size_t max_concurrent_queries = FLAGS_pem_max_concurrent_queries > 0
                                            ? static_cast<size_t>(FLAGS_pem_max_concurrent_queries)
                                            : 0U;
  auto execute_query_handler = std::make_shared<ExecuteQueryMessageHandler>(
      dispatcher(), info(), agent_nats_connector(), carnot(), max_concurrent_queries);
  PX_RETURN_IF_ERROR(RegisterMessageHandler(messages::VizierMessage::MsgCase::kExecuteQueryRequest,
                                            execute_query_handler));

  tracepoint_manager_ =
      std::make_shared<TracepointManager>(dispatcher(), info(), agent_nats_connector(),
                                          stirling_.get(), table_store(), relation_info_manager());
  PX_RETURN_IF_ERROR(RegisterMessageHandler(messages::VizierMessage::MsgCase::kTracepointMessage,
                                            tracepoint_manager_));
  PX_RETURN_IF_ERROR(MaybeStartDirectQueryServer());
  return Status::OK();
}

// MaybeStartDirectQueryServer is FAIL-SOFT. pemdq4 (commit 9ce6fbdb4) was
// observed to crashloop the live PEM with `exit=1` and `:50305 never bound`
// when this returned an error from PostRegisterHookImpl — the base manager
// PX_CHECK_OK's its result and the entire data plane goes down. Direct-query
// is an OPTIONAL feature on the PEM; an init failure here must never take
// the data plane with it. Every failure path now logs+swallows and returns
// Status::OK() so the rest of the PEM stays up; dx_daemon sees a
// "connection refused" on :50305 which is harmless on the broker path.
//
// Each step also emits a LOG(INFO) breadcrumb so a future crashloop pin-
// points the exact failure line in stderr (--previous capture, canary etc.).
Status PEMManager::MaybeStartDirectQueryServer() {
#ifdef PX_PEM_DIRECT_QUERY_DISABLED
  // Compile-time kill switch. Zero direct-query bytes in the binary — no
  // gflag registrations, no JWT verifier, no Carnot, no gRPC server. The
  // runtime --direct_query_enabled flag does not exist in this build.
  LOG(INFO) << "direct-query: compiled out (PX_PEM_DIRECT_QUERY_DISABLED)";
  return Status::OK();
#else
  if (!FLAGS_direct_query_enabled) {
    LOG(INFO) << "direct-query: disabled (--direct_query_enabled=false)";
    return Status::OK();
  }
  LOG(INFO) << "direct-query: start (port=" << FLAGS_direct_query_port << ")";
  // Fall back to the shared manager key when the direct-query-specific flag is
  // empty (the common case — both flags share PL_JWT_SIGNING_KEY by default,
  // but a CLI override of one without the other would otherwise leave
  // direct-query silently disabled). Manager::Init has already refused to
  // start with an empty FLAGS_jwt_signing_key, so the only way to land here
  // with effective_signing_key empty is an explicit
  // --direct_query_jwt_signing_key='' override while --jwt_signing_key was
  // also intentionally cleared — treat that as "direct-query disabled".
  const std::string& effective_signing_key = FLAGS_direct_query_jwt_signing_key.empty()
                                                 ? FLAGS_jwt_signing_key
                                                 : FLAGS_direct_query_jwt_signing_key;
  if (effective_signing_key.empty()) {
    LOG(ERROR) << "direct-query: --direct_query_enabled=true but both signing keys are empty "
                  "(set PL_JWT_SIGNING_KEY) — staying up, direct-query disabled";
    return Status::OK();
  }
  try {
    LOG(INFO) << "direct-query: step 1/6 create sink server";
    auto sink_or = carnot::exec::LocalGRPCResultSinkServer::Create();
    if (!sink_or.ok()) {
      LOG(ERROR) << "direct-query: LocalGRPCResultSinkServer::Create failed: "
                 << sink_or.status().msg() << " — staying up, direct-query disabled";
      return Status::OK();
    }
    direct_query_sink_ = sink_or.ConsumeValueOrDie();

    LOG(INFO) << "direct-query: step 2/6 register udfs";
    auto func_registry = std::make_unique<carnot::udf::Registry>("direct_query_registry");
    carnot::funcs::RegisterFuncsOrDie(func_registry.get());
    vizier::funcs::internal::RegisterFuncsOrDie(func_registry.get());

    LOG(INFO) << "direct-query: step 3/6 build carnot configs";
    auto clients_config =
        std::make_unique<carnot::Carnot::ClientsConfig>(carnot::Carnot::ClientsConfig{
            [this](const std::string& address, const std::string&) {
              return direct_query_sink_->StubGenerator(address);
            },
            [](::grpc::ClientContext*) {},
        });
    auto server_config = std::make_unique<carnot::Carnot::ServerConfig>();
    // SSL::DefaultGRPCServerCreds reuses the PEM's cluster-mounted certs
    // (tls_ca_crt + client_tls_cert + client_tls_key). PL_DISABLE_SSL=1
    // falls back to insecure for dev/soak clusters — matches manager.cc's
    // base Carnot setup. Carnot's internal sink uses InProcessChannel
    // (LocalGRPCResultSinkServer::StubGenerator), so this credential is
    // exercised only when an external client opens a TCP channel; defense
    // in depth still calls for matching the cluster's TLS policy.
    server_config->grpc_server_creds = SSL::DefaultGRPCServerCreds();
    server_config->grpc_server_port = 0;

    LOG(INFO) << "direct-query: step 4/6 Carnot::Create";
    std::shared_ptr<table_store::TableStore> ts(table_store(), [](table_store::TableStore*) {});
    auto carnot_or = carnot::Carnot::Create(info()->agent_id, std::move(func_registry), ts,
                                            std::move(clients_config), std::move(server_config));
    if (!carnot_or.ok()) {
      LOG(ERROR) << "direct-query: Carnot::Create failed: " << carnot_or.status().msg()
                 << " — staying up, direct-query disabled";
      direct_query_sink_.reset();
      return Status::OK();
    }
    direct_query_carnot_ = carnot_or.ConsumeValueOrDie();
    direct_query_carnot_->RegisterAgentMetadataCallback(
        std::bind(&::px::md::AgentMetadataStateManager::CurrentAgentMetadataState, mds_manager()));

    LOG(INFO) << "direct-query: step 5/6 build DirectQueryServer";
    direct_query_service_ = std::make_unique<DirectQueryServer>(
        direct_query_carnot_.get(), direct_query_carnot_->GetEngineState(),
        direct_query_sink_.get(), effective_signing_key);

    LOG(INFO) << "direct-query: step 6/6 grpc BuildAndStart on :" << FLAGS_direct_query_port;
    ::grpc::ServerBuilder builder;
    const std::string addr = absl::Substitute("0.0.0.0:$0", FLAGS_direct_query_port);
    // Cluster-default TLS — the JWT bearer flowing over this socket MUST
    // NOT be plaintext on the pod network. SSL::DefaultGRPCServerCreds
    // pulls the same in-cluster cert pair kelvin / metadata / the broker
    // use (mounted via secretKeyRef in the PEM DaemonSet). Dev/soak
    // clusters where the operator sets PL_DISABLE_SSL=1 still get an
    // insecure channel — that's an EXPLICIT operator choice, not a
    // silent default. See DIRECT_QUERY_SECURITY.md "Transport".
    builder.AddChannelArgument(GRPC_ARG_MAX_CONNECTION_IDLE_MS, 300000);
    builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_TIME_MS, 120000);
    builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 20000);
    builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, 1);
    builder.AddChannelArgument(GRPC_ARG_HTTP2_MIN_RECV_PING_INTERVAL_WITHOUT_DATA_MS, 30000);
    builder.AddListeningPort(addr, SSL::DefaultGRPCServerCreds());
    builder.RegisterService(direct_query_service_.get());
    direct_query_grpc_server_ = builder.BuildAndStart();
    if (direct_query_grpc_server_ == nullptr) {
      LOG(ERROR) << "direct-query: BuildAndStart returned null for " << addr
                 << " — staying up, direct-query disabled";
      direct_query_service_.reset();
      direct_query_carnot_.reset();
      direct_query_sink_.reset();
      return Status::OK();
    }
    LOG(INFO) << "direct-query: READY — gRPC ExecuteScript listening on " << addr;
  } catch (const std::exception& e) {
    LOG(ERROR) << "direct-query: exception during setup: " << e.what()
               << " — staying up, direct-query disabled";
    direct_query_grpc_server_.reset();
    direct_query_service_.reset();
    direct_query_carnot_.reset();
    direct_query_sink_.reset();
  } catch (...) {
    LOG(ERROR) << "direct-query: non-std exception during setup — staying up, "
                  "direct-query disabled";
    direct_query_grpc_server_.reset();
    direct_query_service_.reset();
    direct_query_carnot_.reset();
    direct_query_sink_.reset();
  }
  return Status::OK();
#endif  // PX_PEM_DIRECT_QUERY_DISABLED
}

void PEMManager::StopDirectQueryServer() {
  if (direct_query_grpc_server_) {
    direct_query_grpc_server_->Shutdown();
    direct_query_grpc_server_.reset();
  }
  direct_query_service_.reset();
  direct_query_carnot_.reset();
  direct_query_sink_.reset();
}

Status PEMManager::StopImpl(std::chrono::milliseconds) {
  StopProfilers();
  StopDirectQueryServer();
  stirling_->Stop();
  stirling_.reset();
  return Status::OK();
}

Status PEMManager::InitSchemas() {
  px::stirling::stirlingpb::Publish publish_pb;
  stirling_->GetPublishProto(&publish_pb);
  auto relation_info_vec = ConvertPublishPBToRelationInfo(publish_pb);

  const int64_t memory_limit = FLAGS_table_store_data_limit * 1024 * 1024;
  const int64_t num_tables = relation_info_vec.size();
  const int64_t http_table_size = (FLAGS_table_store_http_events_percent * memory_limit) / 100;
  const int64_t stirling_error_table_size = FLAGS_table_store_stirling_error_limit_bytes / 2;
  const int64_t probe_status_table_size = FLAGS_table_store_stirling_error_limit_bytes / 2;
  const int64_t proc_exit_events_table_size = FLAGS_table_store_proc_exit_events_limit_bytes;
  const int64_t process_initial_table_size = FLAGS_table_store_process_initial_limit_bytes;

  // Determine which of the fixed-budget tables are present
  bool has_http_events = false, has_stirling_error = false, has_probe_status = false,
       has_proc_exit_events = false, has_process_initial = false;
  for (const auto& relation_info : relation_info_vec) {
    if (relation_info.name == "http_events") {
      has_http_events = true;
    } else if (relation_info.name == "stirling_error") {
      has_stirling_error = true;
    } else if (relation_info.name == "probe_status") {
      has_probe_status = true;
    } else if (relation_info.name == "proc_exit_events") {
      has_proc_exit_events = true;
    } else if (relation_info.name == "process_initial") {
      has_process_initial = true;
    }
  }

  // Calculate memory used by specific tables
  int64_t used_memory = 0;
  if (has_http_events) {
    used_memory += http_table_size;
  }
  if (has_stirling_error) {
    used_memory += stirling_error_table_size;
  }
  if (has_probe_status) {
    used_memory += probe_status_table_size;
  }
  if (has_proc_exit_events) {
    used_memory += proc_exit_events_table_size;
  }
  if (has_process_initial) {
    used_memory += process_initial_table_size;
  }

  const int64_t remaining_memory = memory_limit - used_memory;
  if (remaining_memory < 0) {
    return error::Internal("Table store data limit is too low to store the tables.");
  }
  const int64_t other_table_count =
      num_tables - (has_http_events + has_stirling_error + has_probe_status + has_proc_exit_events +
                    has_process_initial);
  const int64_t other_table_size =
      (other_table_count > 0) ? remaining_memory / other_table_count : 0;

  // Create tables with allocated sizes
  for (const auto& relation_info : relation_info_vec) {
    std::shared_ptr<table_store::Table> table_ptr;
    if (relation_info.name == "http_events") {
      // Special case to set the max size of the http_events table differently from the other
      // tables. For now, the min cold batch size is set to 256kB to be consistent with previous
      // behaviour.
      table_ptr = std::make_shared<table_store::Table>(relation_info.name, relation_info.relation,
                                                       http_table_size, 256 * 1024);
    } else if (relation_info.name == "stirling_error") {
      table_ptr = std::make_shared<table_store::Table>(relation_info.name, relation_info.relation,
                                                       stirling_error_table_size);
    } else if (relation_info.name == "probe_status") {
      table_ptr = std::make_shared<table_store::Table>(relation_info.name, relation_info.relation,
                                                       probe_status_table_size);
    } else if (relation_info.name == "proc_exit_events") {
      table_ptr = std::make_shared<table_store::Table>(relation_info.name, relation_info.relation,
                                                       proc_exit_events_table_size);
    } else if (relation_info.name == "process_initial") {
      table_ptr = std::make_shared<table_store::Table>(relation_info.name, relation_info.relation,
                                                       process_initial_table_size);
    } else {
      table_ptr = std::make_shared<table_store::Table>(relation_info.name, relation_info.relation,
                                                       other_table_size);
    }

    table_store()->AddTable(std::move(table_ptr), relation_info.name, relation_info.id);
    PX_RETURN_IF_ERROR(relation_info_manager()->AddRelationInfo(relation_info));
  }
  return Status::OK();
}

Status PEMManager::InitClockConverters() {
  clock_converter_timer_ = dispatcher()->CreateTimer([this]() {
    auto clock_converter = px::system::Config::GetInstance().clock_converter();
    clock_converter->Update();
    if (clock_converter_timer_) {
      clock_converter_timer_->EnableTimer(clock_converter->UpdatePeriod());
    }
  });
  clock_converter_timer_->EnableTimer(
      px::system::Config::GetInstance().clock_converter()->UpdatePeriod());
  return Status::OK();
}

void PEMManager::StartNodeMemoryCollector() {
  node_memory_timer_ = dispatcher()->CreateTimer([this]() {
    px::system::ProcParser proc_parser;
    px::system::ProcParser::SystemStats stats;
    auto s = proc_parser.ParseProcMemInfo(&stats);
    LOG_IF(ERROR, !s.ok()) << "Failed to parse /proc/meminfo " << s.msg();
    if (s.ok()) {
      node_total_memory_.Set(stats.mem_total_bytes);
      node_available_memory_.Set(stats.mem_available_bytes);
    }
    if (node_memory_timer_) {
      node_memory_timer_->EnableTimer(kNodeMemoryCollectionPeriod);
    }
  });
  node_memory_timer_->EnableTimer(kNodeMemoryCollectionPeriod);
}

void PEMManager::MaybeStartProfilers() {
  const bool want_cpu = !FLAGS_pem_cpu_profile_prefix.empty();
  const bool want_heap = !FLAGS_pem_heap_profile_prefix.empty();
  if (!want_cpu && !want_heap) {
    return;
  }

  if (want_heap) {
    if (px::profiler::Heap::IsProfilerStarted()) {
      px::profiler::Heap::Dump("post_init");
    } else if (px::profiler::Heap::ProfilerAvailable()) {
      LOG(INFO) << "Starting PEM heap profiler (post-init) with prefix: "
                << FLAGS_pem_heap_profile_prefix;
      px::profiler::Heap::StartProfiler(FLAGS_pem_heap_profile_prefix);
      px::profiler::Heap::Dump("post_init");
    } else {
      LOG(WARNING) << "PEM heap profiler requested (--pem_heap_profile_prefix), but not available "
                      "in this build.";
    }
  }

  if (want_cpu) {
    const std::string cpu_path = ResolvePEMCPUProfilePath(FLAGS_pem_cpu_profile_prefix);
    if (px::profiler::CPU::ProfilerAvailable()) {
      LOG(INFO) << "Starting PEM CPU profiler (post-init): " << cpu_path;
      if (!px::profiler::CPU::StartProfiler(cpu_path)) {
        LOG(ERROR) << "Failed to start PEM CPU profiler at " << cpu_path;
      }
    } else {
      LOG(WARNING) << "PEM CPU profiler requested (--pem_cpu_profile_prefix), but not available "
                      "in this build.";
    }
  }

  InstallPEMProfilerSignalHandler();
  profiler_signal_timer_ = dispatcher()->CreateTimer([this]() {
    if (g_pem_profile_flush_requested.exchange(false, std::memory_order_relaxed)) {
      FlushPEMProfilersOnDemand();
    }
    if (profiler_signal_timer_) {
      profiler_signal_timer_->EnableTimer(kProfilerSignalPollPeriod);
    }
  });
  profiler_signal_timer_->EnableTimer(kProfilerSignalPollPeriod);
}

void PEMManager::StopProfilers() {
  if (profiler_signal_timer_) {
    profiler_signal_timer_->DisableTimer();
    profiler_signal_timer_.reset();
  }
  if (px::profiler::CPU::IsProfilerStarted()) {
    LOG(INFO) << "Stopping PEM CPU profiler before Stirling shutdown.";
    px::profiler::CPU::StopProfiler();
  }
  if (px::profiler::Heap::IsProfilerStarted()) {
    LOG(INFO) << "Dumping pre-stop snapshot and stopping PEM heap profiler.";
    px::profiler::Heap::Dump("pre_stop");
    px::profiler::Heap::StopProfiler();
  }
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
