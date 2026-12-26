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

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include "src/common/base/base.h"

namespace px {
namespace stirling {
namespace utils {

struct TaskStructOffsets {
  uint64_t real_start_time_offset = 0;
  uint64_t group_leader_offset = 0;
  uint64_t exit_code_offset = 0;

  std::string ToString() const {
    return absl::Substitute("{real_start_time=$0, group_leader=$1, exit_code=$2}",
                            real_start_time_offset, group_leader_offset, exit_code_offset);
  }

  bool operator==(const TaskStructOffsets& other) const {
    return real_start_time_offset == other.real_start_time_offset &&
           group_leader_offset == other.group_leader_offset &&
           exit_code_offset == other.exit_code_offset;
  }
};

/**
 * Parses raw little-endian kernel BTF bytes to resolve task_struct field offsets.
 * Handles direct fields, legacy real_start_time (< Linux 5.5), start_boottime (Linux 5.5+),
 * and anonymous nested struct/union members (e.g. Linux 5.16+/6.x struct_group()).
 */
StatusOr<TaskStructOffsets> ResolveTaskStructOffsetsFromBTFBytes(std::string_view btf_data);

/**
 * Reads kernel BTF from btf_path (or /sys/kernel/btf/vmlinux and its host-path equivalent when
 * empty) and resolves task_struct field offsets.
 */
StatusOr<TaskStructOffsets> ResolveTaskStructOffsetsFromBTF(
    const std::filesystem::path& btf_path = "");

/**
 * Uses BPF probes in a subprocess and exit tracepoint to resolve task_struct offsets by scanning
 * raw task_struct memory. Exposed for fallback and cross-check testing against BTF resolution.
 */
StatusOr<TaskStructOffsets> ResolveTaskStructOffsetsViaProbes();

/**
 * Resolves task_struct offsets for start_boottime/real_start_time, group_leader, and exit_code.
 * Prefers /sys/kernel/btf/vmlinux when available and falls back to
 * ResolveTaskStructOffsetsViaProbes().
 */
StatusOr<TaskStructOffsets> ResolveTaskStructOffsets();

/**
 * The core logic for ResolveTaskStructOffsetsViaProbes (start time and group_leader).
 * This is exposed for testing purposes only.
 */
StatusOr<TaskStructOffsets> ResolveTaskStructOffsetsCore();

}  // namespace utils
}  // namespace stirling
}  // namespace px
