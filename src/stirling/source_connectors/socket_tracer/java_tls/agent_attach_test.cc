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

#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_replace.h>
#include <absl/strings/str_split.h>
#include <absl/strings/substitute.h>

#include "src/common/exec/subprocess.h"
#include "src/common/fs/fs_wrapper.h"
#include "src/common/system/proc_pid_path.h"
#include "src/common/testing/temp_dir.h"
#include "src/stirling/source_connectors/perf_profiler/java/attach.h"
#include "src/stirling/source_connectors/perf_profiler/testing/testing.h"
#include "src/stirling/testing/common.h"

DECLARE_string(stirling_profiler_px_jattach_path);

namespace px {
namespace stirling {

using ::px::stirling::profiler::testing::GetPxJattachFlagValueForTesting;
using ::px::system::ProcPidPath;
using ::px::testing::BazelRunfilePath;
using ::px::testing::TempDir;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::Field;
using ::testing::Gt;
using ::testing::HasSubstr;
using ::testing::Not;

namespace {

// The request that the client of the test app sends to the server of the given mode, and the
// response that it gets.
std::string Request(std::string_view mode) {
  return absl::Substitute("GET /$0 HTTP/1.1\r\nHost: localhost\r\n\r\n", mode);
}

std::string Response(std::string_view mode) {
  const std::string head = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n";
  const std::string body = absl::Substitute("served-by=$0", mode);
  return absl::Substitute("$0Content-Length: $1\r\n\r\n$2", head, body.size(), body);
}

// The length of the write that the test app attempts with a range outside of its array.
constexpr uint64_t kInvalidWriteBytes = 8;

// One call of a hand-off function of the agent's native library, as the hand-off recorder
// prints it.
struct Handoff {
  std::string fn;
  uint64_t engine = 0;
  uint64_t tag = 0;
  uint64_t len = 0;
  std::string data;
};

void PrintTo(const Handoff& h, std::ostream* os) {
  char const* const fmt = "{fn=$0 engine=$1 tag=$2 len=$3 data=$4}";
  *os << absl::Substitute(fmt, h.fn, h.engine, h.tag, h.len, h.data);
}

// Parses the lines that the hand-off recorder adds to the output of the test app:
//   HANDOFF fn=<name> engine=<id> tag=<tag> len=<length> data=<the first bytes of the data>
std::vector<Handoff> ParseHandoffs(std::string_view output) {
  auto value = [](std::string_view field) { return field.substr(field.find('=') + 1); };

  std::vector<Handoff> handoffs;
  // The last line may not be complete yet.
  output = output.substr(0, output.rfind('\n') + 1);
  for (const std::string_view line : absl::StrSplit(output, '\n')) {
    const std::vector<std::string_view> fields = absl::StrSplit(line, absl::MaxSplits(' ', 5));
    if (fields.size() != 6 || fields[0] != "HANDOFF") {
      continue;
    }
    Handoff h;
    h.fn = value(fields[1]);
    CHECK(absl::SimpleAtoi(value(fields[2]), &h.engine)) << line;
    CHECK(absl::SimpleAtoi(value(fields[3]), &h.tag)) << line;
    CHECK(absl::SimpleAtoi(value(fields[4]), &h.len)) << line;
    h.data = value(fields[5]);
    handoffs.push_back(h);
  }
  return handoffs;
}

// Matches the hand-off of text by the function fn. The recorder prints a dot for every byte that
// is not printable.
auto IsHandoff(std::string_view fn, std::string_view text) {
  const std::string data = absl::StrReplaceAll(text, {{"\r", "."}, {"\n", "."}});
  return AllOf(Field(&Handoff::fn, std::string(fn)),
               Field(&Handoff::len, static_cast<uint64_t>(text.size())),
               Field(&Handoff::data, data));
}

}  // namespace

// Runs the test app, a JVM that keeps sending itself HTTPS requests over each API of the JDK's TLS
// implementation, with the hand-off recorder preloaded. The recorder prints what the agent hands
// to the tracer, so that the tests see the agent work without a uprobe.
class JavaTLSAgentTest : public ::testing::Test {
 protected:
  void StartApp(const std::vector<std::string>& jvm_flags = {}) {
    const std::filesystem::path dir = "src/stirling/source_connectors/socket_tracer/java_tls";
    agent_jar_ = BazelRunfilePath(dir / "coroot-java-tls-agent.jar").string();
    native_lib_ = BazelRunfilePath(dir / "libcoroot_java_tls.so").string();
    FLAGS_stirling_profiler_px_jattach_path = GetPxJattachFlagValueForTesting();

    std::vector<std::string> args = {
        "/usr/bin/env",
        "LD_PRELOAD=" + BazelRunfilePath(dir / "testing" / "libhandoff_recorder.so").string(),
        BazelRunfilePath(dir / "testing" / "tls_test_app").string(),
    };
    for (const std::string& flag : jvm_flags) {
      args.push_back("--jvm_flag=" + flag);
    }
    args.push_back("loop");
    args.push_back(BazelRunfilePath(dir / "testing" / "server.crt").string());
    args.push_back(BazelRunfilePath(dir / "testing" / "server.key").string());
    ASSERT_OK(app_.Start(args, /* stderr_to_stdout */ true));
    started_ = true;

    const uint32_t pid = app_.child_pid();
    ASSERT_OK_AND_ASSIGN(const uint64_t start_time, system::GetPIDStartTimeTicks(ProcPidPath(pid)));
    upid_ = {{pid}, start_time};

    // A round of requests that the app has answered shows that the JVM has started up.
    ASSERT_TRUE(WaitFor([&] { return Rounds() >= 1; })) << output_;
  }

