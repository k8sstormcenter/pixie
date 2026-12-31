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

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_split.h>
#include <absl/strings/substitute.h>

#include "src/carnot/funcs/funcs.h"
#include "src/carnot/planner/compiler/compiler.h"
#include "src/carnot/planner/dynamic_tracing/ir/logicalpb/logical.pb.h"
#include "src/carnot/udf/registry.h"
#include "src/common/base/file.h"
#include "src/common/perf/perf.h"
#include "src/common/system/config.h"
#include "src/shared/tracepoint_translation/translation.h"
#include "src/stirling/source_connectors/dynamic_tracer/dynamic_tracing/ir/logicalpb/logical.pb.h"
#include "src/vizier/funcs/funcs.h"
#include "src/vizier/services/agent/shared/manager/exec.h"
#include "src/vizier/services/agent/shared/manager/manager.h"
#include "src/vizier/services/agent/shared/manager/ssl.h"

#ifndef PX_PEM_DIRECT_QUERY_DISABLED
DEFINE_bool(direct_query_enabled, gflags::BoolFromEnv("PL_PEM_DIRECT_QUERY_ENABLED", true),
            "If true, expose VizierService::ExecuteScript directly from this PEM.");
DEFINE_int32(direct_query_port, gflags::Int32FromEnv("PL_PEM_DIRECT_QUERY_PORT", 50305),
             "gRPC listen port for the direct-query service when --direct_query_enabled=true.");
DEFINE_string(direct_query_bind_address,
              gflags::StringFromEnv("PL_PEM_DIRECT_QUERY_BIND_ADDRESS", "0.0.0.0"),
              "Bind address for the direct-query gRPC server (IP such as 0.0.0.0 / 127.0.0.1, or "
              "unix:///path).");
DEFINE_bool(direct_query_allow_mutations,
            gflags::BoolFromEnv("PL_PEM_DIRECT_QUERY_ALLOW_MUTATIONS", false),
            "Allow dynamic tracepoint mutations on the direct-query server (forced true when "
            "--standalone_pem is enabled).");
DEFINE_string(direct_query_jwt_signing_key, gflags::StringFromEnv("PL_JWT_SIGNING_KEY", ""),
              "HMAC key the bearer JWT must verify against for HS256 service tokens.");
DEFINE_string(direct_query_jwks_file,
              gflags::StringFromEnv("PL_PEM_DIRECT_QUERY_JWKS_FILE", "/tmp/px-jwks.json"),
              "Path to OIDC JWKS JSON file for RS256/ES256 Kubernetes service account tokens.");
DEFINE_string(direct_query_expected_audience,
              gflags::StringFromEnv("PL_PEM_DIRECT_QUERY_AUDIENCE", "px-soc"),
              "Expected JWT audience claim for RS256/ES256 bound service account tokens.");
DEFINE_string(direct_query_allowed_subjects,
              gflags::StringFromEnv("PL_PEM_DIRECT_QUERY_ALLOWED_SUBJECTS", ""),
              "Comma-separated list of allowed JWT subject claims for RS256/ES256 tokens.");

DECLARE_string(jwt_signing_key);
#endif  // PX_PEM_DIRECT_QUERY_DISABLED

DEFINE_string(pem_startup_tracepoints_dir,
              gflags::StringFromEnv("PL_PEM_STARTUP_TRACEPOINTS_DIR", ""),
              "Optional directory of *.pxl tracepoint scripts to compile and deploy at startup.");
DEFINE_int32(pem_startup_tracepoints_timeout_s,
             gflags::Int32FromEnv("PL_PEM_STARTUP_TRACEPOINTS_TIMEOUT_S", 30),
             "Maximum seconds to wait for startup tracepoints to finish deploying.");
DEFINE_int32(pem_http_health_port, gflags::Int32FromEnv("PL_PEM_HTTP_HEALTH_PORT", 8090),
             "HTTP port for /healthz and /readyz endpoints (0 disables).");
DEFINE_string(pem_http_health_bind_address,
              gflags::StringFromEnv("PL_PEM_HTTP_HEALTH_BIND_ADDRESS", "0.0.0.0"),
              "Bind address for the PEM HTTP health server.");
