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

#include "src/vizier/services/agent/shared/manager/memory_guard.h"

#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include <absl/strings/ascii.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_split.h>
#include <absl/strings/strip.h>
#include <absl/strings/substitute.h>

DEFINE_double(agent_query_memory_limit_ratio,
              gflags::DoubleFromEnv("PL_AGENT_QUERY_MEMORY_LIMIT_RATIO", 0.85),
              "Fraction of cgroup memory limit above which new queries are refused "
              "(<= 0 or >= 1 disables ratio guard).");
DEFINE_int64(agent_query_max_rss_mb, gflags::Int64FromEnv("PL_AGENT_QUERY_MAX_RSS_MB", 0),
             "Maximum process memory usage in MiB above which new queries are refused "
             "(<= 0 disables explicit cap).");
DEFINE_int32(pem_max_pending_queries, gflags::Int32FromEnv("PL_PEM_MAX_PENDING_QUERIES", 16),
             "Maximum number of broker queries queued waiting for an execution slot "
             "(<= 0 disables queue cap).");
DEFINE_int32(kelvin_max_concurrent_queries,
             gflags::Int32FromEnv("PL_KELVIN_MAX_CONCURRENT_QUERIES", 8),
             "Maximum number of concurrent broker queries executing on Kelvin "
             "(<= 0 disables concurrency cap).");

namespace px {
namespace vizier {
namespace agent {

namespace {

// Kernel cgroup v1/v2 "unlimited" sentinel threshold (1 EiB).
constexpr uint64_t kUnlimitedCgroupBytes = (1ULL << 60);
constexpr uint64_t kBytesPerMiB = 1024ULL * 1024ULL;

bool ReadFirstLine(const std::filesystem::path& path, std::string* out) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return false;
  }
  if (!std::getline(ifs, *out)) {
    return false;
  }
  absl::StripAsciiWhitespace(out);
  return !out->empty();
}

bool ReadUint64File(const std::filesystem::path& path, uint64_t* out) {
  std::string line;
  if (!ReadFirstLine(path, &line)) {
    return false;
  }
  if (line == "max") {
    *out = 0;
    return true;
  }
  uint64_t val = 0;
  if (!absl::SimpleAtoi(line, &val)) {
    return false;
  }
  *out = val;
  return true;
}

uint64_t ReadKeyedStatFile(const std::filesystem::path& path, absl::string_view wanted_key) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return 0;
  }
  std::string line;
  while (std::getline(ifs, line)) {
    std::vector<absl::string_view> parts = absl::StrSplit(line, ' ', absl::SkipEmpty());
    if (parts.size() == 2 && parts[0] == wanted_key) {
      uint64_t val = 0;
      if (absl::SimpleAtoi(parts[1], &val)) {
        return val;
      }
    }
  }
  return 0;
}

struct CgroupSubpaths {
  std::string v2_subpath;
  std::string v1_memory_subpath;
};

CgroupSubpaths ParseProcCgroup(const std::filesystem::path& proc_cgroup_path) {
  CgroupSubpaths out;
  std::ifstream ifs(proc_cgroup_path);
  if (!ifs.is_open()) {
    return out;
  }
  std::string line;
  while (std::getline(ifs, line)) {
    std::vector<absl::string_view> fields = absl::StrSplit(line, absl::MaxSplits(':', 2));
    if (fields.size() != 3) {
      continue;
    }
    absl::string_view subsys = fields[1];
    absl::string_view raw_path = absl::StripPrefix(fields[2], "/");
    if (fields[0] == "0" && subsys.empty()) {
      out.v2_subpath = std::string(raw_path);
    } else {
      for (absl::string_view ctrl : absl::StrSplit(subsys, ',')) {
        if (ctrl == "memory") {
          out.v1_memory_subpath = std::string(raw_path);
          break;
        }
      }
    }
  }
  return out;
}