  void TearDown() override {
    if (started_) {
      app_.Kill();
      app_.Wait();
    }
    // The JVM runs in the mount namespace of the test, so its /tmp is the /tmp of the test.
    std::error_code ec;
    std::filesystem::remove_all(java::JavaTLSAgentArtifactsPath(upid_), ec);
  }

  // Reads the output of the app until done() holds. Returns false if that takes too long.
  bool WaitFor(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline) {
      PX_CHECK_OK(app_.Stdout(&output_));
      if (done()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
  }

  // Waits for the app to finish the given number of rounds of requests from now on.
  bool WaitForRounds(int rounds) {
    PX_CHECK_OK(app_.Stdout(&output_));
    const int target = Rounds() + rounds;
    return WaitFor([&] { return Rounds() >= target; });
  }

  // The number of rounds of requests for which the app got the responses that it expects.
  int Rounds() const {
    int rounds = 0;
    for (const std::string_view line : absl::StrSplit(output_, '\n')) {
      rounds += absl::StartsWith(line, "ROUND ") && absl::EndsWith(line, " ok");
    }
    return rounds;
  }

  // Loads the agent the way Stirling does. Returns whether px_jattach reports the agent as loaded.
  bool Attach() {
    java::AgentAttacher attacher(upid_, agent_jar_, native_lib_);
    while (!attacher.Finished()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return attacher.attached();
  }

  bool NativeLibIsMapped() const {
    const std::string maps = ReadFileToString(ProcPidPath(upid_.pid, "maps")).ConsumeValueOrDie();
    return absl::StrContains(maps, "/libcoroot_java_tls.so");
  }

  SubProcess app_;
  bool started_ = false;
  struct upid_t upid_ = {};
  std::string agent_jar_;
  std::string native_lib_;
  std::string output_;
};

TEST_F(JavaTLSAgentTest, HandsOffThePlaintextOfEveryAPI) {
  ASSERT_NO_FATAL_FAILURE(StartApp());
  // Without the agent, nothing calls the hand-off functions.
  EXPECT_THAT(output_, Not(HasSubstr("HANDOFF")));

  ASSERT_TRUE(Attach()) << output_;
  EXPECT_TRUE(NativeLibIsMapped());

  // The app works as before, and the agent adds nothing to its output.
  ASSERT_TRUE(WaitForRounds(3)) << output_;
  EXPECT_THAT(output_, Not(HasSubstr("FAILED")));
  EXPECT_THAT(output_, Not(HasSubstr("[coroot]")));

  const std::vector<Handoff> handoffs = ParseHandoffs(output_);

  // In every round, the app also writes with arguments that the JDK rejects. Those writes fail
  // as they do without the agent, or the round would have failed, and nothing is handed off.
  EXPECT_THAT(handoffs, Not(Contains(AllOf(Field(&Handoff::fn, "write_enter"),
                                           Field(&Handoff::len, kInvalidWriteBytes)))));

  // The client of the app uses SSLSocket, whatever the API of the server.
  for (const std::string_view mode : {"socket", "engine_heap", "engine_direct"}) {
    EXPECT_THAT(handoffs, Contains(IsHandoff("write_enter", Request(mode))));
    EXPECT_THAT(handoffs, Contains(IsHandoff("read_exit", Response(mode))));
  }

  // The server that uses SSLSocket.
  EXPECT_THAT(handoffs, Contains(IsHandoff("read_exit", Request("socket"))));
  EXPECT_THAT(handoffs, Contains(IsHandoff("write_enter", Response("socket"))));

  // The servers that use SSLEngine.
  for (const std::string_view mode : {"engine_heap", "engine_direct"}) {
    // A read comes with the tag of the TLS record that it was decrypted from. The tracer finds
    // the socket of an engine through that tag.
    EXPECT_THAT(handoffs, Contains(AllOf(IsHandoff("engine_read", Request(mode)),
                                         Field(&Handoff::tag, Gt(0U)))));
    EXPECT_THAT(handoffs, Contains(IsHandoff("engine_write", Response(mode))));

    // A response is handed off with the engine that its request was handed off with. That is
    // how the tracer knows that both belong to one connection.
    for (const Handoff& h : handoffs) {
      if (::testing::Matches(IsHandoff("engine_write", Response(mode)))(h)) {
        EXPECT_THAT(handoffs, Contains(AllOf(IsHandoff("engine_read", Request(mode)),
                                             Field(&Handoff::engine, h.engine))));
      }
    }
  }
}

TEST_F(JavaTLSAgentTest, LoadsTheAgentOnce) {
  ASSERT_NO_FATAL_FAILURE(StartApp());
  ASSERT_TRUE(Attach()) << output_;

  // A second request, as after a restart of Stirling, finds the agent loaded and leaves the JVM
  // and the files of the agent alone.
  EXPECT_TRUE(Attach()) << output_;
  ASSERT_TRUE(WaitForRounds(3)) << output_;
  EXPECT_THAT(output_, Not(HasSubstr("FAILED")));
}

TEST_F(JavaTLSAgentTest, DoesNotUseADirectoryThatExists) {
  ASSERT_NO_FATAL_FAILURE(StartApp());

  // Someone else with access to the /tmp of the JVM has prepared the directory of the agent.
  const std::filesystem::path artifacts = java::JavaTLSAgentArtifactsPath(upid_);
  ASSERT_OK(fs::CreateDirectories(artifacts));

  EXPECT_FALSE(Attach());
  EXPECT_FALSE(NativeLibIsMapped());
  EXPECT_OK_AND_EQ(fs::IsEmpty(artifacts), true);
}

TEST_F(JavaTLSAgentTest, DoesNotWriteThroughASymlink) {
  ASSERT_NO_FATAL_FAILURE(StartApp());

  // The directory of the agent is a symlink that leads elsewhere.
  TempDir elsewhere;
  ASSERT_OK(fs::CreateSymlink(elsewhere.path(), java::JavaTLSAgentArtifactsPath(upid_)));

  EXPECT_FALSE(Attach());
  EXPECT_FALSE(NativeLibIsMapped());
  EXPECT_OK_AND_EQ(fs::IsEmpty(elsewhere.path()), true);
}

TEST_F(JavaTLSAgentTest, LeavesAJVMAloneThatDoesNotTakeAgents) {
  ASSERT_NO_FATAL_FAILURE(StartApp({"-XX:+DisableAttachMechanism"}));

  EXPECT_FALSE(Attach());
  EXPECT_FALSE(fs::Exists(java::JavaTLSAgentArtifactsPath(upid_)));

  // Such a JVM answers the request to load an agent with a thread dump on stdout.
  ASSERT_TRUE(WaitForRounds(3)) << output_;
  EXPECT_THAT(output_, Not(HasSubstr("Full thread dump")));
}

TEST_F(JavaTLSAgentTest, LeavesAJVMAloneThatDoesNotHandleSIGQUIT) {
  ASSERT_NO_FATAL_FAILURE(StartApp({"-Xrs"}));

  EXPECT_FALSE(Attach());
  EXPECT_FALSE(fs::Exists(java::JavaTLSAgentArtifactsPath(upid_)));

  // The JVM is still there.
  EXPECT_TRUE(WaitForRounds(3)) << output_;
}

}  // namespace stirling
}  // namespace px
