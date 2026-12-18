/*
 * This code runs using bpf in the Linux kernel.
 * Copyright 2018- The Pixie Authors.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 * SPDX-License-Identifier: GPL-2.0
 */

// LINT_C_FILE: Do not remove this line. It ensures cpplint treats this as a C file.

#include "src/stirling/bpf_tools/bcc_bpf/task_struct_utils.h"
#include "src/stirling/source_connectors/proc_exit/bcc_bpf_intf/proc_exit.h"
#include "src/stirling/upid/upid.h"

BPF_PERF_OUTPUT(proc_exit_events);
BPF_PERF_OUTPUT(proc_fork_events);
BPF_PERF_OUTPUT(cgroup_events);

BPF_TABLE("lru_hash", uint64_t, uint32_t, new_process_pids, 16384);
BPF_TABLE("lru_hash", uint64_t, struct cgroup_storm_state_t, cgroup_storm_map, 4096);

// This array records singular values that are used by probes. We group them together to reduce the
// number of arrays with only 1 element. Use of per-cpu array shall be the most efficient way,
// compared to using hash table.
BPF_PERCPU_ARRAY(control_values, uint64_t, NUM_CONTROL_VALUES);

static __inline uint64_t read_nonzero_control_value(int idx, uint64_t default_val) {
  uint64_t* val = control_values.lookup(&idx);
  if (val == NULL || *val == 0) {
    return default_val;
  }
  return *val;
}

static __inline bool storm_breaker_enabled() {
  int idx = PROC_STORM_BREAKER_ENABLED_INDEX;
  uint64_t* val = control_values.lookup(&idx);
  return val != NULL && *val != 0;
}

static __inline struct cgroup_storm_state_t* get_or_init_storm_state(uint64_t cgroup_id,
                                                                     uint64_t now_ns) {
  struct cgroup_storm_state_t* s = cgroup_storm_map.lookup(&cgroup_id);
  if (s == NULL) {
    struct cgroup_storm_state_t init = {};
    init.window_start_ns = now_ns;
    s = cgroup_storm_map.lookup_or_init(&cgroup_id, &init);
  }
  return s;
}

static __inline uint64_t advance_storm_window(struct cgroup_storm_state_t* s, uint64_t now_ns) {
  uint64_t elapsed_ns = now_ns > s->window_start_ns ? (now_ns - s->window_start_ns) : 0;
  if (elapsed_ns >= 2 * PROC_STORM_WINDOW_NS) {
    s->prev_fork_exec = 0;
    s->prev_num_bins = 0;
    s->curr_fork_exec = 0;
    s->curr_num_bins = 0;
    s->curr_has_exec = 0;
    s->distinct_bins[0] = 0;
    s->distinct_bins[1] = 0;
    s->distinct_bins[2] = 0;
    s->distinct_bins[3] = 0;
    s->window_start_ns = now_ns;
    elapsed_ns = 0;
  } else if (elapsed_ns >= PROC_STORM_WINDOW_NS) {
    s->prev_fork_exec = s->curr_fork_exec;
    s->prev_num_bins = s->curr_num_bins;
    s->curr_fork_exec = 0;
    s->curr_num_bins = 0;
    s->curr_has_exec = 0;
    s->distinct_bins[0] = 0;
    s->distinct_bins[1] = 0;
    s->distinct_bins[2] = 0;
    s->distinct_bins[3] = 0;
    s->window_start_ns += PROC_STORM_WINDOW_NS;
    elapsed_ns = now_ns > s->window_start_ns ? (now_ns - s->window_start_ns) : 0;
    if (elapsed_ns >= PROC_STORM_WINDOW_NS) {
      elapsed_ns = PROC_STORM_WINDOW_NS - 1;
    }
  }
  return elapsed_ns;
}

static __inline bool is_cgroup_storm_tripped(const struct cgroup_storm_state_t* s,
                                             uint64_t elapsed_ns) {
  uint64_t two_factor = read_nonzero_control_value(PROC_STORM_TWO_FACTOR_THRESHOLD_INDEX,
                                                   PROC_STORM_DEFAULT_TWO_FACTOR_PER_MIN);
  uint64_t hard_cap = read_nonzero_control_value(PROC_STORM_HARD_CAP_THRESHOLD_INDEX,
                                                 PROC_STORM_DEFAULT_HARD_CAP_PER_MIN);

  uint64_t prev_capped = s->prev_fork_exec > 100000000ULL ? 100000000ULL : s->prev_fork_exec;
  uint64_t weighted_rate = s->curr_fork_exec + (prev_capped * (PROC_STORM_WINDOW_NS - elapsed_ns)) /
                                                   PROC_STORM_WINDOW_NS;

  if (weighted_rate >= hard_cap) {
    return true;
  }
  if (s->curr_fork_exec >= two_factor && s->curr_num_bins <= PROC_STORM_MAX_TRACKED_BINS) {
    return true;
  }
  uint32_t max_bins = s->curr_num_bins > s->prev_num_bins ? s->curr_num_bins : s->prev_num_bins;
  if (weighted_rate >= two_factor && max_bins <= PROC_STORM_MAX_TRACKED_BINS) {
    return true;
  }
  return false;
}

