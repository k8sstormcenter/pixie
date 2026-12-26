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

#include <poll.h>
#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <filesystem>

#include "src/common/testing/testing.h"
#include "src/stirling/bpf_tools/task_struct_resolver.h"

namespace px {
namespace stirling {
namespace utils {
namespace {

struct ChildResult {
  int32_t status = -1;  // 0 = ok, 1 = skipped (EPERM), -1 = error
  TaskStructOffsets offsets;
};

TEST(TaskStructBTFAndPIDNSTest, BTFMatchesProbeResolverAndWorksInNestedPIDNS) {
  const bool has_btf = std::filesystem::exists("/sys/kernel/btf/vmlinux");

  TaskStructOffsets btf_offsets;
  if (has_btf) {
    ASSERT_OK_AND_ASSIGN(btf_offsets, ResolveTaskStructOffsetsFromBTF());
    EXPECT_GT(btf_offsets.real_start_time_offset, 0U);
    EXPECT_GT(btf_offsets.group_leader_offset, 0U);
    EXPECT_GT(btf_offsets.exit_code_offset, 0U);
  }

  ASSERT_OK_AND_ASSIGN(TaskStructOffsets probe_offsets, ResolveTaskStructOffsetsViaProbes());
  EXPECT_GT(probe_offsets.real_start_time_offset, 0U);
  EXPECT_GT(probe_offsets.group_leader_offset, 0U);
  EXPECT_GT(probe_offsets.exit_code_offset, 0U);

  if (has_btf) {
    EXPECT_EQ(btf_offsets.real_start_time_offset, probe_offsets.real_start_time_offset);
    EXPECT_EQ(btf_offsets.group_leader_offset, probe_offsets.group_leader_offset);
    EXPECT_EQ(btf_offsets.exit_code_offset, probe_offsets.exit_code_offset);
  }

  // Test ResolveTaskStructOffsetsViaProbes() inside a nested PID namespace.
  int fd[2];
  ASSERT_EQ(pipe(fd), 0);

  pid_t outer_child = fork();
  ASSERT_GE(outer_child, 0);
  if (outer_child == 0) {
    close(fd[0]);
    ChildResult res;
    if (unshare(CLONE_NEWPID) != 0) {
      res.status = (errno == EPERM && geteuid() != 0) ? 1 : -1;
      ssize_t written = write(fd[1], &res, sizeof(res));
      (void)written;
      close(fd[1]);
      _exit(0);
    }

    pid_t inner_pid1 = fork();
    if (inner_pid1 < 0) {
      res.status = -1;
      ssize_t written = write(fd[1], &res, sizeof(res));
      (void)written;
      close(fd[1]);
      _exit(0);
    }
    if (inner_pid1 == 0) {
      auto offsets_or = ResolveTaskStructOffsetsViaProbes();
      if (offsets_or.ok()) {
        res.status = 0;
        res.offsets = offsets_or.ConsumeValueOrDie();
      } else {
        LOG(ERROR) << "Nested PID namespace resolution failed: " << offsets_or.ToString();
        res.status = -1;
      }
      ssize_t written = write(fd[1], &res, sizeof(res));
      (void)written;
      close(fd[1]);
      _exit(0);
    }

    int inner_status = 0;
    waitpid(inner_pid1, &inner_status, 0);
    close(fd[1]);
    _exit(0);
  }

  close(fd[1]);
  struct pollfd pfd = {};
  pfd.fd = fd[0];
  pfd.events = POLLIN;
  ASSERT_GT(poll(&pfd, 1, 30000), 0) << "Timed out waiting for nested PID namespace child.";

  ChildResult child_res;
  ASSERT_EQ(read(fd[0], &child_res, sizeof(child_res)), static_cast<ssize_t>(sizeof(child_res)));
  close(fd[0]);

  int outer_status = 0;
  ASSERT_EQ(waitpid(outer_child, &outer_status, 0), outer_child);

  if (child_res.status == 1) {
    GTEST_SKIP() << "unshare(CLONE_NEWPID) returned EPERM for non-root user.";
  }

  ASSERT_EQ(child_res.status, 0);
  EXPECT_EQ(child_res.offsets, probe_offsets);
}

}  // namespace
}  // namespace utils
}  // namespace stirling
}  // namespace px
