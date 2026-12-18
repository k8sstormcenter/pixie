#!/bin/bash -e

# Copyright 2018- The Pixie Authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0

# This test checks the CPU + memory (VmRSS/PSS/tcmalloc + BPF/PerfBuffer) overhead
# and captures gperftools CPU (.prof) + Heap (.hprof) profiles of stirling_wrapper
# under a reproducible loopback HTTP workload.

set -o pipefail

work_dir="$(mktemp -d)"
bg_pids=()

# shellcheck disable=SC2317
cleanup() {
  for pid in "${bg_pids[@]}"; do
    kill "${pid}" &> /dev/null || true
    wait "${pid}" &> /dev/null || true
  done
  kill "$(jobs -p)" &> /dev/null || true
  rm -rf "${work_dir}" || true
}
trap cleanup SIGINT SIGTERM EXIT

# shellcheck source=./src/stirling/scripts/utils.sh
source src/stirling/scripts/utils.sh

# shellcheck source=./src/stirling/scripts/test_utils.sh
source src/stirling/scripts/test_utils.sh

stirling_wrapper="$1"
http_server="${2:-}"
http_client="${3:-}"

# If not running with admin privileges, check if sudo will work.
if [[ $EUID -ne 0 ]]; then
  echo "If trying to run this locally, use: sudo ./src/stirling/e2e_tests/stirling_perf_bpf_test.sh"
  echo "(or run 'sudo echo', enter password and try again)"

  # Check that sudo won't block, otherwise this will error and the script will exit.
  sudo -n echo
fi

###############################################################################
# Start idle loopback HTTP server first; defer HTTP client load until after
# Stirling finishes BCC compilation ("Stirling is running").
###############################################################################

http_port=""
http_mode="fallback"

start_loopback_http_server() {
  if [[ -n "${http_server}" && -x "${http_server}" && -n "${http_client}" && -x "${http_client}" ]]; then
    "${http_server}" -port=0 > "${work_dir}/http_port" 2> "${work_dir}/http_server.err" &
    bg_pids+=("$!")
    for _ in $(seq 1 50); do
      if [[ -s "${work_dir}/http_port" ]]; then
        http_port="$(cat "${work_dir}/http_port")"
        break
      fi
      sleep 0.1
    done
    if [[ -n "${http_port}" ]]; then
      http_mode="go"
      echo "Started idle Go HTTP loopback server on 127.0.0.1:${http_port}"
      return 0
    fi
  fi

  # Fallback when invoked standalone without go_http_server/go_http_client args.
  http_port="18089"
  mkdir -p "${work_dir}/www"
  printf '{"greeter":"Hello PixiePerfBenchmark!"}\n' > "${work_dir}/www/index.json"
  if command -v python3 &> /dev/null; then
    python3 -m http.server "${http_port}" --bind 127.0.0.1 --directory "${work_dir}/www" > /dev/null 2>&1 &
    bg_pids+=("$!")
    echo "Started idle Python HTTP loopback server on 127.0.0.1:${http_port}"
  elif command -v busybox &> /dev/null; then
    busybox httpd -f -p "127.0.0.1:${http_port}" -h "${work_dir}/www" > /dev/null 2>&1 &
    bg_pids+=("$!")
    echo "Started idle BusyBox HTTP loopback server on 127.0.0.1:${http_port}"
  fi
}

start_http_load_when_stirling_running() {
  local log_file="$1"
  (
    load_pids=()
    # shellcheck disable=SC2317
    cleanup_load() {
      for cpid in "${load_pids[@]}"; do
        kill "${cpid}" > /dev/null 2>&1 || true
        wait "${cpid}" > /dev/null 2>&1 || true
      done
    }
    trap 'cleanup_load; exit 0' SIGINT SIGTERM
    trap cleanup_load EXIT

    while [[ ! -f "${log_file}" ]] || ! grep -q "Stirling is running" "${log_file}" 2>/dev/null; do
      sleep 0.5
    done

    if [[ "${http_mode}" == "go" ]]; then
      "${http_client}" \
        -address="127.0.0.1:${http_port}" \
        -reqType=get \
        -name=PixiePerfBenchmark \
        -count=0 \
        -sleep=50 \
        -quiet=true > /dev/null 2>&1 &
      load_pids+=("$!")
      if command -v curl &> /dev/null; then
        (
          while true; do
            curl -fsS "http://127.0.0.1:${http_port}/sayhello?name=curl_probe" > /dev/null 2>&1 || true
            sleep 0.2
          done
        ) > /dev/null 2>&1 &
        load_pids+=("$!")
      fi
    elif command -v curl &> /dev/null; then
      (
        while true; do
          curl -fsS "http://127.0.0.1:${http_port}/index.json" > /dev/null 2>&1 || true
          sleep 0.2
        done
      ) > /dev/null 2>&1 &
      load_pids+=("$!")
    fi

    wait
  ) > /dev/null 2>&1 &
  bg_pids+=("$!")
}