static __inline uint64_t read_exit_code(const struct task_struct* task) {
  int idx = TASK_STRUCT_EXIT_CODE_OFFSET_INDEX;
  int64_t* exit_code_offset = control_values.lookup(&idx);
  // If the offset were not set (uninitialized value is 0), just use the value obtained from system
  // headers.
  if (exit_code_offset == NULL || *exit_code_offset == 0) {
    return task->exit_code;
  }
  uint32_t exit_code = 0;
  bpf_probe_read(&exit_code, sizeof(exit_code), (uint8_t*)task + *exit_code_offset);
  return exit_code;
}

// Tracks per-cgroup execve rate and binary diversity without emitting any perf buffer events.
TRACEPOINT_PROBE(sched, sched_process_exec) {
  if (!storm_breaker_enabled()) {
    return 0;
  }

  uint64_t cgroup_id = bpf_get_current_cgroup_id();
  if (cgroup_id == 0) {
    return 0;
  }

  uint64_t path_words[16] = {};
  bpf_probe_read_str(&path_words, sizeof(path_words),
                     (const char*)args + (args->data_loc_filename & 0xFFFF));

  uint64_t h = 0xcbf29ce484222325ULL;
#pragma unroll
  for (int i = 0; i < 16; ++i) {
    h = (h ^ path_words[i]) * 0x9e3779b97f4a7c15ULL;
  }
  if (h == 0) {
    h = 1;
  }

  uint64_t now_ns = bpf_ktime_get_ns();
  struct cgroup_storm_state_t* s = get_or_init_storm_state(cgroup_id, now_ns);
  if (s == NULL) {
    return 0;
  }

  advance_storm_window(s, now_ns);
  (void)__sync_fetch_and_add(&s->curr_fork_exec, 1);

  if (s->curr_has_exec == 0) {
    s->distinct_bins[0] = h;
    s->curr_num_bins = 1;
    s->curr_has_exec = 1;
  } else {
    uint32_t n = s->curr_num_bins;
    if (n <= PROC_STORM_MAX_TRACKED_BINS) {
      if ((n >= 1 && s->distinct_bins[0] == h) || (n >= 2 && s->distinct_bins[1] == h) ||
          (n >= 3 && s->distinct_bins[2] == h) || (n >= 4 && s->distinct_bins[3] == h)) {
        // Binary hash already recorded in the current 60s bucket.
      } else if (n == 0) {
        s->distinct_bins[0] = h;
        s->curr_num_bins = 1;
      } else if (n == 1) {
        s->distinct_bins[1] = h;
        s->curr_num_bins = 2;
      } else if (n == 2) {
        s->distinct_bins[2] = h;
        s->curr_num_bins = 3;
      } else if (n == 3) {
        s->distinct_bins[3] = h;
        s->curr_num_bins = 4;
      } else {
        s->curr_num_bins = PROC_STORM_MAX_TRACKED_BINS + 1;
      }
    }
  }

  return 0;
}

