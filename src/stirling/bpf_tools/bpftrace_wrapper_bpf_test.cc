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

#include <linux/bpf.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

#include <absl/functional/bind_front.h>

#include "src/common/testing/testing.h"
#include "src/stirling/bpf_tools/bpftrace_wrapper.h"

namespace px {
namespace stirling {
namespace bpf_tools {

using ::px::testing::status::StatusIs;
using ::testing::HasSubstr;

TEST(BPFTracerWrapperTest, MapRead) {
  constexpr std::string_view kScript = R"(
  interval:ms:100 {
      @retval[0] = nsecs;
  }
  )";

  BPFTraceWrapper bpftrace_wrapper;
  ASSERT_OK(bpftrace_wrapper.CompileForMapOutput(kScript));
  ASSERT_OK(bpftrace_wrapper.Deploy());
  sleep(1);

  bpftrace::BPFTraceMap entries = bpftrace_wrapper.GetBPFMap("@retval");
  EXPECT_FALSE(entries.empty());

  bpftrace_wrapper.Stop();
}

TEST(BPFTracerWrapperTest, PerfBufferPoll) {
  constexpr std::string_view kScript = R"(
    interval:ms:100 {
        printf("%llu\n", nsecs);
    }
    )";

  BPFTraceWrapper bpftrace_wrapper;
  ASSERT_OK(bpftrace_wrapper.CompileForMapOutput(kScript));
  ASSERT_OK(bpftrace_wrapper.Deploy());
  sleep(1);

  bpftrace_wrapper.PollPerfBuffers(100);

  bpftrace_wrapper.Stop();
}

// To show that the callback can be to a member function.
class CallbackWrapperClass {
 public:
  void PrintfCallback(uint8_t* /* data */) { ++callback_count; }

  int callback_count = 0;
};

TEST(BPFTracerWrapperTest, PerfBufferPollWithCallback) {
  constexpr int kProbeDurationSeconds = 1;
  constexpr int kProbeIntervalMilliseconds = 100;

  std::string script = R"(
      interval:ms:$0 {
          printf("%llu\n", nsecs);
      }
  )";
  script = absl::Substitute(script, kProbeIntervalMilliseconds);

  CallbackWrapperClass callback_target;

  BPFTraceWrapper bpftrace_wrapper;
  auto callback_fn = absl::bind_front(&CallbackWrapperClass::PrintfCallback, &callback_target);
  ASSERT_OK(bpftrace_wrapper.CompileForPrintfOutput(script));
  ASSERT_OK(bpftrace_wrapper.Deploy(callback_fn));
  sleep(kProbeDurationSeconds);

  bpftrace_wrapper.PollPerfBuffers();

  // The callback should be called `Duration / ProbeInterval` times,
  // But give a much broader range because sleep() is not precise and we don't want a flaky test.

  constexpr int kExpectedCalls = (kProbeDurationSeconds * 1000) / kProbeIntervalMilliseconds;
  constexpr int kMargin = 5;
  EXPECT_GE(callback_target.callback_count, kExpectedCalls - kMargin);
  EXPECT_LE(callback_target.callback_count, kExpectedCalls + kMargin);

  bpftrace_wrapper.Stop();
}

TEST(BPFTracerWrapperTest, OutputFields) {
  std::string script = R"(
        interval:ms:100 {
            printf("%llu %u %s %s\n", nsecs, pid, comm, ntop(0));
        }
    )";

  BPFTraceWrapper bpftrace_wrapper;
  ASSERT_OK(bpftrace_wrapper.CompileForPrintfOutput(script));

  const std::vector<bpftrace::Field>& fields = bpftrace_wrapper.OutputFields();

  ASSERT_EQ(fields.size(), 4);

  EXPECT_EQ(fields[0].type.type, bpftrace::Type::integer);
  EXPECT_EQ(fields[0].type.size(), 8);

  EXPECT_EQ(fields[1].type.type, bpftrace::Type::integer);
  EXPECT_EQ(fields[1].type.size(), 8);

  EXPECT_EQ(fields[2].type.type, bpftrace::Type::string);
  EXPECT_EQ(fields[2].type.size(), 16);

  EXPECT_EQ(fields[3].type.type, bpftrace::Type::inet);
  EXPECT_EQ(fields[3].type.size(), 24);
}

