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

#include <algorithm>
#include <system_error>
#include <vector>

#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_split.h>
#include <absl/strings/strip.h>

#include "src/common/base/file.h"
#include "src/common/system/proc_pid_path.h"
#include "src/shared/metadata/pids.h"

namespace px {
namespace md {

std::string PIDInfo::DebugString() const {
  return absl::Substitute("upid: $0, exe_path=$1, cmdline=$2, cid=$3, parent_upid=$4",
                          upid().String(), exe_path(), cmdline(), cid(), parent_upid().String());
}

std::string PIDStartedEvent::DebugString() const {
  return absl::Substitute("PIDStartedEvent<$0>", pid_info.DebugString());
}

std::string PIDTerminatedEvent::DebugString() const {
  return absl::Substitute("PIDTerminatedEvent<upid=$0, stop_time_ns=$1>", upid.String(),
                          stop_time_ns);
}

std::ostream& operator<<(std::ostream& os, const PIDInfo& info) { return os << info.DebugString(); }

std::ostream& operator<<(std::ostream& os, const PIDStatusEvent& ev) {
  return os << ev.DebugString();
}

std::ostream& operator<<(std::ostream& os, const PIDStartedEvent& ev) {
  return os << ev.DebugString();
}

bool operator==(const PIDStartedEvent& lhs, const PIDStartedEvent& rhs) {
  return lhs.pid_info == rhs.pid_info;
}

bool operator==(const PIDTerminatedEvent& lhs, const PIDTerminatedEvent& rhs) {
  return lhs.upid == rhs.upid && lhs.stop_time_ns == rhs.stop_time_ns;
}

namespace {

bool Is64Hex(std::string_view s) {
  return s.size() == 64 &&
         std::all_of(s.begin(), s.end(),
                     [](unsigned char c) { return absl::ascii_isxdigit(c); });
}

}  // namespace

absl::flat_hash_set<UPID> ListUPIDs(const std::filesystem::path& proc_path, uint32_t asid) {
  absl::flat_hash_set<UPID> pids;
  std::error_code ec;
  for (const auto& p : std::filesystem::directory_iterator(proc_path, ec)) {
    if (ec) {
      break;
    }
    uint32_t pid = 0;
    if (!absl::SimpleAtoi(p.path().filename().string(), &pid)) {
      continue;
    }
    StatusOr<int64_t> pid_start_time = system::GetPIDStartTimeTicks(p.path());
    if (!pid_start_time.ok()) {
      VLOG(1) << absl::Substitute("Could not get PID start time for pid $0. Likely already dead.",
                                  p.path().string());
      continue;
    }
    pids.emplace(asid, pid, pid_start_time.ValueOrDie());
  }
  return pids;
}

StatusOr<UPID> InitUPID(const px::system::ProcParser& proc_parser, uint32_t asid, uint32_t pid) {
  PX_ASSIGN_OR_RETURN(int64_t pid_start_time,
                      proc_parser.GetPIDStartTimeTicks(static_cast<int32_t>(pid)));
  return UPID(asid, pid, pid_start_time);
}

StatusOr<UPID> InitParentUPID(const px::system::ProcParser& proc_parser, uint32_t asid,
                              uint32_t pid) {
  PX_ASSIGN_OR_RETURN(int32_t ppid, proc_parser.GetPPID(static_cast<int32_t>(pid)));
  if (ppid <= 0) {
    return error::NotFound("No parent PID for pid $0", pid);
  }
  return InitUPID(proc_parser, asid, static_cast<uint32_t>(ppid));
}

std::string ExtractContainerIDFromCgroupPath(std::string_view cgroup_path) {
  while (!cgroup_path.empty() && (cgroup_path.back() == '\r' || cgroup_path.back() == '\n')) {
    cgroup_path.remove_suffix(1);
  }

  for (std::string_view dir_delim : {"/docker/", "/containers/"}) {
    size_t pos = cgroup_path.rfind(dir_delim);
    if (pos != std::string_view::npos) {
      std::string_view candidate = cgroup_path.substr(pos + dir_delim.size());
      candidate = candidate.substr(0, candidate.find('/'));
      absl::ConsumeSuffix(&candidate, ".scope");
      if (Is64Hex(candidate)) {
        return std::string(candidate);
      }
    }
  }

  std::vector<std::string_view> parts = absl::StrSplit(cgroup_path, '/');
  const bool is_kubepods = absl::StrContains(cgroup_path, "kubepods");
  for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
    std::string_view part = *it;
    absl::ConsumeSuffix(&part, ".scope");
    for (std::string_view prefix :
         {"cri-containerd-", "cri-containerd:", "containerd-", "docker-", "crio-", "libpod-"}) {
      size_t pos = part.rfind(prefix);
      if (pos != std::string_view::npos &&
          (pos == 0 || part[pos - 1] == ':' || part[pos - 1] == '-')) {
        std::string_view candidate = part.substr(pos + prefix.size());
        if (Is64Hex(candidate)) {
          return std::string(candidate);
        }
      }
    }
    if (is_kubepods) {
      size_t dash = part.rfind('-');
      std::string_view candidate =
          (dash == std::string_view::npos) ? part : part.substr(dash + 1);
      if (Is64Hex(candidate)) {
        return std::string(candidate);
      }
    }
  }

  return "";
}

std::string ExtractStandaloneContainerID(const px::system::ProcParser& parser, uint32_t pid) {
  PX_UNUSED(parser);
  const auto cgroup_file =
      std::filesystem::path(px::system::proc_path()) / std::to_string(pid) / "cgroup";
  StatusOr<std::string> content_or = ReadFileToString(cgroup_file.string());
  if (!content_or.ok()) {
    return "";
  }

  std::vector<std::string_view> lines =
      absl::StrSplit(content_or.ValueOrDie(), '\n', absl::SkipEmpty());
  for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
    std::string_view line = *it;
    // Format is hierarchy-ID:controller-list:cgroup-path.
    size_t first_colon = line.find(':');
    if (first_colon != std::string_view::npos) {
      size_t second_colon = line.find(':', first_colon + 1);
      if (second_colon != std::string_view::npos) {
        line = line.substr(second_colon + 1);
      }
    }
    std::string cid = ExtractContainerIDFromCgroupPath(line);
    if (!cid.empty()) {
      return cid;
    }
  }
  return "";
}

}  // namespace md
}  // namespace px
