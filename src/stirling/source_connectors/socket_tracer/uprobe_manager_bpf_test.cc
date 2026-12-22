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

#include <fcntl.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/base/internal/spinlock.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/strings/str_split.h>
#include <absl/strings/substitute.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "src/common/exec/subprocess.h"
#include "src/common/fs/fs_wrapper.h"
#include "src/common/system/proc_pid_path.h"
#include "src/common/testing/temp_dir.h"
#include "src/common/testing/testing.h"
#include "src/shared/types/column_wrapper.h"
#include "src/stirling/bpf_tools/bcc_wrapper.h"
#include "src/stirling/bpf_tools/bpftrace_wrapper.h"
#include "src/stirling/core/data_tables.h"
#include "src/stirling/source_connectors/socket_tracer/bcc_bpf_intf/socket_trace.hpp"
#include "src/stirling/source_connectors/socket_tracer/socket_trace_connector.h"
#include "src/stirling/source_connectors/socket_tracer/testing/protocol_checkers.h"
#include "src/stirling/source_connectors/socket_tracer/testing/socket_trace_bpf_test_fixture.h"
#include "src/stirling/source_connectors/socket_tracer/uprobe_manager.h"
#include "src/stirling/testing/common.h"
#include "src/stirling/testing/go_https_server_fixture.h"
#include "src/stirling/utils/monitor.h"

DECLARE_string(offsetgen_filepath);

