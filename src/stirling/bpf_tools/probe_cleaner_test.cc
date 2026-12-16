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

#include "src/stirling/bpf_tools/probe_cleaner.h"

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "src/common/testing/temp_dir.h"
#include "src/common/testing/testing.h"

namespace px {
namespace stirling {
namespace utils {

using ::testing::ElementsAre;
using ::testing::HasSubstr;

TEST(ProbeCleanerTest, SearchForAttachedProbesHandlesStandardAndFetchArgLines) {
  ::px::testing::TempDir dir;
  const std::filesystem::path events_file = dir.path() / "kprobe_events";
  {
    std::ofstream out(events_file);
    out << "p:kprobes/p_sys_connect__pixie__100 __x64_sys_connect\n";
    out << "r:uprobes/r_ssl_read__pixie__100 /usr/lib/libssl.so:0x1234 arg1=%ax arg2=%dx\n";
    out << "p:kprobes/other_tool_probe __x64_sys_write\n";
  }

  std::vector<std::string> probes;
  ASSERT_OK(SearchForAttachedProbes(events_file.c_str(), kPixieBPFProbeMarker, &probes));
  EXPECT_THAT(probes, ElementsAre("p:kprobes/p_sys_connect__pixie__100",
                                  "r:uprobes/r_ssl_read__pixie__100"));
}

TEST(ProbeCleanerTest, ActiveBusyProbesDoNotFailCleanProbesFromSysFile) {
  ::px::testing::TempDir dir;
  const std::filesystem::path events_file = dir.path() / "kprobe_events";
  {
    std::ofstream out(events_file);
    out << "p:kprobes/p_connect__pixie__42 __x64_sys_connect\n";
    out << "p:kprobes/p_accept__pixie__42 __x64_sys_accept4\n";
  }

  // Simulate another live PEM/Stirling instance holding open perf_event FDs (kernel returns EBUSY).
  auto busy_write = [](int, const void*, size_t) -> ssize_t {
    errno = EBUSY;
    return -1;
  };
  EXPECT_OK(CleanProbesFromSysFile(events_file.c_str(), kPixieBPFProbeMarker, busy_write));

  // Simulate non-EBUSY write failure leaving unremoved probes behind -> must still report failure.
  auto einval_write = [](int, const void*, size_t) -> ssize_t {
    errno = EINVAL;
    return -1;
  };
  Status err_s = CleanProbesFromSysFile(events_file.c_str(), kPixieBPFProbeMarker, einval_write);
  EXPECT_NOT_OK(err_s);
  EXPECT_THAT(err_s.msg(), HasSubstr("initial_count=2, final_count=2, busy_count=0"));
}

}  // namespace utils
}  // namespace stirling
}  // namespace px