TEST(BPFTracerWrapperTest, MultiplePrintfs) {
  std::string script = R"(
          interval:ms:100 {
              printf("time_:%llu id:%u s:%s ip:%s", nsecs, pid, comm, ntop(0));
              printf("time_:%llu id:%u s:%s ip:%s", nsecs, tid, "foo", ntop(1));
          }
      )";

  BPFTraceWrapper bpftrace_wrapper;
  ASSERT_OK(bpftrace_wrapper.CompileForPrintfOutput(script));
  const std::vector<bpftrace::Field>& fields = bpftrace_wrapper.OutputFields();

  ASSERT_EQ(fields.size(), 4);

  EXPECT_EQ(fields[0].type.type, bpftrace::Type::integer);
  EXPECT_EQ(fields[0].type.size(), 8);

  EXPECT_EQ(fields[1].type.type, bpftrace::Type::integer);
  EXPECT_EQ(fields[1].type.size(), 8);

  EXPECT_EQ(fields[2].type.type, bpftrace::Type::string);
  EXPECT_EQ(fields[2].type.size(), 16);

  EXPECT_EQ(fields[3].type.type, bpftrace::Type::inet);
  EXPECT_EQ(fields[3].type.size(), 24);
}

TEST(BPFTracerWrapperTest, InconsistentPrintfs) {
  {
    std::string script = R"(
            interval:ms:100 {
                printf("time_:%llu id:%u s:%s ip:%s", nsecs, pid, comm, ntop(0));
                printf("time_:%llu XX:%u s:%s ip:%s", nsecs, tid, "foo", ntop(1));
            }
        )";

    BPFTraceWrapper bpftrace_wrapper;
    ASSERT_THAT(
        bpftrace_wrapper.CompileForPrintfOutput(script).status(),
        StatusIs(statuspb::INTERNAL,
                 HasSubstr("All printf statements must have exactly the same format string")));
  }

  {
    std::string script = R"(
            interval:ms:100 {
                printf("time_:%llu id:%u s:%s ip:%s", nsecs, pid, comm, ntop(0));
                printf("time_:%llu id:%llu s:%s ip:%s", nsecs, tid, "foo", ntop(1));
            }
        )";

    BPFTraceWrapper bpftrace_wrapper;
    ASSERT_THAT(
        bpftrace_wrapper.CompileForPrintfOutput(script).status(),
        StatusIs(statuspb::INTERNAL,
                 HasSubstr("All printf statements must have exactly the same format string")));
  }
}

constexpr std::string_view kKernelHeaderScript = R"(
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/nsproxy.h>
#include <linux/pid_namespace.h>
#include <linux/sched.h>

interval:ms:100 {
  $task = (struct task_struct *)curtask;
  printf("time_:%llu pid:%u pidns:%u\n", nsecs, $task->tgid,
         $task->nsproxy->pid_ns_for_children->ns.inum);
}
)";

TEST(BPFTracerWrapperTest, CompileIsSerializedAcrossInstances) {
  std::unique_lock<std::mutex> held(BPFTraceWrapper::bpftrace_mutex());

  std::atomic<bool> done = false;
  BPFTraceWrapper bpftrace_wrapper;
  std::thread compile([&] {
    EXPECT_NOT_OK(bpftrace_wrapper.CompileForPrintfOutput("not a bpftrace program"));
    done = true;
  });

  std::this_thread::sleep_for(std::chrono::seconds(2));
  EXPECT_FALSE(done);

  held.unlock();
  compile.join();
  EXPECT_TRUE(done);
}