DEFINE_string(pem_k8s_sync_bin, gflags::StringFromEnv("PL_PEM_K8S_SYNC_BIN", "/px/pem_k8s_sync"),
              "Path to the pem_k8s_sync helper binary.");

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

constexpr uint32_t kMaxK8sSyncFrameBytes = 64 * 1024 * 1024;

bool ReadExactBytes(int fd, uint8_t* dst, size_t len) {
  size_t offset = 0;
  while (offset < len) {
    const ssize_t n = ::read(fd, dst + offset, len - offset);
    if (n == 0) {
      return false;
    }
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    offset += static_cast<size_t>(n);
  }
  return true;
}

void WriteHttpResponse(int fd, std::string_view resp) {
  size_t offset = 0;
  while (offset < resp.size()) {
    const ssize_t n = ::send(fd, resp.data() + offset, resp.size() - offset, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    offset += static_cast<size_t>(n);
  }
}

std::string DirectQueryJwksOutPath() {
#ifndef PX_PEM_DIRECT_QUERY_DISABLED
  return FLAGS_direct_query_jwks_file;
#else
  return "";
#endif
}

}  // namespace

PEMManager::~PEMManager() {
  StopDirectQueryServer();
  StopK8sSync();
  StopHttpHealthServer();
}

Status PEMManager::InitImpl() {
  StartHttpHealthServer();
  if (!FLAGS_standalone_pem) {
    StartK8sSync(/*jwks_only=*/true);
  }
  PX_RETURN_IF_ERROR(InitClockConverters());
  StartNodeMemoryCollector();
  MaybeStartProfilers();
  return Status::OK();
}

Status PEMManager::PostRegisterHookImpl() {
  if (FLAGS_standalone_pem) {
    StartK8sSync(/*jwks_only=*/false);
  }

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

  stirling_->RegisterProcessParentCallback(
      std::bind(&px::md::AgentMetadataStateManager::AddProcessParent, mds_manager(),
                std::placeholders::_1, std::placeholders::_2));

  stirling_->RegisterProcessCgroupCallback(
      std::bind(&px::md::AgentMetadataStateManager::AddProcessCgroup, mds_manager(),
                std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));

  PX_RETURN_IF_ERROR(InitSchemas());
  PX_RETURN_IF_ERROR(stirling_->RunAsThread());
  auto stirling_wait_s = stirling_->WaitUntilRunning(std::chrono::seconds(30));
  if (!stirling_wait_s.ok()) {
    LOG(WARNING) << "Stirling did not reach running state within 30s: " << stirling_wait_s.msg();
  }

  if (!FLAGS_standalone_pem && carnot() != nullptr) {
    // clang-format off
    const size_t max_concurrent_queries =
        FLAGS_pem_max_concurrent_queries > 0
            ? static_cast<size_t>(FLAGS_pem_max_concurrent_queries)
            : 0U;
    auto execute_query_handler = std::make_shared<ExecuteQueryMessageHandler>(
        dispatcher(), info(), agent_nats_connector(), carnot(), max_concurrent_queries);
    PX_RETURN_IF_ERROR(RegisterMessageHandler(
        messages::VizierMessage::MsgCase::kExecuteQueryRequest, execute_query_handler));
  }

  tracepoint_manager_ =
      std::make_shared<TracepointManager>(dispatcher(), info(), agent_nats_connector(),
                                          stirling_.get(), table_store(), relation_info_manager());
  if (!FLAGS_standalone_pem) {
    PX_RETURN_IF_ERROR(RegisterMessageHandler(messages::VizierMessage::MsgCase::kTracepointMessage,
                                              tracepoint_manager_));
  }

  PX_RETURN_IF_ERROR(MaybeStartDirectQueryServer());
  LoadStartupTracepoints();
  ready_.store(true, std::memory_order_release);
  return Status::OK();
}