stop_loopback_http_workload() {
  for pid in "${bg_pids[@]}"; do
    kill "${pid}" &> /dev/null || true
    wait "${pid}" &> /dev/null || true
  done
  bg_pids=()
}

start_loopback_http_server

###############################################################################
# Main test: Run stirling_wrapper with CPU/Heap profiling and memory telemetry.
###############################################################################

TIMEOUT_SECS="${STIRLING_PERF_TIMEOUT_SECS:-30}"
prof_dir="${work_dir}/profiles"
mkdir -p "${prof_dir}"
cpu_profile_prefix="${prof_dir}/stirling_cpu"
heap_profile_prefix="${prof_dir}/stirling_heap"
wrapper_log="${work_dir}/stirling_wrapper.log"
: > "${wrapper_log}"

start_http_load_when_stirling_running "${wrapper_log}"

echo "Running stirling_wrapper for ${TIMEOUT_SECS} seconds after init."
wrapper_flags=(
  "--timeout_secs=${TIMEOUT_SECS}"
  "--stirling_sources=kProd"
  "--print_record_batches="
  "--print_memory_stats"
  "--enable_cpu_profiler"
  "--cpu_profile_prefix=${cpu_profile_prefix}"
  "--enable_heap_profiler"
  "--heap_profile_prefix=${heap_profile_prefix}"
)
run_prompt_sudo "${stirling_wrapper}" "${wrapper_flags[@]}" 2>&1 | tee "${wrapper_log}"

stop_loopback_http_workload

###############################################################################
# Archive raw profiles and run pprof symbolication when available.
###############################################################################

cpu_prof="${cpu_profile_prefix}.prof"
heap_hprof="${prof_dir}/stirling_heap.hprof"
heap_post_init_hprof="${prof_dir}/stirling_heap_post_init.hprof"