TEST(BPFTracerWrapperTest, DeployIsSerializedAcrossInstances) {
  constexpr std::string_view kScript = R"(
    interval:ms:100 {
        printf("%llu\n", nsecs);
    }
    )";

  std::chrono::steady_clock::duration unlocked_deploy_time;
  {
    BPFTraceWrapper bpftrace_wrapper;
    ASSERT_OK(bpftrace_wrapper.CompileForMapOutput(kScript));
    const auto start = std::chrono::steady_clock::now();
    ASSERT_OK(bpftrace_wrapper.Deploy());
    unlocked_deploy_time = std::chrono::steady_clock::now() - start;
    bpftrace_wrapper.Stop();
  }

  BPFTraceWrapper bpftrace_wrapper;
  ASSERT_OK(bpftrace_wrapper.CompileForMapOutput(kScript));

  std::unique_lock<std::mutex> held(BPFTraceWrapper::bpftrace_mutex());

  std::chrono::steady_clock::time_point deployed_at;
  std::thread deploy([&] {
    EXPECT_OK(bpftrace_wrapper.Deploy());
    deployed_at = std::chrono::steady_clock::now();
  });

  std::this_thread::sleep_for(3 * unlocked_deploy_time + std::chrono::seconds(1));
  const auto released_at = std::chrono::steady_clock::now();
  held.unlock();
  deploy.join();
  EXPECT_GE(deployed_at, released_at);

  bpftrace_wrapper.Stop();
}

TEST(BPFTracerWrapperTest, ConcurrentCompilesWithKernelHeaders) {
  constexpr int kNumCompiles = 8;

  std::vector<std::unique_ptr<BPFTraceWrapper>> wrappers;
  for (int i = 0; i < kNumCompiles; ++i) {
    wrappers.push_back(std::make_unique<BPFTraceWrapper>());
  }

  std::vector<Status> results(kNumCompiles);
  std::vector<std::thread> threads;
  for (int i = 0; i < kNumCompiles; ++i) {
    threads.emplace_back(
        [&, i] { results[i] = wrappers[i]->CompileForPrintfOutput(kKernelHeaderScript); });
  }
  for (auto& t : threads) {
    t.join();
  }

  for (int i = 0; i < kNumCompiles; ++i) {
    SCOPED_TRACE(i);
    ASSERT_OK(results[i]);
    EXPECT_EQ(wrappers[i]->OutputFields().size(), 3);
  }
}

// Reproduces the Linux BPF hash-map race behind bpftrace clear_map() / zero_map():
// concurrent BPF_MAP_UPDATE_ELEM calls (with zero concurrent deletes) can cause
// a single bpf_get_next_key() snapshot walk to yield duplicate keys, so the
// subsequent BPF_MAP_DELETE_ELEM loop observes ENOENT on the second visit.
TEST(BPFTracerWrapperTest, HashMapConcurrentUpdateCausesDuplicateWalkKeyAndDeleteEnoent) {
  constexpr uint32_t kMaxEntries = 128;
  constexpr int kNumWriters = 8;
  constexpr int kMaxClearIters = 5000;
  constexpr int kTargetEnoentHits = 5;
  constexpr auto kMaxDuration = std::chrono::seconds(5);

  union bpf_attr create_attr {};
  create_attr.map_type = BPF_MAP_TYPE_HASH;
  create_attr.key_size = sizeof(uint64_t);
  create_attr.value_size = sizeof(uint64_t);
  create_attr.max_entries = kMaxEntries;
  create_attr.map_flags = 0;

  int map_fd =
      static_cast<int>(syscall(__NR_bpf, BPF_MAP_CREATE, &create_attr, sizeof(create_attr)));
  ASSERT_GE(map_fd, 0) << "BPF_MAP_CREATE failed: " << strerror(errno);

  auto update_elem = [map_fd](uint64_t key, uint64_t value) {
    union bpf_attr attr {};
    attr.map_fd = map_fd;
    attr.key = reinterpret_cast<uint64_t>(&key);
    attr.value = reinterpret_cast<uint64_t>(&value);
    attr.flags = BPF_ANY;
    return syscall(__NR_bpf, BPF_MAP_UPDATE_ELEM, &attr, sizeof(attr));
  };

  for (uint64_t k = 1; k <= kMaxEntries; ++k) {
    update_elem(k, k);
  }

  std::atomic<bool> stop = false;
  std::atomic<uint64_t> total_updates = 0;
  std::vector<std::thread> writers;
  writers.reserve(kNumWriters);
  for (int i = 0; i < kNumWriters; ++i) {
    writers.emplace_back([&, i] {
      uint64_t seq = static_cast<uint64_t>(i) * kMaxEntries + 1;
      uint64_t local_updates = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        uint64_t key = (seq % kMaxEntries) + 1;
        update_elem(key, seq);
        ++seq;
        ++local_updates;
      }
      total_updates.fetch_add(local_updates, std::memory_order_relaxed);
    });
  }

  int clear_iters = 0;
  int duplicate_walks = 0;
  int delete_enoent_hits = 0;
  const auto deadline = std::chrono::steady_clock::now() + kMaxDuration;

  std::vector<uint64_t> keys;
  std::unordered_set<uint64_t> seen;
  keys.reserve(kMaxEntries * 2);

  while (clear_iters < kMaxClearIters && std::chrono::steady_clock::now() < deadline &&
         (delete_enoent_hits < kTargetEnoentHits || duplicate_walks == 0)) {
    ++clear_iters;
    keys.clear();
    seen.clear();
    bool walk_had_dup = false;

    uint64_t prev_key = 0;
    uint64_t next_key = 0;
    while (keys.size() < kMaxEntries * 4) {
      union bpf_attr attr {};
      attr.map_fd = map_fd;
      attr.key = reinterpret_cast<uint64_t>(&prev_key);
      attr.next_key = reinterpret_cast<uint64_t>(&next_key);
      if (syscall(__NR_bpf, BPF_MAP_GET_NEXT_KEY, &attr, sizeof(attr)) != 0) {
        break;
      }
      if (!seen.insert(next_key).second) {
        walk_had_dup = true;
      }
      keys.push_back(next_key);
      prev_key = next_key;
    }
    if (walk_had_dup) {
      ++duplicate_walks;
    }

    for (uint64_t key : keys) {
      union bpf_attr attr {};
      attr.map_fd = map_fd;
      attr.key = reinterpret_cast<uint64_t>(&key);
      if (syscall(__NR_bpf, BPF_MAP_DELETE_ELEM, &attr, sizeof(attr)) != 0 && errno == ENOENT) {
        ++delete_enoent_hits;
      }
    }
  }

  stop.store(true, std::memory_order_relaxed);
  for (auto& t : writers) {
    t.join();
  }
  close(map_fd);

  LOG(INFO) << "clear_iters=" << clear_iters << " duplicate_walks=" << duplicate_walks
            << " delete_enoent_hits=" << delete_enoent_hits
            << " total_updates=" << total_updates.load();

  EXPECT_GT(duplicate_walks, 0);
  EXPECT_GT(delete_enoent_hits, 0);
}