void PEMManager::StartHttpHealthServer() {
  if (FLAGS_pem_http_health_port <= 0 || health_listen_fd_ >= 0) {
    return;
  }

  if (::pipe2(health_stop_pipe_, O_CLOEXEC | O_NONBLOCK) != 0) {
    LOG(WARNING) << "Failed to create HTTP health shutdown pipe: " << std::strerror(errno);
    return;
  }

  int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    LOG(WARNING) << "Failed to create HTTP health socket: " << std::strerror(errno);
    ::close(health_stop_pipe_[0]);
    ::close(health_stop_pipe_[1]);
    health_stop_pipe_[0] = -1;
    health_stop_pipe_[1] = -1;
    return;
  }

  int reuse = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(FLAGS_pem_http_health_port));
  if (::inet_pton(AF_INET, FLAGS_pem_http_health_bind_address.c_str(), &addr.sin_addr) != 1) {
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
  }

  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 16) != 0) {
    LOG(WARNING) << "Failed to bind/listen HTTP health server on "
                 << FLAGS_pem_http_health_bind_address << ":" << FLAGS_pem_http_health_port << ": "
                 << std::strerror(errno);
    ::close(fd);
    ::close(health_stop_pipe_[0]);
    ::close(health_stop_pipe_[1]);
    health_stop_pipe_[0] = -1;
    health_stop_pipe_[1] = -1;
    return;
  }

  health_listen_fd_ = fd;
  LOG(INFO) << "HTTP health server listening on " << FLAGS_pem_http_health_bind_address << ":"
            << FLAGS_pem_http_health_port;

  health_thread_ = std::thread([this]() {
    constexpr std::string_view kOkResp =
        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\nConnection: "
        "close\r\n\r\nok";
    constexpr std::string_view kNotReadyResp =
        "HTTP/1.1 503 Service Unavailable\r\nContent-Type: text/plain\r\nContent-Length: "
        "9\r\nConnection: close\r\n\r\nnot ready";
    constexpr std::string_view kNotFoundResp =
        "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nContent-Length: 9\r\nConnection: "
        "close\r\n\r\nnot found";

    while (true) {
      pollfd pfds[2];
      pfds[0].fd = health_listen_fd_;
      pfds[0].events = POLLIN;
      pfds[0].revents = 0;
      pfds[1].fd = health_stop_pipe_[0];
      pfds[1].events = POLLIN;
      pfds[1].revents = 0;

      const int rc = ::poll(pfds, 2, -1);
      if (rc < 0) {
        if (errno == EINTR) {
          continue;
        }
        break;
      }
      if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
        break;
      }
      if (!(pfds[0].revents & POLLIN)) {
        continue;
      }

      const int client_fd = ::accept4(health_listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
      if (client_fd < 0) {
        if (errno == EINTR) {
          continue;
        }
        continue;
      }

      timeval tv{};
      tv.tv_sec = 1;
      tv.tv_usec = 0;
      (void)::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      (void)::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

      char buf[1024];
      const ssize_t n = ::recv(client_fd, buf, sizeof(buf) - 1, 0);
      if (n > 0) {
        buf[n] = '\0';
        std::string_view req(buf, static_cast<size_t>(n));
        const size_t line_end = req.find("\r\n");
        std::string_view req_line =
            (line_end == std::string_view::npos) ? req : req.substr(0, line_end);
        std::vector<absl::string_view> tokens =
            absl::StrSplit(req_line, ' ', absl::SkipEmpty());
        absl::string_view path = tokens.size() >= 2 ? tokens[1] : "";
        const size_t qpos = path.find('?');
        if (qpos != absl::string_view::npos) {
          path = path.substr(0, qpos);
        }

        if (path == "/healthz") {
          WriteHttpResponse(client_fd, kOkResp);
        } else if (path == "/readyz") {
          WriteHttpResponse(client_fd,
                            ready_.load(std::memory_order_acquire) ? kOkResp : kNotReadyResp);
        } else {
          WriteHttpResponse(client_fd, kNotFoundResp);
        }
      }
      ::close(client_fd);
    }
  });
}

void PEMManager::StopHttpHealthServer() {
  if (health_stop_pipe_[1] >= 0) {
    const char wake = 'x';
    const ssize_t ignored = ::write(health_stop_pipe_[1], &wake, 1);
    PX_UNUSED(ignored);
  }
  if (health_thread_.joinable()) {
    health_thread_.join();
  }
  if (health_listen_fd_ >= 0) {
    ::close(health_listen_fd_);
    health_listen_fd_ = -1;
  }
  if (health_stop_pipe_[0] >= 0) {
    ::close(health_stop_pipe_[0]);
    health_stop_pipe_[0] = -1;
  }
  if (health_stop_pipe_[1] >= 0) {
    ::close(health_stop_pipe_[1]);
    health_stop_pipe_[1] = -1;
  }
}

