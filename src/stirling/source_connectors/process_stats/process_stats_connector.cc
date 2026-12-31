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

#include "src/stirling/source_connectors/process_stats/process_stats_connector.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/strings/ascii.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_split.h>
#include <absl/strings/substitute.h>

#include "src/common/base/base.h"
#include "src/common/system/proc_parser.h"
#include "src/common/system/proc_pid_path.h"
#include "src/shared/metadata/metadata.h"

namespace px {
namespace stirling {

using system::ProcParser;

namespace {

// Field offsets within the portion of /proc/<pid>/stat after the closing ')' of (comm),
// where index 0 is field 3 in proc(5) ('state').
constexpr size_t kStatAfterCommStateIdx = 0;
constexpr size_t kStatAfterCommPPIDIdx = 1;
constexpr size_t kStatAfterCommStartTimeIdx = 19;
constexpr size_t kMinStatFieldsAfterComm = kStatAfterCommStartTimeIdx + 1;
constexpr size_t kMaxProcStatBytes = 4096;

struct ProcStatIdentity {
  int32_t pid = 0;
  int32_t ppid = 0;
  int64_t start_time_ticks = 0;
  std::string comm;
  bool is_dead = false;
};

// Reads up to cap bytes from a /proc file using POSIX syscalls rather than std::ifstream,
// avoiding libstdc++ iostream exceptions under ASAN if a process exits mid-read.
ssize_t ReadSmallProcFile(const std::filesystem::path& fpath, char* buf, size_t cap) {
  const int fd = ::open(fpath.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return -1;
  }

  size_t total = 0;
  while (total < cap) {
    const ssize_t n = ::read(fd, buf + total, cap - total);
    if (n == 0) {
      break;
    }
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ::close(fd);
      return -1;
    }
    total += static_cast<size_t>(n);
  }
  ::close(fd);
  return static_cast<ssize_t>(total);
}

bool ParseProcStatIdentity(std::string_view content, ProcStatIdentity* out) {
  const size_t open_paren = content.find('(');
  const size_t close_paren = content.rfind(')');
  if (open_paren == std::string_view::npos || close_paren == std::string_view::npos ||
      close_paren <= open_paren) {
    return false;
  }

  const std::string_view pid_tok = absl::StripAsciiWhitespace(content.substr(0, open_paren));
  int32_t pid = 0;
  if (!absl::SimpleAtoi(pid_tok, &pid) || pid <= 0) {
    return false;
  }

  const std::string_view after_comm = content.substr(close_paren + 1);
  const std::vector<std::string_view> fields =
      absl::StrSplit(after_comm, absl::ByAnyChar(" \t\r\n"), absl::SkipEmpty());
  if (fields.size() < kMinStatFieldsAfterComm) {
    return false;
  }

  int32_t ppid = 0;
  int64_t start_ticks = 0;
  if (!absl::SimpleAtoi(fields[kStatAfterCommPPIDIdx], &ppid) || ppid < 0 ||
      !absl::SimpleAtoi(fields[kStatAfterCommStartTimeIdx], &start_ticks) || start_ticks < 0) {
    return false;
  }

  const char state =
      fields[kStatAfterCommStateIdx].empty() ? '\0' : fields[kStatAfterCommStateIdx][0];
  out->pid = pid;
  out->ppid = ppid;
  out->start_time_ticks = start_ticks;
  out->comm = std::string(content.substr(open_paren + 1, close_paren - open_paren - 1));
  out->is_dead = (state == 'Z' || state == 'X' || state == 'x');
  return true;
}

bool ReadProcStatIdentity(int32_t pid, ProcStatIdentity* out) {
  char buf[kMaxProcStatBytes];
  const ssize_t n = ReadSmallProcFile(system::ProcPidPath(pid, "stat"), buf, sizeof(buf));
  if (n <= 0) {
    return false;
  }
  return ParseProcStatIdentity(std::string_view(buf, static_cast<size_t>(n)), out);
}

std::string ReadProcCmdlineBounded(int32_t pid) {
  char buf[ProcParser::kMaxCmdlineBytes];
  const ssize_t n = ReadSmallProcFile(system::ProcPidPath(pid, "cmdline"), buf, sizeof(buf));
  if (n <= 0) {
    return "";
  }
  std::string cmdline(buf, static_cast<size_t>(n));
  cmdline.erase(std::remove(cmdline.begin(), cmdline.end(), '\n'), cmdline.end());
  if (!cmdline.empty() && cmdline.back() == '\0') {
    cmdline.pop_back();
  }
  std::replace(cmdline.begin(), cmdline.end(), '\0', ' ');
  return cmdline;
}

}  // namespace

Status ProcessStatsConnector::InitImpl() {
  sampling_freq_mgr_.set_period(kSamplingPeriod);
  push_freq_mgr_.set_period(kPushPeriod);
  initial_procs_transferred_ = false;
  return Status::OK();
}

Status ProcessStatsConnector::StopImpl() { return Status::OK(); }

void ProcessStatsConnector::TransferProcessStatsTable(ConnectorContext* ctx,
                                                      DataTable* data_table) {
  const absl::flat_hash_map<md::UPID, md::PIDInfoUPtr>& pid_info_by_upid = ctx->GetPIDInfoMap();

  int64_t timestamp = AdjustedSteadyClockNowNS();

  for (const auto& [upid, pid_info] : pid_info_by_upid) {
    // TODO(zasgar): Fix condition for dead pids after helper function is added.
    if (pid_info == nullptr || pid_info->stop_time_ns() > 0) {
      // PID has been stopped.
      continue;
    }

    ProcParser::ProcessStats stats;
    int32_t pid = upid.pid();
    // TODO(zasgar): We should double check the process start time to make sure it still the same
    // PID.
    auto s1 =
        proc_parser_->ParseProcPIDStat(pid, system::Config::GetInstance().PageSizeBytes(),
                                       system::Config::GetInstance().KernelTickTimeNS(), &stats);
    if (!s1.ok()) {
      VLOG(1) << absl::Substitute(
          "Failed to fetch cpu stat info for PID ($0). Error=\"$1\" skipping.", pid, s1.msg());
      continue;
    }

    auto s2 = proc_parser_->ParseProcPIDStatIO(pid, &stats);
    if (!s2.ok()) {
      VLOG(1) << absl::Substitute(
          "Failed to fetch IO stat info for PID ($0). Error=\"$1\" skipping.", pid, s2.msg());
      continue;
    }

    DataTable::RecordBuilder<&kProcessStatsTable> r(data_table, timestamp);
    // TODO(oazizi): Enable version below, once rest of the agent supports tabletization.
    //  DataTable::RecordBuilder<&kProcessStatsTable> r(data_table, upid.value(), timestamp);
    r.Append<r.ColIndex("time_")>(timestamp);
    // Tabletization key must also be appended as a column value.
    // See note in RecordBuilder class.
    r.Append<r.ColIndex("upid")>(upid.value());
    r.Append<r.ColIndex("major_faults")>(stats.major_faults);
    r.Append<r.ColIndex("minor_faults")>(stats.minor_faults);
    r.Append<r.ColIndex("cpu_utime_ns")>(stats.utime_ns);
    r.Append<r.ColIndex("cpu_ktime_ns")>(stats.ktime_ns);
    r.Append<r.ColIndex("num_threads")>(stats.num_threads);
    r.Append<r.ColIndex("vsize_bytes")>(stats.vsize_bytes);
    r.Append<r.ColIndex("rss_bytes")>(stats.rss_bytes);
    r.Append<r.ColIndex("rchar_bytes")>(stats.rchar_bytes);
    r.Append<r.ColIndex("wchar_bytes")>(stats.wchar_bytes);
    r.Append<r.ColIndex("read_bytes")>(stats.read_bytes);
    r.Append<r.ColIndex("write_bytes")>(stats.write_bytes);
  }
}

void ProcessStatsConnector::TransferProcessInitialTable(ConnectorContext* ctx,
                                                        DataTable* data_table) {
  if (initial_procs_transferred_ || ctx == nullptr || data_table == nullptr) {
    return;
  }
  initial_procs_transferred_ = true;

  absl::flat_hash_map<int32_t, ProcStatIdentity> procs_by_pid;
  std::vector<int32_t> live_pids;

  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(system::proc_path(), ec)) {
    if (ec) {
      break;
    }
    int32_t pid = 0;
    if (!absl::SimpleAtoi(entry.path().filename().string(), &pid) || pid <= 0) {
      continue;
    }
    ProcStatIdentity ident;
    if (!ReadProcStatIdentity(pid, &ident)) {
      continue;
    }
    if (!ident.is_dead) {
      live_pids.push_back(ident.pid);
    }
    procs_by_pid.emplace(ident.pid, std::move(ident));
  }