namespace px {
namespace stirling {

using ::px::stirling::testing::GoHTTPSServerFixture;

constexpr std::string_view kServerCert =
    "src/stirling/testing/demo_apps/go_https/server/server.crt";
constexpr std::string_view kServerKey = "src/stirling/testing/demo_apps/go_https/server/server.key";

class UProbeManagerBPFTest
    : public testing::SocketTraceBPFTestFixture</* TClientSideTracing */ false> {
 protected:
  void SetUp() override {
    orig_offsetgen_filepath_ = FLAGS_offsetgen_filepath;
    const std::filesystem::path empty_offsets = offsets_dir_.path() / "offsetgen_offsets.json";
    std::ofstream(empty_offsets) << R"({"structs": {}, "funcs": {}})";
    FLAGS_offsetgen_filepath = empty_offsets.string();

    const std::filesystem::path server = GoHTTPSServerFixture::StrippedPath("1_24");
    StartServer(server, 50101, 50100, &server_);
    StartServer(server, 50111, 50110, &second_server_);

    SocketTraceBPFTestFixture::SetUp();
  }

  void TearDown() override {
    SocketTraceBPFTestFixture::TearDown();
    for (SubProcess* server : {&server_, &second_server_}) {
      server->Kill();
      server->Wait();
    }
    FLAGS_offsetgen_filepath = orig_offsetgen_filepath_;
  }

  void StartServer(const std::filesystem::path& server, int https_port, int http_port,
                   SubProcess* process) {
    ASSERT_OK(process->Start(
        {server.string(),
         absl::StrCat("--cert=", ::px::testing::BazelRunfilePath(kServerCert).string()),
         absl::StrCat("--key=", ::px::testing::BazelRunfilePath(kServerKey).string()),
         absl::StrCat("--https_port=", https_port), absl::StrCat("--http_port=", http_port)}));
    WaitForExec(*process, server.filename());
  }

  void WaitForExec(const SubProcess& process, const std::filesystem::path& filename) {
    const std::filesystem::path exe = system::ProcPidPath(process.child_pid(), "exe");
    for (int i = 0; i < 100; ++i) {
      std::error_code ec;
      if (std::filesystem::read_symlink(exe, ec).filename() == filename) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    FAIL() << "Server did not start: " << exe;
  }

  bool IsServerRecord(const SourceStatusRecord& r) const {
    return r.context == "UpdateGoCommonSymAddrs" &&
           (absl::StrContains(r.error, absl::StrCat("/proc/", server_.child_pid(), "/root")) ||
            absl::StrContains(r.error,
                              absl::StrCat("/proc/", second_server_.child_pid(), "/root")));
  }

  std::string orig_offsetgen_filepath_;
  ::px::testing::TempDir offsets_dir_;
  SubProcess server_;
  SubProcess second_server_;
};

TEST_F(UProbeManagerBPFTest, GoBinaryWithoutOffsetsIsReported) {
  std::vector<SourceStatusRecord> records =
      StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords();

  auto record = std::find_if(records.begin(), records.end(),
                             [&](const SourceStatusRecord& r) { return IsServerRecord(r); });
  ASSERT_NE(record, records.end());
  EXPECT_EQ(record->source_connector, "socket_tracer");
  EXPECT_NE(record->status, px::statuspb::Code::OK);
}

TEST_F(UProbeManagerBPFTest, GoBinaryFailureIsAnalyzedOncePerFile) {
  std::vector<SourceStatusRecord> records =
      StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords();

  EXPECT_EQ(std::count_if(records.begin(), records.end(),
                          [&](const SourceStatusRecord& r) { return IsServerRecord(r); }),
            1);
}

class UProbeLoadBPFTest
    : public testing::SocketTraceBPFTestFixture</* TClientSideTracing */ false> {};

TEST_F(UProbeLoadBPFTest, EveryProbeLoads) {
  ebpf::BPF* bpf = source_->BCC().BPF().ConsumeValueOrDie();

  for (const std::string& probe_fn : UProbeManager::ProbeFuncs()) {
    int fd = -1;
    const ebpf::StatusTuple status = bpf->load_func(probe_fn, BPF_PROG_TYPE_KPROBE, fd);
    EXPECT_TRUE(status.ok()) << probe_fn << ": " << status.msg();
  }
}

namespace {

namespace http = protocols::http;

using ::px::stirling::bpf_tools::WrappedBCCMap;
using ::px::stirling::testing::EqHTTPRecord;
using ::px::stirling::testing::FindRecordIdxMatchesPID;
using ::px::stirling::testing::GetEncrypted;
using ::px::stirling::testing::ToRecordVector;
using ::testing::Each;
using ::testing::IsTrue;
using ::testing::SizeIs;
using ::testing::UnorderedElementsAre;

int64_t CountOpenPerfEventFDs() {
  int64_t count = 0;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
    auto link_or = fs::ReadSymlink(entry.path());
    if (link_or.ok() && absl::StrContains(link_or.ValueOrDie().string(), "perf_event")) {
      ++count;
    }
  }
  return count;
}

absl::flat_hash_set<std::string> ReadTlsOverlayUProbeEvents() {
  absl::flat_hash_set<std::string> events;
  for (const char* path :
       {"/sys/kernel/debug/tracing/uprobe_events", "/sys/kernel/tracing/uprobe_events"}) {
    auto content_or = px::ReadFileToString(path);
    if (!content_or.ok()) {
      continue;
    }
    for (std::string_view line : absl::StrSplit(content_or.ValueOrDie(), '\n', absl::SkipEmpty())) {
      if (absl::StrContains(line, "tls_overlay_app")) {
        events.emplace(line);
      }
    }
    break;
  }
  return events;
}

void CopyPreservingMtime(const std::filesystem::path& src, const std::filesystem::path& dst) {
  ASSERT_OK(fs::Copy(src, dst));
  struct stat st = {};
  ASSERT_EQ(stat(src.c_str(), &st), 0);
  const struct timespec times[2] = {st.st_atim, st.st_mtim};
  ASSERT_EQ(utimensat(AT_FDCWD, dst.c_str(), times, 0), 0);
}

Status WaitForMarker(SubProcess* proc, std::string_view marker, std::string* out) {
  for (int i = 0; i < 400; ++i) {
    PX_RETURN_IF_ERROR(proc->Stdout(out));
    if (absl::StrContains(*out, marker)) {
      return Status::OK();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return error::DeadlineExceeded("Timed out waiting for '$0', got '$1'", marker, *out);
}

int ParsePortAfterMarker(const std::string& out, std::string_view marker) {
  size_t pos = out.find(marker);
  CHECK_NE(pos, std::string::npos);
  pos += marker.size();
  size_t end = out.find('\n', pos);
  int port = 0;
  CHECK(absl::SimpleAtoi(out.substr(pos, end - pos), &port));
  CHECK_GT(port, 0);
  return port;
}

http::Record MakeExpectedRecord(std::string_view method, std::string_view path,
                                std::string_view req_body) {
  http::Record r;
  r.req.minor_version = 1;
  r.req.req_method = std::string(method);
  r.req.req_path = std::string(path);
  r.req.body = std::string(req_body);
  r.resp.resp_status = 200;
  r.resp.resp_message = "OK";
  r.resp.body = absl::StrCat("tls_ok:", path, ":", req_body);
  return r;
}

void LinkOrCopyPreservingMtime(const std::filesystem::path& src, const std::filesystem::path& dst) {
  if (link(src.c_str(), dst.c_str()) == 0) {
    return;
  }
  CopyPreservingMtime(src, dst);
}

class ScopedOverlayMounts {
 public:
  ~ScopedOverlayMounts() {
    for (auto it = mounted_dirs_.rbegin(); it != mounted_dirs_.rend(); ++it) {
      if (umount(it->c_str()) != 0) {
        umount2(it->c_str(), MNT_DETACH);
      }
    }
  }

  bool MountTmpfs(const std::filesystem::path& target) {
    if (mount("tmpfs", target.c_str(), "tmpfs", 0, "size=64m") == 0) {
      mounted_dirs_.push_back(target);
      return true;
    }
    return false;
  }

  bool MountOverlay(const std::filesystem::path& lower, const std::filesystem::path& empty_lower,
                    const std::filesystem::path& upper, const std::filesystem::path& work,
                    const std::filesystem::path& merged) {
    const std::string rw_opts = absl::Substitute("lowerdir=$0,upperdir=$1,workdir=$2",
                                                 lower.string(), upper.string(), work.string());
    if (mount("overlay", merged.c_str(), "overlay", 0, rw_opts.c_str()) == 0) {
      mounted_dirs_.push_back(merged);
      return true;
    }
    // Older kernels (e.g. 4.14) reject tmpfs upperdir/workdir (no trusted.* xattr / whiteout on
    // tmpfs), whereas read-only multi-lower overlayfs works across 4.14..6.8+ while still creating
    // distinct 0:minor overlay superblocks and lowerdir= entries in mountinfo.
    const std::string ro_opts =
        absl::Substitute("lowerdir=$0:$1", lower.string(), empty_lower.string());
    if (mount("overlay", merged.c_str(), "overlay", MS_RDONLY, ro_opts.c_str()) == 0) {
      mounted_dirs_.push_back(merged);
      return true;
    }
    return false;
  }

 private:
  std::vector<std::filesystem::path> mounted_dirs_;
};

struct CapturedRecords {
  std::vector<http::Record> records;
  std::vector<bool> encrypted;
};

}  // namespace

TEST(UProbeManagerBPFStressTest, UProbeOverlayfsChurnAndSurvivalStress) {
  const bool orig_trace_static_tls = FLAGS_stirling_trace_static_tls_binaries;
  const bool orig_disable_self = FLAGS_stirling_disable_self_tracing;
  const bool orig_loopback = FLAGS_treat_loopback_as_in_cluster;

  FLAGS_stirling_trace_static_tls_binaries = true;
  FLAGS_stirling_disable_self_tracing = true;
  FLAGS_treat_loopback_as_in_cluster = true;

  const std::filesystem::path tls_app_src =
      px::testing::BazelRunfilePath("src/stirling/testing/demo_apps/leaky_http_server/tls_server");
  const std::filesystem::path cert_path = px::testing::BazelRunfilePath(
      "src/stirling/source_connectors/socket_tracer/testing/containers/ssl/server.crt");
  const std::filesystem::path key_path = px::testing::BazelRunfilePath(
      "src/stirling/source_connectors/socket_tracer/testing/containers/ssl/server.key");

  // 1. Prime TaskStructOffsets (if needed) before taking the baseline perf_event FD count so
  // one-time offset resolution does not skew baseline comparison.
  PX_UNUSED(bpf_tools::BCCWrapper::ComputeTaskStructOffsets());
  const int64_t baseline_perf_fds = CountOpenPerfEventFDs();
  const absl::flat_hash_set<std::string> baseline_uprobe_events = ReadTlsOverlayUProbeEvents();

  // 2. Mount 3 separate overlayfs mounts over a shared lowerdir containing the test binary.
  // Stage on a scoped tmpfs so lowerdir/upperdir/workdir are never on QEMU's 9p virtfs mount.
  ::px::testing::TempDir tmp_dir;
  ScopedOverlayMounts overlay_guard;
  std::filesystem::path backing_root = tmp_dir.path() / "backing";
  ASSERT_OK(fs::CreateDirectories(backing_root));
  PX_UNUSED(overlay_guard.MountTmpfs(backing_root));

  const std::filesystem::path lower_dir = backing_root / "lower";
  const std::filesystem::path empty_lower_dir = backing_root / "empty_lower";
  ASSERT_OK(fs::CreateDirectories(lower_dir));
  ASSERT_OK(fs::CreateDirectories(empty_lower_dir));
  CopyPreservingMtime(tls_app_src, lower_dir / "tls_overlay_app");

  constexpr int kNumOverlays = 3;
  std::vector<std::filesystem::path> merged_dirs(kNumOverlays);
  bool all_overlays_mounted = true;
  for (int i = 0; i < kNumOverlays; ++i) {
    const std::filesystem::path upper = backing_root / absl::StrCat("upper_", i);
    const std::filesystem::path work = backing_root / absl::StrCat("work_", i);
    merged_dirs[i] = backing_root / absl::StrCat("merged_", i);
    ASSERT_OK(fs::CreateDirectories(upper));
    ASSERT_OK(fs::CreateDirectories(work));
    ASSERT_OK(fs::CreateDirectories(merged_dirs[i]));
    if (!overlay_guard.MountOverlay(lower_dir, empty_lower_dir, upper, work, merged_dirs[i])) {
      all_overlays_mounted = false;
      LOG(WARNING) << "mount(overlay) unavailable (errno=" << errno
                   << "); falling back to hardlinked directories.";
      LinkOrCopyPreservingMtime(lower_dir / "tls_overlay_app", merged_dirs[i] / "tls_overlay_app");
    }
  }

  if (all_overlays_mounted) {
    struct stat st0 = {};
    struct stat st1 = {};
    struct stat st2 = {};
    ASSERT_EQ(stat((merged_dirs[0] / "tls_overlay_app").c_str(), &st0), 0);
    ASSERT_EQ(stat((merged_dirs[1] / "tls_overlay_app").c_str(), &st1), 0);
    ASSERT_EQ(stat((merged_dirs[2] / "tls_overlay_app").c_str(), &st2), 0);
    EXPECT_NE(st0.st_dev, st1.st_dev);
    EXPECT_NE(st1.st_dev, st2.st_dev);
    EXPECT_NE(st0.st_dev, st2.st_dev);
    EXPECT_EQ(ProbedBinaryKey(merged_dirs[0] / "tls_overlay_app"),
              ProbedBinaryKey(merged_dirs[1] / "tls_overlay_app"));
    EXPECT_EQ(ProbedBinaryKey(merged_dirs[1] / "tls_overlay_app"),
              ProbedBinaryKey(merged_dirs[2] / "tls_overlay_app"));
  }

  // Initialize SocketTraceConnector.
  DataTables data_tables(SocketTraceConnector::kTables);
  auto connector = SocketTraceConnector::Create("socket_trace_connector");
  std::unique_ptr<SocketTraceConnector> source(
      dynamic_cast<SocketTraceConnector*>(connector.release()));
  ASSERT_NE(source, nullptr);
  ASSERT_OK(source->Init());
  source->set_data_tables(data_tables.tables());

  absl::base_internal::SpinLock state_lock;
  std::unique_ptr<SystemWideStandaloneContext> ctx;
  auto refresh_context = [&](bool blocking_deploy) {
    absl::base_internal::SpinLockHolder lock(&state_lock);
    ctx = std::make_unique<SystemWideStandaloneContext>();
    if (blocking_deploy) {
      source->InitContext(ctx.get());
    }
  };
  refresh_context(/*blocking_deploy*/ true);

  const size_t probes_before_overlays = bpf_tools::BCCWrapper::num_attached_probes();

  // 3. Start instance 0 first and deploy uprobes so /proc/<pid_0>/root/... is deterministically
  // the path registered in BCCWrapperImpl, then start instances 1 and 2 on distinct overlay mounts
  // and verify zero duplicate uprobes are attached.
  std::vector<std::unique_ptr<SubProcess>> servers(kNumOverlays);
  std::vector<std::string> server_outs(kNumOverlays);
  std::vector<int> ports(kNumOverlays, 0);

  auto start_overlay_server = [&](int idx, int num_conns) {
    servers[idx] = std::make_unique<SubProcess>();
    ASSERT_OK(servers[idx]->Start({
        (merged_dirs[idx] / "tls_overlay_app").string(),
        "--mode=server",
        absl::StrCat("--cert=", cert_path.string()),
        absl::StrCat("--key=", key_path.string()),
        absl::StrCat("--num_conns=", num_conns),
        "--num_requests=2",
        "--wait_for_signal",
    }));
    ASSERT_OK(WaitForMarker(servers[idx].get(), "READY ", &server_outs[idx]));
    ports[idx] = ParsePortAfterMarker(server_outs[idx], "READY ");
  };

  start_overlay_server(0, /*num_conns*/ 1);
  refresh_context(/*blocking_deploy*/ true);
  const size_t probes_after_first = bpf_tools::BCCWrapper::num_attached_probes();
  const size_t first_instance_uprobes = probes_after_first - probes_before_overlays;
  ASSERT_GT(first_instance_uprobes, 0U);

  start_overlay_server(1, /*num_conns*/ 1);
  start_overlay_server(2, /*num_conns*/ 2);
  refresh_context(/*blocking_deploy*/ true);
  const size_t probes_after_all_three = bpf_tools::BCCWrapper::num_attached_probes();
  const size_t total_overlay_uprobes = probes_after_all_three - probes_before_overlays;
  EXPECT_EQ(total_overlay_uprobes, first_instance_uprobes);

  const double attach_duplicate_factor =
      static_cast<double>(total_overlay_uprobes) / static_cast<double>(first_instance_uprobes);

  auto source_map =
      WrappedBCCMap<uint32_t, ssl_source_t, false>::Create(&source->BCC(), "openssl_source_map");
  for (int i = 0; i < kNumOverlays; ++i) {
    ASSERT_OK_AND_ASSIGN(ssl_source_t src, source_map->GetValue(servers[i]->child_pid()));
    EXPECT_EQ(src, kStaticallyLinkedSource);
  }

  // Start background TransferData polling loop.
  source->BCC().PollPerfBuffers();
  std::atomic<bool> transfer_enable{false};
  std::thread transfer_thread([&]() {
    transfer_enable = true;
    while (transfer_enable) {
      {
        absl::base_internal::SpinLockHolder lock(&state_lock);
        ctx = std::make_unique<SystemWideStandaloneContext>();
        source->TransferData(ctx.get());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });
  while (!transfer_enable) {
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  absl::flat_hash_map<int, CapturedRecords> captured_by_pid;
  auto drain_http_records = [&]() {
    absl::base_internal::SpinLockHolder lock(&state_lock);
    std::vector<TaggedRecordBatch> tablets =
        source->data_tables()[SocketTraceConnector::kHTTPTableNum]->ConsumeRecords();
    for (const auto& tablet : tablets) {
      const types::ColumnWrapperRecordBatch& rb = tablet.records;
      for (int i = 0; i < kNumOverlays; ++i) {
        const int pid = servers[i]->child_pid();
        std::vector<size_t> idxs = FindRecordIdxMatchesPID(rb, kHTTPUPIDIdx, pid);
        if (idxs.empty()) {
          continue;
        }
        auto recs = ToRecordVector<http::Record>(rb, idxs);
        auto encs = GetEncrypted(rb, kHTTPEncryptedIdx, idxs);
        auto& dst = captured_by_pid[pid];
        dst.records.insert(dst.records.end(), recs.begin(), recs.end());
        dst.encrypted.insert(dst.encrypted.end(), encs.begin(), encs.end());
      }
    }
  };

  // Run concurrent HTTPS traffic across all 3 overlayfs instances.
  std::vector<std::unique_ptr<SubProcess>> phase1_clients(kNumOverlays);
  for (int i = 0; i < kNumOverlays; ++i) {
    phase1_clients[i] = std::make_unique<SubProcess>();
    ASSERT_OK(phase1_clients[i]->Start({
        (merged_dirs[i] / "tls_overlay_app").string(),
        "--mode=client",
        absl::StrCat("--port=", ports[i]),
        "--num_requests=2",
    }));
  }
  for (int i = 0; i < kNumOverlays; ++i) {
    EXPECT_EQ(0, phase1_clients[i]->Wait());
  }
  ASSERT_OK(WaitForMarker(servers[0].get(), "CONN_DONE\n", &server_outs[0]));
  ASSERT_OK(WaitForMarker(servers[1].get(), "CONN_DONE\n", &server_outs[1]));

  const int pid0 = servers[0]->child_pid();
  const int pid1 = servers[1]->child_pid();
  const int pid2 = servers[2]->child_pid();

  for (int attempt = 0; attempt < 100; ++attempt) {
    drain_http_records();
    if (captured_by_pid[pid0].records.size() >= 2 && captured_by_pid[pid1].records.size() >= 2 &&
        captured_by_pid[pid2].records.size() >= 2) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  // Allow an extra polling interval to ensure no delayed duplicate events are queued.
  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  drain_http_records();

  EXPECT_THAT(captured_by_pid[pid0].records, SizeIs(2));
  EXPECT_THAT(captured_by_pid[pid1].records, SizeIs(2));
  EXPECT_THAT(captured_by_pid[pid2].records, SizeIs(2));
  for (int pid : {pid0, pid1, pid2}) {
    EXPECT_THAT(
        captured_by_pid[pid].records,
        UnorderedElementsAre(EqHTTPRecord(MakeExpectedRecord("GET", "/req0", "")),
                             EqHTTPRecord(MakeExpectedRecord("POST", "/req1", "payload1"))));
    EXPECT_THAT(captured_by_pid[pid].encrypted, Each(IsTrue()));
  }

  const size_t phase1_total_records = captured_by_pid[pid0].records.size() +
                                      captured_by_pid[pid1].records.size() +
                                      captured_by_pid[pid2].records.size();
  const double event_duplicate_factor = static_cast<double>(phase1_total_records) / 6.0;
  const double uprobe_duplicate_factor = std::max(attach_duplicate_factor, event_duplicate_factor);
  EXPECT_DOUBLE_EQ(uprobe_duplicate_factor, 1.0);

  // 4. Coexist with dynamic bpftrace uprobe/uretprobe attach & detach on the same SSL_write
  // symbol, terminate instances 0 (initial pid_A) and 1, and run 30 short-lived process churn
  // cycles while instance 2 remains active.
  {
    bpf_tools::BPFTraceWrapper bpftrace;
    const std::string bin_for_bt = (merged_dirs[2] / "tls_overlay_app").string();
    const std::string bt_script = absl::Substitute(
        "uprobe:$0:SSL_write, uretprobe:$0:SSL_write { @tls_ts[0] = nsecs; }", bin_for_bt);
    ASSERT_OK(bpftrace.CompileForMapOutput(bt_script));
    ASSERT_OK(bpftrace.Deploy());
    bpftrace.Stop();
  }

  servers[0]->Signal(SIGUSR1);
  servers[1]->Signal(SIGUSR1);
  EXPECT_EQ(0, servers[0]->Wait());
  EXPECT_EQ(0, servers[1]->Wait());
  EXPECT_FALSE(fs::Exists(system::ProcPidPath(pid0)));
  EXPECT_FALSE(fs::Exists(system::ProcPidPath(pid1)));

  constexpr int kChurnBatches = 6;
  constexpr int kBatchSize = 5;
  constexpr int kTargetChurnCycles = kChurnBatches * kBatchSize;
  int completed_churn_cycles = 0;
  std::vector<uint32_t> churn_pids;
  churn_pids.reserve(kTargetChurnCycles);

  for (int b = 0; b < kChurnBatches; ++b) {
    std::vector<std::unique_ptr<SubProcess>> batch_procs(kBatchSize);
    std::vector<std::string> batch_outs(kBatchSize);
    for (int j = 0; j < kBatchSize; ++j) {
      const int ovl_idx = (b * kBatchSize + j) % kNumOverlays;
      batch_procs[j] = std::make_unique<SubProcess>();
      ASSERT_OK(batch_procs[j]->Start({
          (merged_dirs[ovl_idx] / "tls_overlay_app").string(),
          "--mode=server",
          "--num_conns=0",
          "--wait_for_signal",
      }));
    }
    for (int j = 0; j < kBatchSize; ++j) {
      ASSERT_OK(WaitForMarker(batch_procs[j].get(), "CONN_DONE\n", &batch_outs[j]));
      churn_pids.push_back(static_cast<uint32_t>(batch_procs[j]->child_pid()));
    }
    // Deploy uprobes while batch is alive (must attach 0 new uprobes).
    refresh_context(/*blocking_deploy*/ true);
    EXPECT_EQ(bpf_tools::BCCWrapper::num_attached_probes(), probes_after_all_three);

    for (int j = 0; j < kBatchSize; ++j) {
      batch_procs[j]->Signal(SIGUSR1);
      EXPECT_EQ(0, batch_procs[j]->Wait());
      ++completed_churn_cycles;
    }
    // Trigger CleanupPIDMaps for the exited batch.
    refresh_context(/*blocking_deploy*/ true);
  }
  EXPECT_EQ(completed_churn_cycles, kTargetChurnCycles);

  // Verify exited sibling PIDs and churn PIDs were removed from openssl_source_map while pid2
  // remains intact.
  EXPECT_NOT_OK(source_map->GetValue(pid0));
  EXPECT_NOT_OK(source_map->GetValue(pid1));
  for (uint32_t cpid : churn_pids) {
    EXPECT_NOT_OK(source_map->GetValue(cpid));
  }
  ASSERT_OK_AND_ASSIGN(ssl_source_t surviving_src, source_map->GetValue(pid2));
  EXPECT_EQ(surviving_src, kStaticallyLinkedSource);

  // Send post-churn HTTPS traffic to surviving instance 2 and assert 100% capture.
  captured_by_pid[pid2] = {};
  constexpr int kPostChurnRequests = 2;
  SubProcess post_churn_client;
  ASSERT_OK(post_churn_client.Start({
      (merged_dirs[2] / "tls_overlay_app").string(),
      "--mode=client",
      absl::StrCat("--port=", ports[2]),
      absl::StrCat("--num_requests=", kPostChurnRequests),
  }));
  EXPECT_EQ(0, post_churn_client.Wait());
  ASSERT_OK(WaitForMarker(servers[2].get(), "CONN_DONE\n", &server_outs[2]));

  for (int attempt = 0; attempt < 100; ++attempt) {
    drain_http_records();
    if (static_cast<int>(captured_by_pid[pid2].records.size()) >= kPostChurnRequests) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  // Stop background transfer thread cleanly before stopping connector.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  {
    absl::base_internal::SpinLockHolder lock(&state_lock);
    transfer_enable = false;
  }
  if (transfer_thread.joinable()) {
    transfer_thread.join();
  }
  drain_http_records();

  const size_t post_churn_captured = captured_by_pid[pid2].records.size();
  EXPECT_EQ(post_churn_captured, static_cast<size_t>(kPostChurnRequests));
  EXPECT_THAT(captured_by_pid[pid2].records,
              UnorderedElementsAre(EqHTTPRecord(MakeExpectedRecord("GET", "/req0", "")),
                                   EqHTTPRecord(MakeExpectedRecord("POST", "/req1", "payload1"))));
  EXPECT_THAT(captured_by_pid[pid2].encrypted, Each(IsTrue()));

  const double uprobe_survival_pct =
      100.0 * static_cast<double>(std::min<size_t>(post_churn_captured, kPostChurnRequests)) /
      static_cast<double>(kPostChurnRequests);
  EXPECT_DOUBLE_EQ(uprobe_survival_pct, 100.0);

  // 5. Stop SocketTraceConnector after initial pid_0 (/proc/<pid_0>/root/...) is long dead, and
  // verify all uprobes detach cleanly and open perf_event FDs return to baseline.
  ASSERT_FALSE(fs::Exists(system::ProcPidPath(pid0)));
  ASSERT_OK(source->Stop());

  const size_t remaining_attached_probes = bpf_tools::BCCWrapper::num_attached_probes();
  EXPECT_EQ(remaining_attached_probes, 0U);

  const absl::flat_hash_set<std::string> after_uprobe_events = ReadTlsOverlayUProbeEvents();
  int uprobe_detach_errors = static_cast<int>(remaining_attached_probes);
  for (const auto& ev : after_uprobe_events) {
    if (!baseline_uprobe_events.contains(ev)) {
      ++uprobe_detach_errors;
    }
  }
  EXPECT_EQ(uprobe_detach_errors, 0);

  const int64_t after_perf_fds = CountOpenPerfEventFDs();
  const int64_t leaked_perf_event_fds = std::max<int64_t>(0, after_perf_fds - baseline_perf_fds);
  EXPECT_EQ(leaked_perf_event_fds, 0)
      << "baseline_perf_fds=" << baseline_perf_fds << " after_perf_fds=" << after_perf_fds;

  // Cleanly stop surviving server 2 before unmounting overlays.
  servers[2]->Signal(SIGUSR1);
  EXPECT_EQ(0, servers[2]->Wait());
  source.reset();

  FLAGS_stirling_trace_static_tls_binaries = orig_trace_static_tls;
  FLAGS_stirling_disable_self_tracing = orig_disable_self;
  FLAGS_treat_loopback_as_in_cluster = orig_loopback;

  // 6. Emit PEM_KPI line for pem_kpi_harness.py.
  std::cout << absl::StrFormat(
                   "PEM_KPI: uprobe_duplicate_factor=%.1f uprobe_survival_pct=%.1f "
                   "uprobe_detach_errors=%d leaked_perf_event_fds=%d churn_cycles=%d\n",
                   uprobe_duplicate_factor, uprobe_survival_pct, uprobe_detach_errors,
                   static_cast<int>(leaked_perf_event_fds), completed_churn_cycles)
            << std::flush;
}

}  // namespace stirling
}  // namespace px