void PEMManager::StartK8sSync(bool jwks_only) {
  if (k8s_sync_pid_ > 0 || std::getenv("KUBERNETES_SERVICE_HOST") == nullptr ||
      FLAGS_pem_k8s_sync_bin.empty()) {
    return;
  }
  std::error_code ec;
  if (!std::filesystem::exists(FLAGS_pem_k8s_sync_bin, ec) || ec) {
    VLOG(1) << "pem_k8s_sync binary not found at " << FLAGS_pem_k8s_sync_bin << "; skipping";
    return;
  }

  int stdin_pipe[2] = {-1, -1};
  if (::pipe(stdin_pipe) != 0) {
    LOG(WARNING) << "Failed to create stdin pipe for pem_k8s_sync: " << std::strerror(errno);
    return;
  }

  int stdout_pipe[2] = {-1, -1};
  if (!jwks_only && ::pipe(stdout_pipe) != 0) {
    LOG(WARNING) << "Failed to create stdout pipe for pem_k8s_sync: " << std::strerror(errno);
    ::close(stdin_pipe[0]);
    ::close(stdin_pipe[1]);
    return;
  }

  std::string bin_arg = FLAGS_pem_k8s_sync_bin;
  std::string jwks_out_arg = absl::Substitute("--jwks_out=$0", DirectQueryJwksOutPath());
  std::string jwks_only_arg = jwks_only ? "--jwks_only=true" : "--jwks_only=false";
  char* const child_argv[] = {
      bin_arg.data(),
      jwks_out_arg.data(),
      jwks_only_arg.data(),
      nullptr,
  };

  const long open_max = ::sysconf(_SC_OPEN_MAX);  // NOLINT(runtime/int)
  const int max_fd = (open_max > 0 && open_max < 4096) ? static_cast<int>(open_max) : 4096;

  const pid_t pid = ::fork();
  if (pid < 0) {
    LOG(WARNING) << "Failed to fork pem_k8s_sync: " << std::strerror(errno);
    ::close(stdin_pipe[0]);
    ::close(stdin_pipe[1]);
    if (!jwks_only) {
      ::close(stdout_pipe[0]);
      ::close(stdout_pipe[1]);
    }
    return;
  }

  if (pid == 0) {
    // Child process: use ONLY async-signal-safe syscalls between fork() and execv().
    (void)::dup2(stdin_pipe[0], STDIN_FILENO);
    if (!jwks_only) {
      (void)::dup2(stdout_pipe[1], STDOUT_FILENO);
    }
    for (int fd = 3; fd < max_fd; ++fd) {
      ::close(fd);
    }
    ::execv(bin_arg.c_str(), child_argv);
    ::_exit(127);
  }

  ::close(stdin_pipe[0]);
  (void)::fcntl(stdin_pipe[1], F_SETFD, FD_CLOEXEC);
  k8s_sync_stdin_fd_ = stdin_pipe[1];
  k8s_sync_pid_ = pid;

  LOG(INFO) << "Started pem_k8s_sync (pid=" << pid << ", jwks_only=" << jwks_only << ")";

  if (!jwks_only) {
    ::close(stdout_pipe[1]);
    (void)::fcntl(stdout_pipe[0], F_SETFD, FD_CLOEXEC);
    k8s_sync_stdout_fd_ = stdout_pipe[0];
    k8s_sync_reader_thread_ = std::thread(&PEMManager::ReadK8sSyncFrames, this);
  }
}