shopt -s nullglob
heap_files=("${heap_profile_prefix}".*.heap)
shopt -u nullglob
if [[ "${#heap_files[@]}" -gt 0 ]]; then
  cp -f "${heap_files[0]}" "${heap_post_init_hprof}"
  last_idx=$(( ${#heap_files[@]} - 1 ))
  cp -f "${heap_files[${last_idx}]}" "${heap_hprof}"
fi

if [[ -n "${TEST_UNDECLARED_OUTPUTS_DIR:-}" ]]; then
  mkdir -p "${TEST_UNDECLARED_OUTPUTS_DIR}"
  cp -f "${wrapper_log}" "${TEST_UNDECLARED_OUTPUTS_DIR}/stirling_wrapper.log"
  for f in "${prof_dir}"/*.prof "${prof_dir}"/*.hprof "${prof_dir}"/*.heap; do
    if [[ -f "${f}" ]]; then
      cp -f "${f}" "${TEST_UNDECLARED_OUTPUTS_DIR}/"
    fi
  done
fi

find_pprof_bin() {
  local cand
  for cand in pprof google-pprof /opt/px_dev/tools/gperftools/bin/pprof; do
    if command -v "${cand}" &> /dev/null; then
      command -v "${cand}"
      return 0
    fi
  done
  return 1
}

if symbolizer="$(command -v llvm-symbolizer || command -v llvm-symbolizer-15 || true)" && [[ -n "${symbolizer}" ]]; then
  export PPROF_BINARY_PATH="${symbolizer}"
  export LLVM_SYMBOLIZER_PATH="${symbolizer}"
fi

if pprof_bin="$(find_pprof_bin)"; then
  echo "Symbolicating profiles with ${pprof_bin}..."
  if [[ -s "${cpu_prof}" ]]; then
    cpu_top="$("${pprof_bin}" -top -cum "${stirling_wrapper}" "${cpu_prof}" 2>/dev/null | head -n 26 || true)"
    if [[ -n "${cpu_top}" ]]; then
      echo "=== pprof CPU Top 20 (-cum) ==="
      echo "${cpu_top}"
      if [[ -n "${TEST_UNDECLARED_OUTPUTS_DIR:-}" ]]; then
        printf '%s\n' "${cpu_top}" > "${TEST_UNDECLARED_OUTPUTS_DIR}/cpu_pprof_top.txt"
      fi
      if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
        {
          echo "### stirling_wrapper CPU Profile Top 20 (\`-cum\`)"
          echo '```text'
          echo "${cpu_top}"
          echo '```'
        } >> "${GITHUB_STEP_SUMMARY}"
      fi
    fi
  fi

  if [[ -s "${heap_hprof}" ]]; then
    heap_top="$("${pprof_bin}" -top -inuse_space "${stirling_wrapper}" "${heap_hprof}" 2>/dev/null | head -n 26 || true)"
    if [[ -n "${heap_top}" ]]; then
      echo "=== pprof Heap Top 20 (-inuse_space) ==="
      echo "${heap_top}"
      if [[ -n "${TEST_UNDECLARED_OUTPUTS_DIR:-}" ]]; then
        printf '%s\n' "${heap_top}" > "${TEST_UNDECLARED_OUTPUTS_DIR}/heap_pprof_top.txt"
      fi
      if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
        {
          echo "### stirling_wrapper Heap Profile Top 20 (\`-inuse_space\`)"
          echo '```text'
          echo "${heap_top}"
          echo '```'
        } >> "${GITHUB_STEP_SUMMARY}"
      fi
    fi
  fi
fi

###############################################################################
# Check CPU & PEM_KPI telemetry output.
###############################################################################

kpi_line="$(grep "PEM_KPI:" "${wrapper_log}" | tail -n 1 || true)"
steady_cpu_usage=""
if [[ -n "${kpi_line}" ]]; then
  echo "${kpi_line}"
  steady_cpu_usage="$(echo "${kpi_line}" | grep -Eo 'pem_cpu_pct=[0-9]+(\.[0-9]+)?' | cut -d= -f2 || true)"
fi

# Grab the steady-state CPU usage from PEM_KPI (excluding one-time BCC/LLVM Init compile CPU),
# falling back to ProcessStatsMonitor's "CPU usage:" line if PEM_KPI was not emitted.
total_cpu_usage="${steady_cpu_usage}"
if [[ -z "${total_cpu_usage}" ]]; then
  total_cpu_usage=$(grep "CPU usage" "${wrapper_log}" | tail -n 1 \
    | awk -F"CPU usage: " '{print $2}' \
    | awk -F", " '{print $3}' \
    | awk -F "%" '{print $1}')
fi
echo "Steady-state CPU usage (%): ${total_cpu_usage}"

if [[ -z "${total_cpu_usage}" ]]; then
  echo "Failed to parse total CPU usage from stirling_wrapper output"
  exit 1
fi

if [[ "${TESTING_UNDER_QEMU:-false}" == "true" ]]; then
  # 2-vCPU QEMU emulation with active HTTP loopback workload + gperftools profiling
  # incurs software/virtualization overhead relative to bare metal.
  CPU_USAGE_PCT_LIMIT="${STIRLING_QEMU_CPU_USAGE_PCT_LIMIT:-100}"
else
  CPU_USAGE_PCT_LIMIT="${STIRLING_CPU_USAGE_PCT_LIMIT:-10}"
fi

# Using awk because bash doesn't support floating point compare.
if (( $(awk -v a="${total_cpu_usage}" -v b="${CPU_USAGE_PCT_LIMIT}" 'BEGIN{print(a>b)}') )); then
  echo "Test FAILED (CPU ${total_cpu_usage}% > limit ${CPU_USAGE_PCT_LIMIT}%)"
  exit 1
fi

echo "Test PASSED (CPU ${total_cpu_usage}% <= limit ${CPU_USAGE_PCT_LIMIT}%)"
exit 0
