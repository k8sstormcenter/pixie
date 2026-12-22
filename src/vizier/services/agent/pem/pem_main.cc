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

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include <sole.hpp>

#include "src/integrations/grpc_clocksync/grpc_clock_converter.h"
#include "src/vizier/services/agent/pem/pem_manager.h"
#include "src/vizier/services/agent/shared/base/lifecycle.h"

#include "src/common/base/base.h"
#include "src/common/perf/perf.h"
#include "src/common/signal/signal.h"
#include "src/common/system/kernel_version.h"
#include "src/common/system/linux_headers_utils.h"
#include "src/shared/version/version.h"

DECLARE_int32(stirling_enable_tls_tracing);
DECLARE_string(offsetgen_filepath);

DEFINE_string(nats_url, gflags::StringFromEnv("PL_NATS_URL", "pl-nats"),
              "The host address of the nats cluster");
DEFINE_string(pod_name, gflags::StringFromEnv("PL_POD_NAME", ""),
              "The name of the POD the PEM is running on");
DEFINE_string(host_ip, gflags::StringFromEnv("PL_HOST_IP", ""),
              "The IP of the host this service is running on");
DEFINE_string(clock_converter, gflags::StringFromEnv("PL_CLOCK_CONVERTER", "default"),
              "Which ClockConverter to use for converting from mono to reference time. Current "
              "options are 'default' or 'grpc'");

// entlein/dx#29 — direct-query gRPC flags (--direct_query_enabled / _port /
// _jwt_signing_key, env PL_PEM_DIRECT_QUERY_* + PL_JWT_SIGNING_KEY) are
// DEFINEd in pem_manager.cc so the test binary (which links cc_library but
// not pem_main.cc) picks up the symbols. See DIRECT_QUERY_CONTRACT.md.

using ::px::vizier::agent::DefaultDeathHandler;
using ::px::vizier::agent::PEMManager;
using ::px::vizier::agent::TerminationHandler;

int main(int argc, char** argv) {
  px::EnvironmentGuard env_guard(&argc, argv);

  struct rlimit rlim {};
  if (getrlimit(RLIMIT_NOFILE, &rlim) == 0) {
    constexpr rlim_t kTargetNofile = 1048576;
    const rlim_t desired = std::min(rlim.rlim_max, kTargetNofile);
    if (rlim.rlim_cur < desired) {
      rlim.rlim_cur = desired;
      if (setrlimit(RLIMIT_NOFILE, &rlim) == 0) {
        LOG(INFO) << "Raised RLIMIT_NOFILE soft limit to " << rlim.rlim_cur;
      }
    }
  }

  if (!FLAGS_pem_heap_profile_prefix.empty() && FLAGS_pem_heap_profile_include_init) {
    if (px::profiler::Heap::ProfilerAvailable()) {
      LOG(INFO) << "Enabling PEM heap profiler (pre-init) with prefix: "
                << FLAGS_pem_heap_profile_prefix;
      px::profiler::Heap::StartProfiler(FLAGS_pem_heap_profile_prefix);
    } else {
      LOG(WARNING) << "PEM heap profiler requested (--pem_heap_profile_prefix), but not available "
                      "in this build.";
    }
  }

  DefaultDeathHandler err_handler;

  // This covers signals such as SIGSEGV and other fatal errors.
  // We print the stack trace and die.
  auto signal_action = std::make_unique<px::SignalAction>();
  signal_action->RegisterFatalErrorHandler(err_handler);

  // Install signal handlers where graceful exit is possible.
  TerminationHandler::InstallSignalHandlers();

  sole::uuid agent_id = sole::uuid4();

  if (FLAGS_clock_converter == "grpc") {
    px::system::Config::ResetInstance(
        std::make_unique<px::integrations::grpc_clocksync::GRPCClockConverter>());
  }

  if (FLAGS_standalone_pem) {
    if (FLAGS_host_ip.empty()) {
      FLAGS_host_ip = "127.0.0.1";
    }
    gflags::CommandLineFlagInfo tls_flag_info;
    if (std::getenv("PX_STIRLING_ENABLE_TLS_TRACING") == nullptr &&
        gflags::GetCommandLineFlagInfo("stirling_enable_tls_tracing", &tls_flag_info) &&
        tls_flag_info.is_default) {
      constexpr int32_t kStirlingTraceModeOn = 1;
      FLAGS_stirling_enable_tls_tracing = kStirlingTraceModeOn;
    }
    std::error_code ec;
    if (!FLAGS_offsetgen_filepath.empty() &&
        !std::filesystem::exists(FLAGS_offsetgen_filepath, ec)) {
      std::vector<std::filesystem::path> candidates = {
          std::filesystem::path("src/stirling/offsetgen_offsets.json"),
      };
      if (argc > 0 && argv[0] != nullptr) {
        const std::filesystem::path bin_path(argv[0]);
        candidates.push_back(bin_path.parent_path() / "src/stirling/offsetgen_offsets.json");
        candidates.push_back(std::filesystem::path(
            std::string(argv[0]) + ".runfiles/px/src/stirling/offsetgen_offsets.json"));
      }
      for (const auto& candidate : candidates) {
        if (std::filesystem::exists(candidate, ec) && !ec) {
          FLAGS_offsetgen_filepath = candidate.string();
          break;
        }
      }
    }
  }

  if (FLAGS_host_ip.length() == 0) {
    LOG(FATAL) << "The HOST_IP must be specified";
  }
  px::system::KernelVersion kernel_version = px::system::GetCachedKernelVersion();
  LOG(INFO) << absl::Substitute("Pixie PEM. Version: $0, id: $1, kernel version: $2",
                                px::VersionInfo::VersionString(), agent_id.str(),
                                kernel_version.ToString());

  auto kernel_headers_installed = false;
  auto uname = px::system::GetUname();
  if (uname.ok()) {
    const auto host_path = px::system::Config::GetInstance().ToHostPath(
        absl::StrCat(px::system::kLinuxModulesDir, uname.ConsumeValueOrDie(), "/build"));

    const auto resolved_host_path = px::system::ResolvePossibleSymlinkToHostPath(host_path);
    kernel_headers_installed = resolved_host_path.ok();
  }

  auto kernel_info = px::system::KernelInfo{
      kernel_version,
      kernel_headers_installed,
  };
  auto manager =
      PEMManager::Create(agent_id, FLAGS_pod_name, FLAGS_host_ip, FLAGS_nats_url, kernel_info)
          .ConsumeValueOrDie();

  TerminationHandler::set_manager(manager.get());

  PX_CHECK_OK(manager->Run());
  PX_CHECK_OK(manager->Stop(std::chrono::seconds{5}));

  // Clear the manager, because it has been stopped.
  TerminationHandler::set_manager(nullptr);

  return 0;
}