void PEMManager::ReadK8sSyncFrames() {
  auto read_one_frame = [this]() -> bool {
    uint8_t hdr[4];
    if (!ReadExactBytes(k8s_sync_stdout_fd_, hdr, sizeof(hdr))) {
      return false;
    }
    const uint32_t frame_len = (static_cast<uint32_t>(hdr[0]) << 24) |
                               (static_cast<uint32_t>(hdr[1]) << 16) |
                               (static_cast<uint32_t>(hdr[2]) << 8) |
                               static_cast<uint32_t>(hdr[3]);
    if (frame_len == 0 || frame_len > kMaxK8sSyncFrameBytes) {
      LOG(WARNING) << "Invalid pem_k8s_sync frame length: " << frame_len;
      return false;
    }
    std::vector<uint8_t> payload(frame_len);
    if (!ReadExactBytes(k8s_sync_stdout_fd_, payload.data(), payload.size())) {
      return false;
    }
    auto update = std::make_unique<px::md::ResourceUpdate>();
    if (update->ParseFromArray(payload.data(), static_cast<int>(payload.size())) &&
        mds_manager() != nullptr) {
      auto s = mds_manager()->AddK8sUpdate(std::move(update));
      LOG_IF(WARNING, !s.ok()) << "Failed to enqueue K8s update: " << s.msg();
    }
    return true;
  };

  while (read_one_frame()) {
    // Coalesce any immediately buffered frames in the pipe before triggering state update.
    for (int burst = 0; burst < 64; ++burst) {
      pollfd pfd{};
      pfd.fd = k8s_sync_stdout_fd_;
      pfd.events = POLLIN;
      if (::poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) {
        break;
      }
      if (!read_one_frame()) {
        if (mds_manager() != nullptr) {
          (void)mds_manager()->PerformMetadataStateUpdate();
        }
        return;
      }
    }
    if (mds_manager() != nullptr) {
      auto s = mds_manager()->PerformMetadataStateUpdate();
      LOG_IF(WARNING, !s.ok()) << "PerformMetadataStateUpdate failed after K8s sync: " << s.msg();
    }
  }
}

