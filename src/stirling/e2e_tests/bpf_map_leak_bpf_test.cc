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

#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <regex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "src/common/base/base.h"
#include "src/common/exec/exec.h"
#include "src/common/exec/subprocess.h"
#include "src/common/fs/fs_wrapper.h"
#include "src/common/testing/test_utils/container_runner.h"
#include "src/common/testing/testing.h"
#include "src/shared/types/column_wrapper.h"
#include "src/stirling/core/data_tables.h"
#include "src/stirling/source_connectors/socket_tracer/bcc_bpf_intf/socket_trace.hpp"
#include "src/stirling/source_connectors/socket_tracer/socket_trace_connector.h"
#include "src/stirling/source_connectors/socket_tracer/testing/protocol_checkers.h"
#include "src/stirling/source_connectors/socket_tracer/testing/socket_trace_bpf_test_fixture.h"
#include "src/stirling/testing/common.h"

namespace px {
namespace stirling {

using ::px::stirling::bpf_tools::WrappedBCCMap;
using ::px::stirling::testing::FindRecordIdxMatchesPID;
using ::px::stirling::testing::GetEncrypted;
using ::px::stirling::testing::SocketTraceBPFTestFixture;
using ::px::stirling::testing::ToRecordVector;
using ::px::testing::BazelRunfilePath;

using ::testing::Contains;
using ::testing::Each;
using ::testing::Eq;
using ::testing::Key;
using ::testing::Not;
using ::testing::SizeIs;

using ConnInfoMapT = WrappedBCCMap<uint64_t, struct conn_info_t>;
using DataArgsMapT = WrappedBCCMap<uint64_t, struct data_args_t>;
using NestedSyscallFDMapT = WrappedBCCMap<uint64_t, struct nested_syscall_fd_t>;

class BPFMapLeakTest : public testing::SocketTraceBPFTestFixture<>,
                       public ::testing::WithParamInterface<std::string_view> {};

TEST_P(BPFMapLeakTest, UnclosedConnection) {
  // Disable the temporary safety net, since it might interfere.
  FLAGS_stirling_enable_periodic_bpf_map_cleanup = false;

  std::string_view server_path_param = GetParam();

  std::chrono::milliseconds kInactivityPeriod{100};
  ConnTracker::set_inactivity_duration(
      std::chrono::duration_cast<std::chrono::seconds>(kInactivityPeriod));

  // Create and run the server with a leaky FD.
  std::filesystem::path server_path = BazelRunfilePath(server_path_param);
  ASSERT_TRUE(fs::Exists(server_path));

  SubProcess server;
  ASSERT_OK(server.Start({server_path}, /* stderr_to_stdout */ true));

  // Wait for the server to come online.
  std::string server_stdout;
  bool server_started = false;
  for (int iters = 0; iters < 60; iters++) {
    ASSERT_OK(server.Stdout(&server_stdout));
    if (absl::StrContains(server_stdout, "Listening for connections on port")) {
      server_started = true;
      break;
    }
    // Sleep a bit to wait for the server to become ready.
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  ASSERT_TRUE(server_started);

  // Now connect to the server.
  SubProcess client;
  ASSERT_OK(client.Start({"curl", "-s", "localhost:8080"}));

  // Wait for the client connection to be made.
  bool matched = false;
  int32_t fd;
  for (int iters = 0; iters < 60; iters++) {
    ASSERT_OK(server.Stdout(&server_stdout));

    std::regex regex(".*Accepted connection on fd=(\\d+).*");
    std::smatch match;
    LOG(INFO) << server_stdout;
    if (std::regex_search(server_stdout, match, regex)) {
      // Get the FD of the connection from the server's logs.
      std::string fd_str = match[1];
      ASSERT_TRUE(absl::SimpleAtoi(fd_str, &fd));
      matched = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  ASSERT_TRUE(matched);

  // Now we know the bpf map key that should leak.
  uint64_t pid = server.child_pid();
  uint64_t server_bpf_map_key = (pid << 32) | fd;
  LOG(INFO) << absl::StrFormat("Server: pid=%d fd=%d key=%x", pid, fd, server_bpf_map_key);

  // Now kill the server, which should cause a BPF map entry to leak.
  LOG(INFO) << "Killing server";
  server.Signal(SIGINT);
  server.Wait();

  // At this point, server should have been traced.
  // And because it was killed, it should have leaked a BPF map entry.

  // For testing, make sure Stirling cleans up conn trackers right away.
  FLAGS_stirling_conn_tracker_cleanup_threshold = 0.0;

  // For testing, make sure Stirling cleans up BPF entries right away.
  // Without this flag, Stirling delays clean-up to accumulate a clean-up batch.
  FLAGS_stirling_conn_map_cleanup_threshold = 1;
  FLAGS_stirling_conn_stats_sampling_ratio = 1;

  DataTables data_tables(SocketTraceConnector::kTables);

  auto conn_info_map = ConnInfoMapT::Create(&source_->BCC(), "conn_info_map");

  // Confirm that the leaked BPF map entry exists.
  source_->TransferData(ctx_.get());
  EXPECT_THAT(conn_info_map->GetTableOffline(), Contains(Key(server_bpf_map_key)));

  std::this_thread::sleep_for(kInactivityPeriod);

  // This TransferData should cause the connection tracker to be marked for death.
  source_->TransferData(ctx_.get());

  // One iteration for ConnStats to approve the death.
  source_->TransferData(ctx_.get());

  // One more iteration for the tracker to be destroyed and to release the BPF map entry.
  source_->TransferData(ctx_.get());

  // Check that the leaked BPF map entry is removed.
  EXPECT_THAT(conn_info_map->GetTableOffline(), Not(Contains(Key(server_bpf_map_key))));
}

constexpr std::string_view kTCPServerPath =
    "src/stirling/testing/demo_apps/leaky_http_server/server";
// constexpr std::string_view kUnixServerPath =
// "src/stirling/testing/demo_apps/leaky_http_unix_socket_server/server";

INSTANTIATE_TEST_SUITE_P(SocketTypeSuite, BPFMapLeakTest, ::testing::Values(kTCPServerPath));

// TODO(oazizi): Add kUnixServerPath into the test suite after fixing the BPF map leak with Unix
//               domain sockets.

namespace {

int BindLoopbackListener(int* out_port) {
  int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd < 0) {
    return -1;
  }
  int reuse = 1;
  setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
    close(listen_fd);
    return -1;
  }
  if (listen(listen_fd, 16) < 0) {
    close(listen_fd);
    return -1;
  }
  socklen_t addr_len = sizeof(addr);
  if (getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) < 0) {
    close(listen_fd);
    return -1;
  }
  *out_port = ntohs(addr.sin_port);
  return listen_fd;
}

int ConnectLoopback(int port) {
  int sock_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (sock_fd < 0) {
    return -1;
  }
  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (connect(sock_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
    close(sock_fd);
    return -1;
  }
  return sock_fd;
}

bool WriteAll(int fd, std::string_view data) {
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = write(fd, data.data() + off, data.size() - off);
    if (n <= 0) {
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

Status WaitForStdoutMarker(SubProcess* proc, std::string_view marker, std::string* out) {
  for (int i = 0; i < 300; ++i) {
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

size_t CountConnInfoEntriesForPIDs(ConnInfoMapT* conn_info_map,
                                   const absl::flat_hash_set<uint32_t>& pids) {
  size_t count = 0;
  for (const auto& [pid_fd, _] : conn_info_map->GetTableOffline(/*clear_table*/ false)) {
    uint32_t pid = static_cast<uint32_t>(pid_fd >> 32);
    if (pids.contains(pid)) {
      ++count;
    }
  }
  return count;
}

class BPFMapInFlightStressTest
    : public SocketTraceBPFTestFixture</* EnableClientSideTracing */ false> {
 protected:
  void SetUp() override {
    orig_trace_static_tls_ = FLAGS_stirling_trace_static_tls_binaries;
    FLAGS_stirling_trace_static_tls_binaries = true;
    SocketTraceBPFTestFixture::SetUp();
  }

  void TearDown() override {
    SocketTraceBPFTestFixture::TearDown();
    FLAGS_stirling_trace_static_tls_binaries = orig_trace_static_tls_;
  }

  bool orig_trace_static_tls_ = false;
};

TEST_F(BPFMapInFlightStressTest, SigkillMidReadAndMidSSLReadNoBlackout) {
  FLAGS_stirling_enable_periodic_bpf_map_cleanup = false;
  FLAGS_stirling_conn_tracker_cleanup_threshold = 0.0;
  FLAGS_stirling_conn_map_cleanup_threshold = 1;
  FLAGS_stirling_conn_stats_sampling_ratio = 1;

  const std::chrono::milliseconds kInactivityPeriod{100};
  ConnTracker::set_inactivity_duration(
      std::chrono::duration_cast<std::chrono::seconds>(kInactivityPeriod));

  ConfigureBPFCapture(kProtocolHTTP, kRoleClient | kRoleServer);

  const std::filesystem::path static_tls_app = BazelRunfilePath(
      "src/stirling/source_connectors/socket_tracer/testing/wolfssl/wolfssl_static_app");
  const std::filesystem::path cert_path = BazelRunfilePath(
      "src/stirling/source_connectors/socket_tracer/testing/containers/ssl/server.crt");
  const std::filesystem::path key_path = BazelRunfilePath(
      "src/stirling/source_connectors/socket_tracer/testing/containers/ssl/server.key");
  ASSERT_TRUE(fs::Exists(static_tls_app));
  ASSERT_TRUE(fs::Exists(cert_path));
  ASSERT_TRUE(fs::Exists(key_path));

  auto conn_info_map = ConnInfoMapT::Create(&source_->BCC(), "conn_info_map");
  auto active_read_args_map = DataArgsMapT::Create(&source_->BCC(), "active_read_args_map");
  auto active_ssl_read_args_map = DataArgsMapT::Create(&source_->BCC(), "active_ssl_read_args_map");
  auto ssl_user_space_call_map =
      NestedSyscallFDMapT::Create(&source_->BCC(), "ssl_user_space_call_map");

  absl::flat_hash_set<uint32_t> churned_pids;
  constexpr int kPlainReadKillCycles = 24;
  constexpr int kSSLReadKillCycles = 8;

  // Phase 1A: SIGKILL processes blocked mid-read() on an active TCP socket.
  for (int i = 0; i < kPlainReadKillCycles; ++i) {
    int port = 0;
    int listen_fd = BindLoopbackListener(&port);
    ASSERT_GE(listen_fd, 0);

    pid_t child_pid = fork();
    ASSERT_GE(child_pid, 0);
    if (child_pid == 0) {
      close(listen_fd);
      int sock_fd = ConnectLoopback(port);
      if (sock_fd < 0) {
        _exit(1);
      }
      constexpr std::string_view kReq =
          "GET /inflight HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n";
      if (!WriteAll(sock_fd, kReq)) {
        _exit(1);
      }
      char buf[64];
      ssize_t n = read(sock_fd, buf, sizeof(buf));
      PX_UNUSED(n);
      _exit(0);
    }

    churned_pids.insert(static_cast<uint32_t>(child_pid));

    struct sockaddr_in peer = {};
    socklen_t peer_len = sizeof(peer);
    int peer_fd = accept(listen_fd, reinterpret_cast<struct sockaddr*>(&peer), &peer_len);
    ASSERT_GE(peer_fd, 0);

    char req_buf[256];
    ASSERT_GT(read(peer_fd, req_buf, sizeof(req_buf)), 0);

    const uint64_t child_pid_tgid =
        (static_cast<uint64_t>(child_pid) << 32) | static_cast<uint32_t>(child_pid);
    bool trapped_in_read = false;
    for (int poll = 0; poll < 80; ++poll) {
      if (active_read_args_map->GetValue(child_pid_tgid).ok()) {
        trapped_in_read = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(trapped_in_read);

    ASSERT_EQ(kill(child_pid, SIGKILL), 0);
    int status = 0;
    ASSERT_EQ(waitpid(child_pid, &status, 0), child_pid);
    close(peer_fd);
    close(listen_fd);
  }

  // Phase 1B: SIGKILL TLS server processes blocked mid-SSL_read().
  SSL_library_init();
  SSL_CTX* client_ctx = SSL_CTX_new(TLS_client_method());
  ASSERT_NE(client_ctx, nullptr);
  SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, nullptr);

  for (int i = 0; i < kSSLReadKillCycles; ++i) {
    SubProcess tls_server;
    ASSERT_OK(tls_server.Start({static_tls_app.string(), "--mode=server", "--port=0",
                                absl::StrCat("--cert=", cert_path.string()),
                                absl::StrCat("--key=", key_path.string()), "--num_conns=1",
                                "--num_requests=2"}));
    std::string server_out;
    ASSERT_OK(WaitForStdoutMarker(&tls_server, "READY ", &server_out));
    int tls_port = ParsePortAfterMarker(server_out, "READY ");

    const uint32_t tls_pid = static_cast<uint32_t>(tls_server.child_pid());
    churned_pids.insert(tls_pid);

    // Deploy static TLS uprobes and register tls_pid in openssl_source_map.
    RefreshContext(/* blocking_deploy_uprobes */ true);

    int client_fd = ConnectLoopback(tls_port);
    ASSERT_GE(client_fd, 0);
    SSL* ssl = SSL_new(client_ctx);
    ASSERT_NE(ssl, nullptr);
    ASSERT_EQ(SSL_set_fd(ssl, client_fd), 1);
    ASSERT_EQ(SSL_connect(ssl), 1);

    // Complete request #1 so the server enters its second blocking SSL_read() call.
    const std::string kWarmupReq =
        "GET /tls-warmup HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n";
    ASSERT_GT(SSL_write(ssl, kWarmupReq.data(), static_cast<int>(kWarmupReq.size())), 0);
    char resp_buf[512];
    ASSERT_GT(SSL_read(ssl, resp_buf, sizeof(resp_buf)), 0);

    const uint64_t tls_pid_tgid = (static_cast<uint64_t>(tls_pid) << 32) | tls_pid;
    bool trapped_in_ssl_read = false;
    for (int poll = 0; poll < 100; ++poll) {
      if (ssl_user_space_call_map->GetValue(tls_pid_tgid).ok() &&
          active_ssl_read_args_map->GetValue(tls_pid_tgid).ok()) {
        trapped_in_ssl_read = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    EXPECT_TRUE(trapped_in_ssl_read);

    tls_server.Kill();
    tls_server.Wait();

    // Because SIGKILL skips user-space return, uretprobe never ran and the entry remains until
    // LRU eviction or (tgid, pid) reuse detection.
    EXPECT_OK(ssl_user_space_call_map->GetValue(tls_pid_tgid));

    SSL_free(ssl);
    close(client_fd);
  }
  SSL_CTX_free(client_ctx);

  // Phase 2: Verify transient LRU maps stay bounded and conn_info_map entries are reclaimed.
  EXPECT_LE(active_read_args_map->GetTableOffline().size(), active_read_args_map->capacity());
  EXPECT_LE(active_ssl_read_args_map->GetTableOffline().size(),
            active_ssl_read_args_map->capacity());
  EXPECT_LE(ssl_user_space_call_map->GetTableOffline().size(), ssl_user_space_call_map->capacity());

  for (int iter = 0; iter < 30; ++iter) {
    RefreshContext();
    source_->TransferData(ctx_.get());
    if (CountConnInfoEntriesForPIDs(conn_info_map.get(), churned_pids) == 0) {
      break;
    }
    std::this_thread::sleep_for(kInactivityPeriod);
  }
  EXPECT_EQ(CountConnInfoEntriesForPIDs(conn_info_map.get(), churned_pids), 0U);

  // Phase 3: Spawn a plaintext HTTP server, simulate (tgid, pid) reuse from a dead SIGKILLed
  // SSL_read caller in ssl_user_space_call_map, and verify 100% plaintext capture with zero
  // ssl=true poisoning.
  constexpr int kNumPlainRequests = 5;
  int plain_port = 0;
  int plain_listen_fd = BindLoopbackListener(&plain_port);
  ASSERT_GE(plain_listen_fd, 0);

  pid_t plain_pid = fork();
  ASSERT_GE(plain_pid, 0);
  if (plain_pid == 0) {
    for (int r = 0; r < kNumPlainRequests; ++r) {
      struct sockaddr_in peer = {};
      socklen_t peer_len = sizeof(peer);
      int conn_fd = accept(plain_listen_fd, reinterpret_cast<struct sockaddr*>(&peer), &peer_len);
      if (conn_fd < 0) {
        _exit(1);
      }
      char req_buf[512];
      ssize_t n = read(conn_fd, req_buf, sizeof(req_buf));
      if (n <= 0) {
        close(conn_fd);
        _exit(1);
      }
      constexpr std::string_view kPlainResp =
          "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\nok";
      if (!WriteAll(conn_fd, kPlainResp)) {
        close(conn_fd);
        _exit(1);
      }
      close(conn_fd);
    }
    close(plain_listen_fd);
    _exit(0);
  }
  close(plain_listen_fd);
  churned_pids.insert(static_cast<uint32_t>(plain_pid));

  // Inject a stale ssl_user_space_call_map entry with a mismatched start_boottime on plain_pid's
  // exact (tgid, pid), reproducing PID wrap onto a recycled plaintext process.
  const uint64_t plain_pid_tgid =
      (static_cast<uint64_t>(plain_pid) << 32) | static_cast<uint32_t>(plain_pid);
  struct nested_syscall_fd_t stale_ssl_entry = {};
  stale_ssl_entry.start_boottime = 1ULL;
  stale_ssl_entry.fd = -1;
  stale_ssl_entry.mismatched_fds = 0;
  ASSERT_OK(ssl_user_space_call_map->SetValue(plain_pid_tgid, stale_ssl_entry));
  ASSERT_OK(ssl_user_space_call_map->GetValue(plain_pid_tgid));

  for (int r = 0; r < kNumPlainRequests; ++r) {
    int cfd = ConnectLoopback(plain_port);
    ASSERT_GE(cfd, 0);
    const std::string req = absl::StrFormat(
        "GET /plain-after-sigkill-%d HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", r);
    ASSERT_TRUE(WriteAll(cfd, req));
    char resp[256];
    ASSERT_GT(read(cfd, resp, sizeof(resp)), 0);
    close(cfd);
  }

  int plain_status = 0;
  ASSERT_EQ(waitpid(plain_pid, &plain_status, 0), plain_pid);
  ASSERT_TRUE(WIFEXITED(plain_status));
  EXPECT_EQ(WEXITSTATUS(plain_status), 0);

  // Stale ssl_user_space_call_map entry must have been evicted upon first socket syscall.
  EXPECT_NOT_OK(ssl_user_space_call_map->GetValue(plain_pid_tgid));

  std::vector<protocols::http::Record> plain_records;
  std::vector<bool> plain_encrypted;
  for (int iter = 0; iter < 15 && plain_records.size() < static_cast<size_t>(kNumPlainRequests);
       ++iter) {
    RefreshContext();
    source_->TransferData(ctx_.get());
    for (const auto& tablet : ConsumeRecords(SocketTraceConnector::kHTTPTableNum)) {
      const types::ColumnWrapperRecordBatch& rb = tablet.records;
      std::vector<size_t> idxs = FindRecordIdxMatchesPID(rb, kHTTPUPIDIdx, plain_pid);
      auto batch_records = ToRecordVector<protocols::http::Record>(rb, idxs);
      auto batch_enc = GetEncrypted(rb, kHTTPEncryptedIdx, idxs);
      plain_records.insert(plain_records.end(), batch_records.begin(), batch_records.end());
      plain_encrypted.insert(plain_encrypted.end(), batch_enc.begin(), batch_enc.end());
    }
    if (plain_records.size() < static_cast<size_t>(kNumPlainRequests)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }

  EXPECT_THAT(plain_records, SizeIs(kNumPlainRequests));
  EXPECT_THAT(plain_encrypted, Each(Eq(false)));

  for (int iter = 0; iter < 30; ++iter) {
    RefreshContext();
    source_->TransferData(ctx_.get());
    if (CountConnInfoEntriesForPIDs(conn_info_map.get(), churned_pids) == 0) {
      break;
    }
    std::this_thread::sleep_for(kInactivityPeriod);
  }

  const size_t bpf_map_entries_delta =
      CountConnInfoEntriesForPIDs(conn_info_map.get(), churned_pids);
  const int churn_cycles = kPlainReadKillCycles + kSSLReadKillCycles;
  EXPECT_EQ(bpf_map_entries_delta, 0U);

  std::cout << "PEM_KPI: bpf_map_entries_delta=" << bpf_map_entries_delta
            << " churn_cycles=" << churn_cycles << std::endl;
}

}  // namespace

}  // namespace stirling
}  // namespace px