uint64_t NormalizeLimit(uint64_t raw_limit) {
  if (raw_limit == 0 || raw_limit >= kUnlimitedCgroupBytes) {
    return 0;
  }
  return raw_limit;
}

// Walks from `leaf_dir` up toward `stop_parent` (exclusive) to find the tightest cgroup limit.
uint64_t ReadTightestAncestorLimit(const std::filesystem::path& leaf_dir,
                                   const std::filesystem::path& stop_parent,
                                   absl::string_view limit_filename) {
  uint64_t tightest = 0;
  std::error_code ec;
  std::filesystem::path cur = leaf_dir;
  for (int depth = 0; depth < 16 && !cur.empty(); ++depth) {
    if (!stop_parent.empty() && std::filesystem::equivalent(cur, stop_parent, ec)) {
      break;
    }
    uint64_t raw_limit = 0;
    if (ReadUint64File(cur / std::string(limit_filename), &raw_limit)) {
      const uint64_t lim = NormalizeLimit(raw_limit);
      if (lim > 0 && (tightest == 0 || lim < tightest)) {
        tightest = lim;
      }
    }
    const auto parent = cur.parent_path();
    if (parent == cur) {
      break;
    }
    cur = parent;
  }
  return tightest;
}

bool TryReadCgroupV2Dir(const std::filesystem::path& dir,
                        const std::filesystem::path& ancestor_stop, AgentMemorySample* out) {
  uint64_t current = 0;
  if (!ReadUint64File(dir / "memory.current", &current)) {
    return false;
  }
  const uint64_t inactive_file = ReadKeyedStatFile(dir / "memory.stat", "inactive_file");
  out->usage_bytes = current > inactive_file ? (current - inactive_file) : current;
  if (!ancestor_stop.empty()) {
    out->limit_bytes = ReadTightestAncestorLimit(dir, ancestor_stop, "memory.max");
  } else {
    uint64_t raw_max = 0;
    if (ReadUint64File(dir / "memory.max", &raw_max)) {
      out->limit_bytes = NormalizeLimit(raw_max);
    }
  }
  return true;
}

bool TryReadCgroupV1Dir(const std::filesystem::path& dir,
                        const std::filesystem::path& ancestor_stop, AgentMemorySample* out) {
  uint64_t current = 0;
  if (!ReadUint64File(dir / "memory.usage_in_bytes", &current)) {
    return false;
  }
  const uint64_t inactive_file = ReadKeyedStatFile(dir / "memory.stat", "total_inactive_file");
  out->usage_bytes = current > inactive_file ? (current - inactive_file) : current;
  if (!ancestor_stop.empty()) {
    out->limit_bytes = ReadTightestAncestorLimit(dir, ancestor_stop, "memory.limit_in_bytes");
  } else {
    uint64_t raw_max = 0;
    if (ReadUint64File(dir / "memory.limit_in_bytes", &raw_max)) {
      out->limit_bytes = NormalizeLimit(raw_max);
    }
  }
  return true;
}

uint64_t ReadProcStatmRssBytes(const std::filesystem::path& proc_statm_path) {
  std::string line;
  if (!ReadFirstLine(proc_statm_path, &line)) {
    return 0;
  }
  std::vector<absl::string_view> fields = absl::StrSplit(line, ' ', absl::SkipEmpty());
  if (fields.size() < 2) {
    return 0;
  }
  uint64_t resident_pages = 0;
  if (!absl::SimpleAtoi(fields[1], &resident_pages)) {
    return 0;
  }
  const int64_t page_size = ::sysconf(_SC_PAGESIZE);
  if (page_size <= 0) {
    return 0;
  }
  return resident_pages * static_cast<uint64_t>(page_size);
}

}  // namespace