void PEMManager::StopK8sSync() {
  if (k8s_sync_stdin_fd_ >= 0) {
    ::close(k8s_sync_stdin_fd_);
    k8s_sync_stdin_fd_ = -1;
  }
  if (k8s_sync_pid_ > 0) {
    int status = 0;
    bool reaped = false;
    for (int i = 0; i < 100; ++i) {
      const pid_t w = ::waitpid(k8s_sync_pid_, &status, WNOHANG);
      if (w == k8s_sync_pid_ || (w < 0 && errno == ECHILD)) {
        reaped = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!reaped) {
      (void)::kill(k8s_sync_pid_, SIGTERM);
      for (int i = 0; i < 100; ++i) {
        const pid_t w = ::waitpid(k8s_sync_pid_, &status, WNOHANG);
        if (w == k8s_sync_pid_ || (w < 0 && errno == ECHILD)) {
          reaped = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
    if (!reaped) {
      (void)::kill(k8s_sync_pid_, SIGKILL);
      (void)::waitpid(k8s_sync_pid_, &status, 0);
    }
    k8s_sync_pid_ = -1;
  }
  if (k8s_sync_reader_thread_.joinable()) {
    k8s_sync_reader_thread_.join();
  }
  if (k8s_sync_stdout_fd_ >= 0) {
    ::close(k8s_sync_stdout_fd_);
    k8s_sync_stdout_fd_ = -1;
  }
}

void PEMManager::LoadStartupTracepoints() {
  if (FLAGS_pem_startup_tracepoints_dir.empty() || tracepoint_manager_ == nullptr) {
    return;
  }
  std::error_code ec;
  const std::filesystem::path dir(FLAGS_pem_startup_tracepoints_dir);
  if (!std::filesystem::exists(dir, ec) || ec || !std::filesystem::is_directory(dir, ec)) {
    LOG(WARNING) << "Startup tracepoints directory does not exist or is not a directory: "
                 << FLAGS_pem_startup_tracepoints_dir;
    return;
  }

  std::vector<std::filesystem::path> pxl_files;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    if (!entry.is_directory(ec) && entry.path().extension() == ".pxl") {
      pxl_files.push_back(entry.path());
    }
  }
  std::sort(pxl_files.begin(), pxl_files.end());
  if (pxl_files.empty()) {
    return;
  }

  carnot::EngineState* engine_state = nullptr;
  if (direct_query_carnot_ != nullptr) {
    engine_state = direct_query_carnot_->GetEngineState();
  } else if (carnot() != nullptr) {
    engine_state = carnot()->GetEngineState();
  }

  std::unique_ptr<carnot::planner::RegistryInfo> fallback_reg_info;
  auto make_compiler_state = [&]() -> std::unique_ptr<carnot::planner::CompilerState> {
    const auto now = ::px::CurrentTimeNS();
    if (engine_state != nullptr) {
      return engine_state->CreateLocalExecutionCompilerState(now);
    }
    if (fallback_reg_info == nullptr) {
      auto reg = std::make_unique<carnot::udf::Registry>("startup_trace_registry");
      carnot::funcs::RegisterFuncsOrDie(reg.get());
      fallback_reg_info = std::make_unique<carnot::planner::RegistryInfo>();
      ECHECK_OK(fallback_reg_info->Init(reg->ToProto()));
    }
    return std::make_unique<carnot::planner::CompilerState>(
        table_store()->GetRelationMap(), carnot::planner::SensitiveColumnMap{},
        fallback_reg_info.get(), now, /*max_output_rows_per_table=*/0, "", "",
        carnot::planner::RedactionOptions{}, nullptr, nullptr, carnot::planner::DebugInfo{});
  };

  size_t registered_count = 0;
  for (const auto& pxl_path : pxl_files) {
    auto content_or = px::ReadFileToString(pxl_path.string());
    if (!content_or.ok()) {
      LOG(ERROR) << "Failed to read startup tracepoint script " << pxl_path.string() << ": "
                 << content_or.msg();
      continue;
    }
    auto compiler_state = make_compiler_state();
    auto mutations_or = px::carnot::planner::compiler::Compiler().CompileTrace(
        content_or.ConsumeValueOrDie(), compiler_state.get(), {});
    if (!mutations_or.ok()) {
      LOG(ERROR) << "Failed to compile startup tracepoint script " << pxl_path.string() << ": "
                 << mutations_or.msg();
      continue;
    }
    auto mutations = mutations_or.ConsumeValueOrDie();
    for (const auto& dep : mutations->Deployments()) {
      carnot::planner::dynamic_tracing::ir::logical::TracepointDeployment planner_tp;
      auto s = dep->ToProto(&planner_tp);
      if (!s.ok()) {
        LOG(ERROR) << "Failed to serialize startup tracepoint in " << pxl_path.string() << ": "
                   << s.msg();
        continue;
      }
      auto stirling_tp =
          std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
      px::tracepoint::ConvertPlannerTracepointToStirlingTracepoint(planner_tp, stirling_tp.get());
      const std::string tp_name = stirling_tp->name();
      auto reg_s = tracepoint_manager_->RegisterLocalTracepoint(
          sole::uuid4(), std::move(stirling_tp), std::chrono::seconds(0));
      if (!reg_s.ok()) {
        LOG(ERROR) << "Failed to register startup tracepoint '" << tp_name << "': " << reg_s.msg();
        continue;
      }
      LOG(INFO) << "Registered startup tracepoint '" << tp_name << "' from " << pxl_path.string();
      ++registered_count;
    }
  }

  if (registered_count == 0 || FLAGS_pem_startup_tracepoints_timeout_s <= 0) {
    return;
  }

  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(FLAGS_pem_startup_tracepoints_timeout_s);
  while (std::chrono::steady_clock::now() < deadline) {
    tracepoint_manager_->Poll();
    if (!tracepoint_manager_->HasPendingTracepoints()) {
      LOG(INFO) << "All " << registered_count << " startup tracepoint(s) finished deploying";
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  tracepoint_manager_->Poll();
  if (tracepoint_manager_->HasPendingTracepoints()) {
    LOG(WARNING) << "Timed out after " << FLAGS_pem_startup_tracepoints_timeout_s
                 << "s waiting for startup tracepoints to finish deploying";
  }
}

Status PEMManager::MaybeStartDirectQueryServer() {
#ifdef PX_PEM_DIRECT_QUERY_DISABLED
  LOG(INFO) << "direct-query: compiled out (PX_PEM_DIRECT_QUERY_DISABLED)";
  return Status::OK();
#else
  if (!FLAGS_direct_query_enabled) {
    LOG(INFO) << "direct-query: disabled (--direct_query_enabled=false)";
    return Status::OK();
  }

  const std::string& effective_signing_key = FLAGS_direct_query_jwt_signing_key.empty()
                                                 ? FLAGS_jwt_signing_key
                                                 : FLAGS_direct_query_jwt_signing_key;
  std::vector<std::string> allowed_subjects;
  for (absl::string_view item : absl::StrSplit(FLAGS_direct_query_allowed_subjects, ',')) {
    absl::string_view trimmed = absl::StripAsciiWhitespace(item);
    if (!trimmed.empty()) {
      allowed_subjects.emplace_back(trimmed);
    }
  }

  if (effective_signing_key.empty() && allowed_subjects.empty()) {
    LOG(ERROR) << "direct-query: --direct_query_enabled=true but neither PL_JWT_SIGNING_KEY nor "
                  "--direct_query_allowed_subjects is configured — staying up, direct-query "
                  "disabled";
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
    LOG(INFO) << "direct-query: step 2/6 start LocalMetadataGRPCServer and register UDFs";
    services::metadata::LocalAgentInfo local_agent_info;
    local_agent_info.agent_id = info()->agent_id;
    local_agent_info.hostname = info()->hostname;
    local_agent_info.pod_name = info()->pod_name.empty() ? info()->hostname : info()->pod_name;
    local_agent_info.host_ip = info()->host_ip;
    local_agent_info.kernel_info = info()->kernel_info;

    metadata_grpc_server_ = std::make_unique<services::metadata::LocalMetadataGRPCServer>(
        table_store(), std::move(local_agent_info), [this]() {
          if (tracepoint_manager_ == nullptr) {
            return std::vector<services::metadata::TracepointStatusEntry>{};
          }
          tracepoint_manager_->Poll();
          return tracepoint_manager_->GetTracepointEntries();
        });

    std::shared_ptr<table_store::TableStore> ts(table_store(), [](table_store::TableStore*) {});
    direct_query_func_context_ = std::make_unique<funcs::VizierFuncFactoryContext>(
        this, metadata_grpc_server_->StubGenerator(), metadata_grpc_server_->MdtpStubGenerator(""),
        /*cronscript_stub=*/nullptr, ts, [](grpc::ClientContext*) {});

    auto func_registry = std::make_unique<carnot::udf::Registry>("direct_query_registry");
    ::px::vizier::funcs::RegisterFuncsOrDie(*direct_query_func_context_, func_registry.get());

    LOG(INFO) << "direct-query: step 3/6 build carnot configs";
    auto clients_config =
        std::make_unique<carnot::Carnot::ClientsConfig>(carnot::Carnot::ClientsConfig{
            [this](const std::string& address, const std::string&) {
              return direct_query_sink_->StubGenerator(address);
            },
            [](::grpc::ClientContext*) {},
        });
    auto server_config = std::make_unique<carnot::Carnot::ServerConfig>();
    server_config->grpc_server_creds = grpc::InsecureServerCredentials();
    server_config->grpc_server_port = 0;

    LOG(INFO) << "direct-query: step 4/6 Carnot::Create";
    auto carnot_or = carnot::Carnot::Create(info()->agent_id, std::move(func_registry), ts,
                                            std::move(clients_config), std::move(server_config));
    if (!carnot_or.ok()) {
      LOG(ERROR) << "direct-query: Carnot::Create failed: " << carnot_or.status().msg()
                 << " — staying up, direct-query disabled";
      StopDirectQueryServer();
      return Status::OK();
    }
    direct_query_carnot_ = carnot_or.ConsumeValueOrDie();
    direct_query_carnot_->RegisterAgentMetadataCallback(
        std::bind(&::px::md::AgentMetadataStateManager::CurrentAgentMetadataState, mds_manager()));

    LOG(INFO) << "direct-query: step 5/6 build DirectQueryServer";
    DirectQueryOptions dq_opts;
    dq_opts.jwt_signing_key = effective_signing_key;
    dq_opts.jwks_file = FLAGS_direct_query_jwks_file;
    dq_opts.expected_audience = FLAGS_direct_query_expected_audience;
    dq_opts.allowed_subjects = std::move(allowed_subjects);
    dq_opts.allow_mutations = FLAGS_direct_query_allow_mutations || FLAGS_standalone_pem;
    dq_opts.tracepoint_manager = tracepoint_manager_.get();
    dq_opts.ready_fn = [this]() { return ready_.load(std::memory_order_acquire); };

    direct_query_service_ = std::make_unique<DirectQueryServer>(
        direct_query_carnot_.get(), direct_query_carnot_->GetEngineState(),
        direct_query_sink_.get(), std::move(dq_opts));

    ::grpc::ServerBuilder builder;
    builder.AddChannelArgument(GRPC_ARG_MAX_CONNECTION_IDLE_MS, 300000);
    builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_TIME_MS, 120000);
    builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 20000);
    builder.AddChannelArgument(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS, 1);
    builder.AddChannelArgument(GRPC_ARG_HTTP2_MIN_RECV_PING_INTERVAL_WITHOUT_DATA_MS, 30000);

    std::string listen_uri;
    std::shared_ptr<::grpc::ServerCredentials> server_creds;
    // clang-format on
    std::string unix_sock_path;
    if (absl::StartsWith(FLAGS_direct_query_bind_address, "unix:")) {
      listen_uri = FLAGS_direct_query_bind_address;
      if (absl::StartsWith(listen_uri, "unix:///")) {
        unix_sock_path = listen_uri.substr(7);
      } else {
        unix_sock_path = listen_uri.substr(5);
      }
      if (!unix_sock_path.empty()) {
        std::error_code ec;
        const auto parent = std::filesystem::path(unix_sock_path).parent_path();
        if (!parent.empty()) {
          std::filesystem::create_directories(parent, ec);
        }
        (void)::unlink(unix_sock_path.c_str());
      }
      server_creds = ::grpc::InsecureServerCredentials();
    } else {
      const std::string bind_ip =
          FLAGS_direct_query_bind_address.empty() ? "0.0.0.0" : FLAGS_direct_query_bind_address;
      listen_uri = absl::Substitute("$0:$1", bind_ip, FLAGS_direct_query_port);
      server_creds = SSL::DirectQueryServerCreds();
    }

    if (server_creds == nullptr) {
      LOG(ERROR) << "direct-query: failed to construct gRPC ServerCredentials for " << listen_uri
                 << " — staying up, direct-query disabled";
      StopDirectQueryServer();
      return Status::OK();
    }

    LOG(INFO) << "direct-query: step 6/6 grpc BuildAndStart on " << listen_uri;
    builder.AddListeningPort(listen_uri, server_creds);
    builder.RegisterService(direct_query_service_.get());
    direct_query_grpc_server_ = builder.BuildAndStart();
    if (direct_query_grpc_server_ == nullptr) {
      LOG(ERROR) << "direct-query: BuildAndStart returned null for " << listen_uri
                 << " — staying up, direct-query disabled";
      StopDirectQueryServer();
      return Status::OK();
    }

    if (!unix_sock_path.empty()) {
      if (::chmod(unix_sock_path.c_str(), 0600) != 0) {
        LOG(WARNING) << "direct-query: chmod(0600) failed on " << unix_sock_path << ": "
                     << std::strerror(errno);
      }
      direct_query_unix_socket_path_ = std::move(unix_sock_path);
    }
    LOG(INFO) << "direct-query: READY — gRPC ExecuteScript listening on " << listen_uri;
  } catch (const std::exception& e) {
    LOG(ERROR) << "direct-query: exception during setup: " << e.what()
               << " — staying up, direct-query disabled";
    StopDirectQueryServer();
  } catch (...) {
    LOG(ERROR) << "direct-query: non-std exception during setup — staying up, "
                  "direct-query disabled";
    StopDirectQueryServer();
  }
  return Status::OK();
#endif  // PX_PEM_DIRECT_QUERY_DISABLED
}

void PEMManager::StopDirectQueryServer() {
  if (direct_query_grpc_server_) {
    direct_query_grpc_server_->Shutdown();
    direct_query_grpc_server_.reset();
  }
  if (!direct_query_unix_socket_path_.empty()) {
    (void)::unlink(direct_query_unix_socket_path_.c_str());
    direct_query_unix_socket_path_.clear();
  }
  direct_query_service_.reset();
  direct_query_carnot_.reset();
  direct_query_func_context_.reset();
  if (metadata_grpc_server_) {
    metadata_grpc_server_->Stop();
    metadata_grpc_server_.reset();
  }
  direct_query_sink_.reset();
}

Status PEMManager::StopImpl(std::chrono::milliseconds) {
  ready_.store(false, std::memory_order_release);
  StopProfilers();
  StopDirectQueryServer();
  StopK8sSync();
  StopHttpHealthServer();
  if (stirling_ != nullptr) {
    stirling_->Stop();
    stirling_.reset();
  }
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
