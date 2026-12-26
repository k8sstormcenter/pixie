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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_replace.h>
#include <absl/strings/str_split.h>
#include <absl/strings/substitute.h>

#include "src/common/base/file.h"
#include "src/common/exec/subprocess.h"
#include "src/common/fs/fs_wrapper.h"
#include "src/common/system/proc_pid_path.h"
#include "src/common/testing/testing.h"
#include "src/shared/types/column_wrapper.h"
#include "src/stirling/source_connectors/perf_profiler/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/bcc_bpf_intf/socket_trace.hpp"
#include "src/stirling/source_connectors/socket_tracer/protocols/http/parse.h"
#include "src/stirling/source_connectors/socket_tracer/socket_trace_connector.h"
#include "src/stirling/source_connectors/socket_tracer/testing/protocol_checkers.h"
#include "src/stirling/source_connectors/socket_tracer/testing/socket_trace_bpf_test_fixture.h"
#include "src/stirling/testing/common.h"

DECLARE_string(stirling_profiler_px_jattach_path);

namespace px {
namespace stirling {

using ::px::stirling::testing::FindRecordIdxMatchesPID;
using ::px::system::ProcPidPath;
using ::px::testing::BazelRunfilePath;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;

namespace {

constexpr std::string_view kPlainMode = "plain";

// The app sends a header of 20,000 bytes, of which the table shows this much at least.
constexpr size_t kShownHeaderBytes = 8000;
constexpr size_t kLongBodyBytes = 40000;

// Returns text of the given length that does not repeat itself, as the test app does.
std::string Filler(size_t length) {
  std::string text;
  for (int i = 0; text.size() < length; ++i) {
    absl::StrAppend(&text, i, ",");
  }
  text.resize(length);
  return text;
}

std::string Body(std::string_view mode, bool is_long) {
  const std::string body = absl::StrCat("served-by=", mode);
  return is_long ? absl::StrCat(body, Filler(kLongBodyBytes - body.size())) : body;
}

// One row of the HTTP table.
struct Row {
  int64_t role;
  bool encrypted;
  int64_t local_port;
  int64_t remote_port;
  std::string path;
  std::string req_headers;
  int64_t resp_status;
  std::string resp_body;
};

void PrintTo(const Row& r, std::ostream* os) {
  *os << absl::Substitute(
      "{role=$0 encrypted=$1 local_port=$2 remote_port=$3 path=$4 req_headers=$5 bytes status=$6 "
      "resp_body=$7 bytes: $8}",
      r.role, r.encrypted, r.local_port, r.remote_port, r.path, r.req_headers.size(), r.resp_status,
      r.resp_body.size(), r.resp_body.substr(0, 64));
}

int64_t CountOpenPerfEventFDs() {
  int64_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
    const auto link_or = fs::ReadSymlink(entry.path());
    count += link_or.ok() && absl::StrContains(link_or.ValueOrDie().string(), "perf_event");
  }
  return count;
}

}  // namespace

// Traces a JVM that keeps sending itself HTTP requests, over each API of the JDK's TLS
// implementation and without TLS. The JVM is the client and the server of every request, so that
// each one is traced twice.
class JavaTLSTraceBPFTest
    : public testing::SocketTraceBPFTestFixture</* TClientSideTracing */ true> {
 protected:
  void SetUp() override {
    const std::filesystem::path dir = "src/stirling/source_connectors/socket_tracer/java_tls";
    FLAGS_stirling_enable_java_tls_tracing = true;
    FLAGS_stirling_java_tls_agent_jar =
        BazelRunfilePath(dir / "coroot-java-tls-agent.jar").string();
    FLAGS_stirling_java_tls_native_lib = BazelRunfilePath(dir / "libcoroot_java_tls.so").string();
    FLAGS_stirling_profiler_px_jattach_path = profiler::testing::GetPxJattachFlagValueForTesting();
    FLAGS_http_body_limit_bytes = 2 * kLongBodyBytes;
    FLAGS_max_body_bytes = 2 * kLongBodyBytes;
    SocketTraceBPFTestFixture::SetUp();
  }

  void TearDown() override {
    StopApp();
    SocketTraceBPFTestFixture::TearDown();
    FLAGS_stirling_enable_java_tls_tracing = false;
  }

  void StartApp(const std::vector<std::string>& jvm_flags = {}) {
    const std::filesystem::path dir =
        "src/stirling/source_connectors/socket_tracer/java_tls/testing";
    std::vector<std::string> args = {BazelRunfilePath(dir / "tls_test_app").string()};
    for (const std::string& flag : jvm_flags) {
      args.push_back("--jvm_flag=" + flag);
    }
    args.push_back("loop");
    args.push_back(BazelRunfilePath(dir / "server.crt").string());
    args.push_back(BazelRunfilePath(dir / "server.key").string());
    app_ = std::make_unique<SubProcess>();
    output_.clear();
    ASSERT_OK(app_->Start(args, /* stderr_to_stdout */ true));
    app_is_running_ = true;
    ASSERT_TRUE(WaitFor([&] { return absl::StrContains(output_, "ROUND 1 ok"); })) << output_;
  }

  void StopApp() {
    if (app_is_running_) {
      app_->Kill();
      app_->Wait();
      app_is_running_ = false;
    }
  }

  // Collects the output of the app and the rows of its requests until done() holds.
  bool WaitFor(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    while (std::chrono::steady_clock::now() < deadline) {
      PX_CHECK_OK(app_->Stdout(&output_));
      ReadRows();
      if (done()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return false;
  }

  void WaitForRounds(int rounds) {
    PX_CHECK_OK(app_->Stdout(&output_));
    const int target = Rounds() + rounds;
    EXPECT_TRUE(WaitFor([&] { return Rounds() >= target; })) << output_;
  }

  int Rounds() const {
    int rounds = 0;
    for (const std::string_view line : absl::StrSplit(output_, '\n')) {
      rounds += absl::StartsWith(line, "ROUND ") && absl::EndsWith(line, " ok");
    }
    return rounds;
  }

  void ReadRows() {
    absl::base_internal::SpinLockHolder lock(&socket_tracer_state_lock_);
    for (const TaggedRecordBatch& batch : ConsumeRecords(kHTTPTableNum)) {
      const types::ColumnWrapperRecordBatch& rb = batch.records;
      for (const size_t i : FindRecordIdxMatchesPID(rb, kHTTPUPIDIdx, app_->child_pid())) {
        rows_.push_back({
            .role = rb[kHTTPTraceRoleIdx]->Get<types::Int64Value>(i).val,
            .encrypted = rb[kHTTPEncryptedIdx]->Get<types::BoolValue>(i).val,
            .local_port = rb[kHTTPLocalPortIdx]->Get<types::Int64Value>(i).val,
            .remote_port = rb[kHTTPRemotePortIdx]->Get<types::Int64Value>(i).val,
            .path = rb[kHTTPReqPathIdx]->Get<types::StringValue>(i),
            .req_headers = rb[kHTTPReqHeadersIdx]->Get<types::StringValue>(i),
            .resp_status = rb[kHTTPRespStatusIdx]->Get<types::Int64Value>(i).val,
            .resp_body = rb[kHTTPRespBodyIdx]->Get<types::StringValue>(i),
        });
      }
    }
  }

  // The port that the server of the given mode listens on.
  int64_t Port(std::string_view mode) const {
    const std::string name = absl::StrCat(" ", mode, "=");
    const size_t begin = output_.find(name) + name.size();
    int64_t port = 0;
    CHECK(
        absl::SimpleAtoi(output_.substr(begin, output_.find_first_of(" \n", begin) - begin), &port))
        << output_;
    return port;
  }

  // Whether all of the requests to the given server were traced, on both sides: the short and the
  // long one, each over a socket of its own and over one that was connected before.
  bool HasAllRequests(std::string_view mode) const {
    std::set<std::tuple<int64_t, std::string>> seen;
    for (const Row& r : rows_) {
      if (absl::StrContains(r.path, mode)) {
        seen.emplace(r.role, r.path);
      }
    }
    return seen.size() == 8;
  }

  // Checks that a row shows exactly what the app has sent, on the connection that it was sent on.
  void CheckRow(const Row& r, std::string_view mode) const {
    SCOPED_TRACE(::testing::PrintToString(r));
    const bool is_long = absl::StartsWith(r.path, "/long-");
    EXPECT_EQ(r.encrypted, mode != kPlainMode);
    EXPECT_EQ(r.resp_status, 200);
    EXPECT_TRUE(r.resp_body == Body(mode, is_long));
    EXPECT_EQ(absl::StrContains(r.req_headers, Filler(kShownHeaderBytes)), is_long);
    EXPECT_EQ(r.role == kRoleClient ? r.remote_port : r.local_port, Port(mode));
  }

  bool AgentIsLoaded() const {
    return absl::StrContains(
        ReadFileToString(ProcPidPath(app_->child_pid(), "maps")).ConsumeValueOrDie(),
        "/libcoroot_java_tls.so");
  }

  std::unique_ptr<SubProcess> app_ = std::make_unique<SubProcess>();
  bool app_is_running_ = false;
  std::string output_;
  std::vector<Row> rows_;
};

class JavaTLSDiagTest : public JavaTLSTraceBPFTest {
 protected:
  void Loop(const std::vector<std::string>& jvm_flags) {
    constexpr int kStarts = 14;
    int num_bad = 0;
    StartTransferDataThread();
    for (int start = 0; start < kStarts; ++start) {
      {
        absl::base_internal::SpinLockHolder lock(&socket_tracer_state_lock_);
        DiagLog().clear();
        rows_.clear();
      }
      ASSERT_NO_FATAL_FAILURE(StartApp(jvm_flags));
      WaitForRounds(6);
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      ReadRows();
      const bool bad = std::any_of(rows_.begin(), rows_.end(), [](const Row& r) {
        return r.local_port < 0 || r.remote_port < 0;
      });
      num_bad += bad;
      LOG(INFO) << "DIAG start " << start << " pid " << app_->child_pid() << " rows "
                << rows_.size() << (bad ? " BAD" : " good");
      if (bad && num_bad <= 4) {
        absl::base_internal::SpinLockHolder lock(&socket_tracer_state_lock_);
        for (const Row& r : rows_) {
          std::cout << "DIAG-ROW " << ::testing::PrintToString(r).substr(0, 130) << "\n";
        }
        const std::string pid = std::to_string(app_->child_pid());
        for (const std::string& line : DiagLog()) {
          if (absl::StrContains(line, "poll") || absl::StrContains(line, "LOST") ||
              absl::StrContains(line, pid)) {
            std::cout << "DIAG-LOG " << line << "\n";
          }
        }
      }
      StopApp();
    }
    StopTransferDataThread();
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fdinfo")) {
      const std::string info = ReadFileToString(entry.path()).ValueOr("");
      if (absl::StrContains(info, "recursion_misses:") &&
          !absl::StrContains(info, "recursion_misses:\t0\n")) {
        std::cout << "DIAG-MISSES " << absl::StrReplaceAll(info, {{"\n", " "}}) << "\n";
      }
    }
    EXPECT_EQ(num_bad, -1) << "DIAG " << num_bad << " of " << kStarts << " starts are bad";
  }
};

TEST_F(JavaTLSDiagTest, AgentRefused) { Loop({"-XX:+DisableAttachMechanism"}); }

TEST_F(JavaTLSDiagTest, AgentLoaded) { Loop({}); }

TEST_F(JavaTLSDiagTest, SwitchedOff) {
  FLAGS_stirling_enable_java_tls_tracing = false;
  Loop({});
}

TEST_F(JavaTLSTraceBPFTest, DISABLED_TracesEveryAPI) {
  StartTransferDataThread();
  ASSERT_NO_FATAL_FAILURE(StartApp());

  EXPECT_TRUE(WaitFor([&] {
    return HasAllRequests("socket") && HasAllRequests("engine_heap") &&
           HasAllRequests("engine_direct") && HasAllRequests(kPlainMode);
  })) << ::testing::PrintToString(rows_);
  EXPECT_TRUE(AgentIsLoaded());

  // From here on, no request is missing and none is wrong.
  WaitForRounds(1);
  rows_.clear();
  WaitForRounds(10);
  StopTransferDataThread();
  ReadRows();

  EXPECT_THAT(output_, Not(HasSubstr("FAILED")));
  for (const std::string_view mode : {"socket", "engine_heap", "engine_direct", "plain"}) {
    int num_rows = 0;
    for (const Row& r : rows_) {
      if (absl::StrContains(r.path, mode)) {
        ++num_rows;
        CheckRow(r, mode);
      }
    }
    // Every round has two requests to each server, and each of them has two sides.
    EXPECT_GE(num_rows, 10 * 2 * 2 - 4) << mode;
  }
}

TEST_F(JavaTLSTraceBPFTest, DISABLED_LeavesNoProbeBehind) {
  StartTransferDataThread();
  const int64_t num_probes = CountOpenPerfEventFDs();
  ASSERT_NO_FATAL_FAILURE(StartApp());
  ASSERT_TRUE(WaitFor([&] { return HasAllRequests("socket"); }));
  EXPECT_EQ(CountOpenPerfEventFDs(), num_probes + 4);

  StopApp();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (CountOpenPerfEventFDs() != num_probes && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }
  EXPECT_EQ(CountOpenPerfEventFDs(), num_probes);
  StopTransferDataThread();
}

TEST_F(JavaTLSTraceBPFTest, DISABLED_TracesTheRestOfAJVMThatDoesNotTakeAgents) {
  StartTransferDataThread();
  ASSERT_NO_FATAL_FAILURE(StartApp({"-XX:+DisableAttachMechanism"}));

  EXPECT_TRUE(WaitFor([&] { return HasAllRequests(kPlainMode); }));
  WaitForRounds(10);
  StopTransferDataThread();
  ReadRows();

  EXPECT_FALSE(AgentIsLoaded());
  EXPECT_THAT(rows_, Not(IsEmpty()));
  for (const Row& r : rows_) {
    CheckRow(r, kPlainMode);
  }
}

TEST_F(JavaTLSTraceBPFTest, DISABLED_IsOffUnlessItIsSwitchedOn) {
  FLAGS_stirling_enable_java_tls_tracing = false;
  StartTransferDataThread();
  ASSERT_NO_FATAL_FAILURE(StartApp());

  EXPECT_TRUE(WaitFor([&] { return HasAllRequests(kPlainMode); }));
  WaitForRounds(10);
  StopTransferDataThread();
  ReadRows();

  EXPECT_FALSE(AgentIsLoaded());
  for (const Row& r : rows_) {
    CheckRow(r, kPlainMode);
  }
}

}  // namespace stirling
}  // namespace px
