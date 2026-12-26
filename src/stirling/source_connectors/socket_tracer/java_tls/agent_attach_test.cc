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
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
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
using ::testing::ContainsRegex;
using ::testing::Field;
using ::testing::Gt;
using ::testing::HasSubstr;
using ::testing::Not;

namespace {

// Returns text of the given length that does not repeat itself, as the test app does.
std::string Filler(size_t length) {
  std::string text;
  for (int i = 0; text.size() < length; ++i) {
    absl::StrAppend(&text, i, ",");
  }
  text.resize(length);
  return text;
}

// What the client of the test app sends to the server that uses the given API, and the response
// that it gets. A long message takes several TLS records.
std::string Request(std::string_view mode, bool is_long, bool layered) {
  constexpr size_t kLongHeaderBytes = 20000;
  return absl::StrCat("GET /", is_long ? "long-" : "", mode, layered ? "?layered" : "",
                      " HTTP/1.1\r\nHost: localhost\r\n",
                      is_long ? absl::StrCat("X-Filler: ", Filler(kLongHeaderBytes), "\r\n") : "",
                      "\r\n");
}

std::string Response(std::string_view mode, bool is_long) {
  constexpr size_t kLongBodyBytes = 40000;
  std::string body = absl::StrCat("served-by=", mode);
  if (is_long) {
    body += Filler(kLongBodyBytes - body.size());
  }
  return absl::StrCat("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: ",
                      body.size(), "\r\n\r\n", body);
}

// The length of the writes that the JDK rejects.
constexpr uint64_t kInvalidWriteBytes = 8;

// The most that the agent hands off with one call.
constexpr uint64_t kMaxHandoffBytes = 16384;

// One call of a hand-off function of the agent's native library, as the hand-off recorder
// prints it.
struct Handoff {
  std::string fn;
  int fd = -1;
  uint64_t engine = 0;
  uint64_t tag = 0;
  uint64_t len = 0;
  uint64_t hash = 0;
  std::string data;
};

void PrintTo(const Handoff& h, std::ostream* os) {
  char const* const fmt = "{fn=$0 fd=$1 engine=$2 tag=$3 len=$4 hash=$5 data=$6}";
  *os << absl::Substitute(fmt, h.fn, h.fd, h.engine, h.tag, h.len, h.hash, h.data);
}

// Parses the lines that the hand-off recorder adds to the output of the test app.
std::vector<Handoff> ParseHandoffs(std::string_view output) {
  auto value = [](std::string_view field) { return field.substr(field.find('=') + 1); };

  std::vector<Handoff> handoffs;
  // The last line may not be complete yet.
  output = output.substr(0, output.rfind('\n') + 1);
  for (const std::string_view line : absl::StrSplit(output, '\n')) {
    const std::vector<std::string_view> fields = absl::StrSplit(line, absl::MaxSplits(' ', 7));
    if (fields.size() != 8 || fields[0] != "HANDOFF") {
      continue;
    }
    Handoff h;
    h.fn = value(fields[1]);
    CHECK(absl::SimpleAtoi(value(fields[2]), &h.fd)) << line;
    CHECK(absl::SimpleAtoi(value(fields[3]), &h.engine)) << line;
    CHECK(absl::SimpleAtoi(value(fields[4]), &h.tag)) << line;
    CHECK(absl::SimpleAtoi(value(fields[5]), &h.len)) << line;
    CHECK(absl::SimpleAtoi(value(fields[6]), &h.hash)) << line;
    h.data = value(fields[7]);
    handoffs.push_back(h);
  }
  return handoffs;
}

// The factor of the hash that the hand-off recorder prints. The hash of a text and that of the
// piece which follows give the hash of both together, so that a test can check all of a message
// that was handed off in several calls.
constexpr uint64_t kHashFactor = 1099511628211ULL;

// Returns the hash of the first n bytes of a text, for every n up to its size.
std::vector<uint64_t> PrefixHashes(std::string_view text) {
  std::vector<uint64_t> hashes = {0};
  for (const char c : text) {
    hashes.push_back(hashes.back() * kHashFactor + static_cast<unsigned char>(c));
  }
  return hashes;
}

// A message of the test app, and the connection that it was handed off with.
struct Message {
  std::string fn;
  int fd;
  uint64_t engine;
  std::string text;
};

// Puts the hand-offs of each connection and direction together to the given messages, which must
// be there from the first byte to the last, with nothing between them. Only what precedes the first
// message of a connection can be a part of one, from before the agent was loaded.
std::vector<Message> Reassemble(const std::vector<Handoff>& handoffs,
                                const std::vector<std::string>& texts) {
  std::vector<std::vector<uint64_t>> prefix_hashes;
  for (const std::string& text : texts) {
    prefix_hashes.push_back(PrefixHashes(text));
  }

  struct Stream {
    // What has been handed off since the last complete message.
    uint64_t len = 0;
    uint64_t hash = 0;
    bool had_message = false;
  };
  std::map<std::tuple<std::string, int, uint64_t>, Stream> streams;
  std::vector<Message> messages;

  for (const Handoff& h : handoffs) {
    Stream& stream = streams[{h.fn, h.fd, h.engine}];
    for (uint64_t i = 0; i < h.len; ++i) {
      stream.hash *= kHashFactor;
    }
    stream.hash += h.hash;
    stream.len += h.len;

    bool is_prefix = false;
    for (size_t i = 0; i < texts.size(); ++i) {
      if (stream.len > texts[i].size() || stream.hash != prefix_hashes[i][stream.len]) {
        continue;
      }
      is_prefix = true;
      if (stream.len == texts[i].size()) {
        messages.push_back({h.fn, h.fd, h.engine, texts[i]});
        stream = {.len = 0, .hash = 0, .had_message = true};
        break;
      }
    }
    if (!is_prefix) {
      EXPECT_FALSE(stream.had_message) << "Not part of a message: " << ::testing::PrintToString(h);
      stream = {.len = 0, .hash = 0, .had_message = stream.had_message};
    }
  }
  return messages;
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
  ASSERT_TRUE(WaitForRounds(5)) << output_;
  EXPECT_THAT(output_, Not(HasSubstr("FAILED")));
  EXPECT_THAT(output_, Not(HasSubstr("[coroot]")));

  const std::vector<Handoff> handoffs = ParseHandoffs(output_);

  for (const Handoff& h : handoffs) {
    const bool is_socket = h.fn == "write_exit" || h.fn == "read_exit";
    EXPECT_LE(h.len, kMaxHandoffBytes) << ::testing::PrintToString(h);
    // The first three file descriptors of the app are not sockets.
    EXPECT_TRUE(is_socket ? h.fd > 2 : h.engine != 0) << ::testing::PrintToString(h);
  }

  // The connections without TLS are none of the agent's business.
  EXPECT_THAT(
      handoffs,
      Not(Contains(Field(&Handoff::data, ContainsRegex("GET /(long-)?plain|served-by=plain")))));

  // In every round, the app also tries writes that the JDK rejects. Those fail as they do without
  // the agent, or the round would have failed, and nothing is handed off.
  EXPECT_THAT(handoffs, Not(Contains(AllOf(Field(&Handoff::fn, "write_exit"),
                                           Field(&Handoff::len, kInvalidWriteBytes)))));

  const std::vector<std::string> modes = {"socket", "engine_heap", "engine_direct"};
  std::vector<std::string> texts;
  for (const std::string& mode : modes) {
    for (const bool is_long : {false, true}) {
      texts.push_back(Response(mode, is_long));
      for (const bool layered : {false, true}) {
        texts.push_back(Request(mode, is_long, layered));
      }
    }
  }
  const std::vector<Message> messages = Reassemble(handoffs, texts);

  // Finds the message that follows on the same connection, in the other direction.
  auto next_is = [&](size_t i, std::string_view fn, const std::string& text) {
    for (size_t j = i + 1; j < messages.size(); ++j) {
      const Message& m = messages[j];
      if (m.fn == fn && m.fd == messages[i].fd && m.engine == messages[i].engine) {
        return m.text == text;
      }
    }
    return false;
  };

  for (const std::string& mode : modes) {
    for (const bool is_long : {false, true}) {
      for (const bool layered : {false, true}) {
        SCOPED_TRACE(absl::Substitute("$0 long=$1 layered=$2", mode, is_long, layered));
        const std::string request = Request(mode, is_long, layered);
        const std::string response = Response(mode, is_long);
        const bool engine = mode != "socket";

        // The client uses SSLSocket, whatever the API of the server. Request and response come with
        // the same connection, on both sides.
        int client_exchanges = 0;
        int server_exchanges = 0;
        for (size_t i = 0; i < messages.size(); ++i) {
          if (messages[i].text != request) {
            continue;
          }
          if (messages[i].fn == "write_exit") {
            client_exchanges += next_is(i, "read_exit", response);
          } else if (messages[i].fn == (engine ? "engine_read" : "read_exit")) {
            server_exchanges += next_is(i, engine ? "engine_write" : "write_exit", response);
          }
        }
        EXPECT_GE(client_exchanges, 1);
        EXPECT_GE(server_exchanges, 1);
      }
    }
  }

  // The tracer finds the socket of an engine through the tag of the TLS record that a read was
  // decrypted from.
  EXPECT_THAT(handoffs,
              Not(Contains(AllOf(Field(&Handoff::fn, "engine_read"), Field(&Handoff::len, Gt(0U)),
                                 Field(&Handoff::tag, 0U)))));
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