// A probe for the sched:sched_process_exit tracepoint.
// This probe is primarily intended for performing BPF map clean-up after a process terminates.
TRACEPOINT_PROBE(sched, sched_process_exit) {
  uint64_t id = bpf_get_current_pid_tgid();
  uint32_t tgid = id >> 32;
  uint32_t tid = id;

  bool is_thread_group_leader = tgid == tid;
  if (is_thread_group_leader) {
    uint64_t now_ns = bpf_ktime_get_ns();
    uint64_t cgroup_id = bpf_get_current_cgroup_id();

    if (storm_breaker_enabled() && cgroup_id != 0) {
      struct cgroup_storm_state_t* s = cgroup_storm_map.lookup(&cgroup_id);
      if (s != NULL) {
        uint64_t elapsed_ns = advance_storm_window(s, now_ns);
        if (is_cgroup_storm_tripped(s, elapsed_ns)) {
          uint64_t sample_modulo = read_nonzero_control_value(PROC_STORM_SAMPLE_MODULO_INDEX,
                                                              PROC_STORM_DEFAULT_SAMPLE_MODULO);
          uint64_t seq = s->throttled_exit_seq;
          (void)__sync_fetch_and_add(&s->throttled_exit_seq, 1);
          if (sample_modulo > 1 && (seq % sample_modulo) != 0) {
            (void)__sync_fetch_and_add(&s->throttled_exits, 1);
            return 0;
          }
        }
      }
    }

    struct proc_exit_event_t event = {};
    struct task_struct* task = (struct task_struct*)bpf_get_current_task();

    event.timestamp_ns = now_ns;
    event.upid.tgid = tgid;
    event.upid.start_time_ticks = read_start_boottime(task);
    event.exit_code = read_exit_code(task);
    event.cgroup_id = cgroup_id;
    bpf_get_current_comm(&event.comm, sizeof(event.comm));

    proc_exit_events.perf_submit(args, &event, sizeof(event));
  }

  return 0;
}

TRACEPOINT_PROBE(task, task_newtask) {
  if (args->clone_flags & CLONE_THREAD) {
    return 0;
  }

  uint64_t id = bpf_get_current_pid_tgid();
  uint32_t pid = args->pid;
  new_process_pids.update(&id, &pid);

  return 0;
}

int probe_wake_up_new_task(struct pt_regs* ctx) {
  uint64_t id = bpf_get_current_pid_tgid();

  uint32_t* pid_ptr = new_process_pids.lookup(&id);
  if (pid_ptr == NULL) {
    return 0;
  }
  uint32_t child_tgid = *pid_ptr;
  new_process_pids.delete(&id);

  if (storm_breaker_enabled()) {
    uint64_t cgroup_id = bpf_get_current_cgroup_id();
    if (cgroup_id != 0) {
      uint64_t now_ns = bpf_ktime_get_ns();
      struct cgroup_storm_state_t* s = get_or_init_storm_state(cgroup_id, now_ns);
      if (s != NULL) {
        uint64_t elapsed_ns = advance_storm_window(s, now_ns);
        (void)__sync_fetch_and_add(&s->curr_fork_exec, 1);
        if (s->curr_num_bins == 0) {
          uint64_t comm_words[2] = {};
          bpf_get_current_comm(&comm_words, sizeof(comm_words));
          uint64_t h = 0xcbf29ce484222325ULL;
          h = (h ^ comm_words[0]) * 0x9e3779b97f4a7c15ULL;
          h = (h ^ comm_words[1]) * 0x9e3779b97f4a7c15ULL;
          if (h == 0) {
            h = 1;
          }
          s->distinct_bins[0] = h;
          s->curr_num_bins = 1;
        }
        if (is_cgroup_storm_tripped(s, elapsed_ns)) {
          uint64_t sample_modulo = read_nonzero_control_value(PROC_STORM_SAMPLE_MODULO_INDEX,
                                                              PROC_STORM_DEFAULT_SAMPLE_MODULO);
          uint64_t seq = s->throttled_fork_seq;
          (void)__sync_fetch_and_add(&s->throttled_fork_seq, 1);
          if (sample_modulo > 1 && (seq % sample_modulo) != 0) {
            (void)__sync_fetch_and_add(&s->throttled_forks, 1);
            return 0;
          }
        }
      }
    }
  }

  struct task_struct* task = (struct task_struct*)PT_REGS_PARM1(ctx);
  struct proc_fork_event_t event = {};

  event.upid.tgid = child_tgid;
  event.upid.start_time_ticks = read_start_boottime(task);
  event.parent_upid.tgid = id >> 32;
  event.parent_upid.start_time_ticks = get_tgid_start_time();

  proc_fork_events.perf_submit(ctx, &event, sizeof(event));

  return 0;
}

TRACEPOINT_PROBE(cgroup, cgroup_mkdir) {
  struct cgroup_event_t event = {};

  event.cgroup_id = args->id;
  bpf_probe_read_str(&event.path, sizeof(event.path), (char*)args + (args->data_loc_path & 0xFFFF));

  cgroup_events.perf_submit(args, &event, sizeof(event));

  return 0;
}

TRACEPOINT_PROBE(cgroup, cgroup_rmdir) {
  struct cgroup_event_t event = {};

  event.cgroup_id = args->id;
  event.removed = true;

  cgroup_events.perf_submit(args, &event, sizeof(event));

  return 0;
}
