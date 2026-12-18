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

#include "src/stirling/upid/upid.h"

#define MAX_CMD_SIZE 32

// For reporting process exit. These information is read from task_struct.
struct proc_exit_event_t {
  // The time when this was captured in the BPF time.
  uint64_t timestamp_ns;

  // The unique identifier of the process.
  struct upid_t upid;

  // The exit_code from the task_struct object.
  uint32_t exit_code;

  // The process name of this process. It usually is different from the process' command line.
  // See https://unix.stackexchange.com/questions/655950/command-args-and-process-name
  // It's assigned by bpf_get_current_comm() hence the name comm.
  char comm[MAX_CMD_SIZE];

  uint64_t cgroup_id;
};

struct proc_fork_event_t {
  struct upid_t upid;
  struct upid_t parent_upid;
};

#define MAX_CGROUP_PATH_SIZE 256

struct cgroup_event_t {
  uint64_t cgroup_id;
  bool removed;
  char path[MAX_CGROUP_PATH_SIZE];
};

#define PROC_STORM_WINDOW_NS 60000000000ULL
#define PROC_STORM_MAX_TRACKED_BINS 4
#define PROC_STORM_DEFAULT_TWO_FACTOR_PER_MIN 10000ULL
#define PROC_STORM_DEFAULT_HARD_CAP_PER_MIN 50000ULL
#define PROC_STORM_DEFAULT_SAMPLE_MODULO 64ULL

// Per-cgroup sliding 2-bucket (60s) fork+exec rate and distinct-binary tracker.
// Maintained in BPF_LRU_HASH(cgroup_storm_map) to throttle process storms in-kernel
// before perf_submit while preserving a 1-in-N sampled stream and neighbour isolation.
struct cgroup_storm_state_t {
  uint64_t window_start_ns;
  uint64_t curr_fork_exec;
  uint64_t prev_fork_exec;
  uint64_t distinct_bins[PROC_STORM_MAX_TRACKED_BINS];
  uint32_t curr_num_bins;
  uint32_t prev_num_bins;
  uint32_t curr_has_exec;
  uint32_t pad0;
  uint64_t throttled_exit_seq;
  uint64_t throttled_exits;
  uint64_t throttled_fork_seq;
  uint64_t throttled_forks;
};

// Specifies the corresponding indexes of the entries of a per-cpu array.
enum proc_exit_trace_control_value_index_t {
  TASK_STRUCT_EXIT_CODE_OFFSET_INDEX,
  PROC_STORM_BREAKER_ENABLED_INDEX,
  PROC_STORM_TWO_FACTOR_THRESHOLD_INDEX,
  PROC_STORM_HARD_CAP_THRESHOLD_INDEX,
  PROC_STORM_SAMPLE_MODULO_INDEX,
  NUM_CONTROL_VALUES,
};

const char kProcExitControlValuesArrayName[] = "control_values";
const char kCgroupStormMapName[] = "cgroup_storm_map";