  std::sort(live_pids.begin(), live_pids.end());

  const uint32_t asid = ctx->GetASID();
  const int64_t tick_ns = system::Config::GetInstance().KernelTickTimeNS();
  const int64_t timestamp = AdjustedSteadyClockNowNS();

  for (const int32_t pid : live_pids) {
    const auto it = procs_by_pid.find(pid);
    if (it == procs_by_pid.end()) {
      continue;
    }
    const ProcStatIdentity& self = it->second;
    const md::UPID upid(asid, static_cast<uint32_t>(self.pid), self.start_time_ticks);
    const int64_t pid_start_ns = self.start_time_ticks * tick_ns;

    md::UPID parent_upid;
    int64_t ppid_start_ns = 0;
    std::string pcomm;

    if (self.ppid > 0) {
      auto parent_it = procs_by_pid.find(self.ppid);
      if (parent_it == procs_by_pid.end()) {
        ProcStatIdentity fallback_parent;
        if (ReadProcStatIdentity(self.ppid, &fallback_parent)) {
          parent_it = procs_by_pid.emplace(self.ppid, std::move(fallback_parent)).first;
        }
      }
      if (parent_it != procs_by_pid.end()) {
        const ProcStatIdentity& parent = parent_it->second;
        if (parent.pid != self.pid && parent.start_time_ticks <= self.start_time_ticks) {
          parent_upid = md::UPID(asid, static_cast<uint32_t>(parent.pid), parent.start_time_ticks);
          ppid_start_ns = parent.start_time_ticks * tick_ns;
          pcomm = parent.comm;
          ctx->AddProcessParent(upid, parent_upid);
        }
      }
    }

    auto exe_or = proc_parser_->GetExePath(self.pid);
    std::string exe = exe_or.ok() ? exe_or.ValueOrDie().string() : "";
    std::string cmdline = ReadProcCmdlineBounded(self.pid);

    DataTable::RecordBuilder<&kProcessInitialTable> r(data_table, timestamp);
    r.Append<r.ColIndex("time_")>(timestamp);
    r.Append<r.ColIndex("upid")>(upid.value());
    r.Append<r.ColIndex("parent_upid")>(parent_upid.value());
    r.Append<r.ColIndex("pid")>(static_cast<int64_t>(self.pid));
    r.Append<r.ColIndex("ppid")>(static_cast<int64_t>(self.ppid));
    r.Append<r.ColIndex("pid_start_ns")>(pid_start_ns);
    r.Append<r.ColIndex("ppid_start_ns")>(ppid_start_ns);
    r.Append<r.ColIndex("comm")>(self.comm);
    r.Append<r.ColIndex("pcomm")>(std::move(pcomm));
    r.Append<r.ColIndex("exe")>(std::move(exe));
    r.Append<r.ColIndex("cmdline")>(std::move(cmdline));
  }
}

void ProcessStatsConnector::TransferDataImpl(ConnectorContext* ctx) {
  DCHECK_EQ(data_tables_.size(), kTables.size());
  if (ctx == nullptr) {
    return;
  }

  if (!initial_procs_transferred_) {
    auto* init_table = data_tables_[kProcInitialTableNum];
    if (init_table != nullptr) {
      TransferProcessInitialTable(ctx, init_table);
    }
  }

  auto* stats_table = data_tables_[kProcStatsTableNum];
  if (stats_table != nullptr) {
    TransferProcessStatsTable(ctx, stats_table);
  }
}

}  // namespace stirling
}  // namespace px