TEST(BPFTracerWrapperTest, ConcurrentMapUpdatesDuringClearAndZeroDoNotThrow) {
  constexpr int kNumWorkers = 8;
  constexpr auto kTestDuration = std::chrono::milliseconds(1500);

  std::string script = absl::Substitute(R"(
    tracepoint:syscalls:sys_enter_getpid /pid == $0/ {
      $$k = nsecs & 127;
      @ln[$$k] = nsecs;
      @cnt[$$k] = count();
    }
    interval:ms:5 {
      clear(@ln);
      zero(@cnt);
      printf("%llu\n", nsecs);
    }
  )",
                                        getpid());

  CallbackWrapperClass callback_target;
  BPFTraceWrapper bpftrace_wrapper;
  auto callback_fn = absl::bind_front(&CallbackWrapperClass::PrintfCallback, &callback_target);
  ASSERT_OK(bpftrace_wrapper.CompileForPrintfOutput(script));
  ASSERT_OK(bpftrace_wrapper.Deploy(callback_fn));

  std::atomic<bool> stop = false;
  std::vector<std::thread> workers;
  workers.reserve(kNumWorkers);
  for (int i = 0; i < kNumWorkers; ++i) {
    workers.emplace_back([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        syscall(__NR_getpid);
      }
    });
  }

  const auto deadline = std::chrono::steady_clock::now() + kTestDuration;
  EXPECT_NO_THROW({
    while (std::chrono::steady_clock::now() < deadline) {
      bpftrace_wrapper.PollPerfBuffers(5);
    }
  });

  stop.store(true, std::memory_order_relaxed);
  for (auto& t : workers) {
    t.join();
  }

  EXPECT_GT(callback_target.callback_count, 0);
  bpftrace_wrapper.Stop();
}

}  // namespace bpf_tools
}  // namespace stirling
}  // namespace px