AgentMemorySample ReadAgentMemorySampleFromPaths(const std::filesystem::path& proc_cgroup_path,
                                                 const std::filesystem::path& cgroup_root,
                                                 const std::filesystem::path& proc_statm_path) {
  AgentMemorySample sample;
  const CgroupSubpaths subpaths = ParseProcCgroup(proc_cgroup_path);

  // Prefer process-specific cgroup subpath when visible under cgroup_root (e.g. hostPID pods
  // sharing host /proc and host /sys/fs/cgroup), falling back to cgroup_root directly when
  // /sys/fs/cgroup is bind-mounted to the container's own cgroup namespace.
  bool have_cgroup_sample = false;
  if (!subpaths.v2_subpath.empty()) {
    have_cgroup_sample =
        TryReadCgroupV2Dir(cgroup_root / subpaths.v2_subpath, cgroup_root, &sample);
  }
  if (!have_cgroup_sample) {
    // Only accept root-level cgroup v2 files when memory.max is also present (non-root cgroupns).
    std::error_code ec;
    if (std::filesystem::exists(cgroup_root / "memory.max", ec) && !ec) {
      have_cgroup_sample = TryReadCgroupV2Dir(cgroup_root, {}, &sample);
    }
  }

  const std::filesystem::path v1_root = cgroup_root / "memory";
  if (!have_cgroup_sample && !subpaths.v1_memory_subpath.empty()) {
    have_cgroup_sample = TryReadCgroupV1Dir(v1_root / subpaths.v1_memory_subpath, v1_root, &sample);
  }
  if (!have_cgroup_sample) {
    have_cgroup_sample = TryReadCgroupV1Dir(v1_root, {}, &sample);
  }

  if (sample.usage_bytes == 0) {
    sample.usage_bytes = ReadProcStatmRssBytes(proc_statm_path);
  }
  if (sample.usage_bytes == 0) {
    size_t inuse_bytes = 0;
    if (px::GetTcmallocInUseBytes(&inuse_bytes)) {
      sample.usage_bytes = static_cast<uint64_t>(inuse_bytes);
    }
  }
  return sample;
}

AgentMemorySample ReadAgentMemorySample() {
  return ReadAgentMemorySampleFromPaths("/proc/self/cgroup", "/sys/fs/cgroup", "/proc/self/statm");
}

uint64_t ComputeEffectiveMemoryThresholdBytes(const AgentMemorySample& sample, double limit_ratio,
                                              int64_t max_rss_mb) {
  uint64_t threshold = 0;
  if (sample.limit_bytes > 0 && limit_ratio > 0.0 && limit_ratio < 1.0) {
    const uint64_t ratio_threshold =
        static_cast<uint64_t>(static_cast<double>(sample.limit_bytes) * limit_ratio);
    if (ratio_threshold > 0) {
      threshold = ratio_threshold;
    }
  }
  if (max_rss_mb > 0) {
    const uint64_t explicit_threshold = static_cast<uint64_t>(max_rss_mb) * kBytesPerMiB;
    threshold = (threshold == 0) ? explicit_threshold : std::min(threshold, explicit_threshold);
  }
  return threshold;
}

Status CheckAgentQueryMemoryAdmission(const AgentMemorySampleFn& sample_fn, double limit_ratio,
                                      int64_t max_rss_mb, const std::function<void()>& release_fn) {
  const auto read_fn = [&sample_fn]() -> AgentMemorySample {
    return sample_fn ? sample_fn() : ReadAgentMemorySample();
  };

  AgentMemorySample sample = read_fn();
  uint64_t threshold = ComputeEffectiveMemoryThresholdBytes(sample, limit_ratio, max_rss_mb);
  if (threshold == 0 || sample.usage_bytes <= threshold) {
    return Status::OK();
  }

  if (release_fn) {
    release_fn();
  }

  sample = read_fn();
  threshold = ComputeEffectiveMemoryThresholdBytes(sample, limit_ratio, max_rss_mb);
  if (threshold > 0 && sample.usage_bytes > threshold) {
    return error::ResourceUnavailable(
        "Agent memory usage ($0 MiB) exceeds query admission threshold ($1 MiB)",
        sample.usage_bytes / kBytesPerMiB, threshold / kBytesPerMiB);
  }
  return Status::OK();
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
