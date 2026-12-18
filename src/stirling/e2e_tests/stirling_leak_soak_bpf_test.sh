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

# Hermetic Stirling soak test supporting:
#  1) >= 30-min ASan + LeakSanitizer soak (--mode=asan) with clean main() shutdown
#  2) Multi-interval tcmalloc .heap diff + TableStore-vs-Non-TableStore RSS split (--mode=heap_diff)
# Drives continuous HTTP/1.1 + Go TLS/HTTP2 gRPC + short-lived process/ELF churn.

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

mode="$1"
stirling_wrapper="$2"
http_server="${3:-}"
http_client="${4:-}"
grpc_tls_server="${5:-}"
grpc_tls_client="${6:-}"

if [[ $EUID -ne 0 ]]; then
  sudo -n echo
fi

http_port=""
grpc_port=""
load_supervisor_pid=""

start_servers() {
  if [[ -n "${http_server}" && -x "${http_server}" ]]; then
    "${http_server}" -port=0 > "${work_dir}/http_port" 2> "${work_dir}/http_server.err" &
    bg_pids+=("$!")
    for _ in $(seq 1 50); do
      if [[ -s "${work_dir}/http_port" ]]; then
        http_port="$(cat "${work_dir}/http_port")"
        break
      fi
      sleep 0.1
    done
    echo "Started Go HTTP server on 127.0.0.1:${http_port}"
  fi

  if [[ -n "${grpc_tls_server}" && -x "${grpc_tls_server}" ]]; then
    "${grpc_tls_server}" > "${work_dir}/grpc_port" 2> "${work_dir}/grpc_server.err" &
    bg_pids+=("$!")
    for _ in $(seq 1 50); do
      if [[ -s "${work_dir}/grpc_port" ]]; then
        grpc_port="$(cat "${work_dir}/grpc_port")"
        break
      fi
      sleep 0.1
    done
    echo "Started Go TLS gRPC server on 127.0.0.1:${grpc_port}"
  fi
}

start_continuous_workload_after_init() {
  local log_file="$1"
  (
    child_pids=()
    # shellcheck disable=SC2317
    stop_children() {
      for cpid in "${child_pids[@]}"; do
        kill "${cpid}" > /dev/null 2>&1 || true
        wait "${cpid}" > /dev/null 2>&1 || true
      done
    }
    trap 'stop_children; exit 0' SIGINT SIGTERM
    trap stop_children EXIT

    while [[ ! -f "${log_file}" ]] || ! grep -q "Stirling is running" "${log_file}" 2>/dev/null; do
      sleep 0.5
    done

    if [[ -n "${http_port}" && -x "${http_client}" ]]; then
      "${http_client}" \
        -address="127.0.0.1:${http_port}" \
        -reqType=get \
        -name=PixieLeakSoak \
        -count=0 \
        -sleep=50 \
        -quiet=true > /dev/null 2>&1 &
      child_pids+=("$!")
    fi

    if [[ -n "${grpc_port}" && -x "${grpc_tls_client}" ]]; then
      (
        while true; do
          "${grpc_tls_client}" --address="127.0.0.1:${grpc_port}" > /dev/null 2>&1 || true
          sleep 0.5
        done
      ) > /dev/null 2>&1 &
      child_pids+=("$!")
    fi

    # Short-lived process + ELF + HTTP churn loop (~4 short-lived processes/sec)
    (
      while true; do
        if [[ -n "${http_port}" ]] && command -v curl &> /dev/null; then
          curl -fsS "http://127.0.0.1:${http_port}/sayhello?name=churn" > /dev/null 2>&1 || true
        fi
        if [[ -n "${http_port}" && -x "${http_client}" ]]; then
          "${http_client}" \
            -address="127.0.0.1:${http_port}" \
            -reqType=get \
            -name=ShortLivedProc \
            -count=2 \
            -sleep=10 \
            -quiet=true > /dev/null 2>&1 || true
        else
          /bin/true
        fi
        sleep 0.3
      done
    ) > /dev/null 2>&1 &
    child_pids+=("$!")

    wait
  ) > /dev/null 2>&1 &
  load_supervisor_pid="$!"
  bg_pids+=("${load_supervisor_pid}")
}

stop_workload() {
  for pid in "${bg_pids[@]}"; do
    kill "${pid}" > /dev/null 2>&1 || true
    wait "${pid}" > /dev/null 2>&1 || true
  done
  bg_pids=()
}

start_servers

prof_dir="${work_dir}/profiles"
mkdir -p "${prof_dir}"
wrapper_log="${prof_dir}/stirling_wrapper.log"
heap_prefix="${prof_dir}/stirling_heap"

if [[ "${mode}" == "asan" ]]; then
  timeout_secs="${STIRLING_SOAK_TIMEOUT_SECS:-1810}"
  stats_secs="${STIRLING_MEMORY_STATS_SECS:-60}"
  export ASAN_OPTIONS="detect_leaks=1:handle_abort=1:allow_addr2line=true:fast_unwind_on_malloc=0"
  export LSAN_OPTIONS="report_objects=1:max_leaks=50"
  wrapper_flags=(
    "--timeout_secs=${timeout_secs}"
    "--stirling_sources=kProd"
    "--print_record_batches="
    "--color_output=false"
    "--enable_table_store=true"
    "--table_store_limit_mb=${STIRLING_TABLE_STORE_LIMIT_MB:-128}"
    "--table_store_compaction_secs=60"
    "--print_memory_stats=true"
    "--periodic_memory_stats_secs=${stats_secs}"
  )
else
  timeout_secs="${STIRLING_SOAK_TIMEOUT_SECS:-1860}"
  heap_dump_secs="${STIRLING_HEAP_DUMP_SECS:-300}"
  stats_secs="${STIRLING_MEMORY_STATS_SECS:-60}"
  export TCMALLOC_SAMPLE_PARAMETER="${TCMALLOC_SAMPLE_PARAMETER:-524288}"
  wrapper_flags=(
    "--timeout_secs=${timeout_secs}"
    "--stirling_sources=kProd"
    "--print_record_batches="
    "--color_output=false"
    "--enable_table_store=true"
    "--table_store_limit_mb=${STIRLING_TABLE_STORE_LIMIT_MB:-128}"
    "--table_store_compaction_secs=60"
    "--print_memory_stats=true"
    "--periodic_memory_stats_secs=${stats_secs}"
    "--enable_heap_profiler=true"
    "--heap_profile_prefix=${heap_prefix}"
    "--periodic_heap_dump_secs=${heap_dump_secs}"
  )
fi

echo "Running stirling_wrapper in mode=${mode} for ${timeout_secs}s..."
start_continuous_workload_after_init "${wrapper_log}"

wrapper_rc=0
run_prompt_sudo "${stirling_wrapper}" "${wrapper_flags[@]}" > "${wrapper_log}" 2>&1 || wrapper_rc="$?"

stop_workload

echo "=== stirling_wrapper exited with rc=${wrapper_rc} ==="

rss_split_file="${prof_dir}/rss_split.log"
grep "\[rss_split\]" "${wrapper_log}" > "${rss_split_file}" || true
echo "=== RSS Split Timeline (TableStore vs Non-TableStore) ==="
cat "${rss_split_file}" || true

lsan_file="${prof_dir}/lsan_report.txt"
grep -E -A 40 "ERROR: LeakSanitizer|SUMMARY: AddressSanitizer|Direct leak of|Indirect leak of" "${wrapper_log}" > "${lsan_file}" || true
if [[ -s "${lsan_file}" ]]; then
  echo "=== LeakSanitizer Report ==="
  cat "${lsan_file}"
elif [[ "${mode}" == "asan" && "${wrapper_rc}" -eq 0 ]]; then
  echo "LSAN_CLEAN: 0 leaks detected after ${timeout_secs}s soak and clean shutdown." | tee "${lsan_file}"
fi

sym_py="src/stirling/e2e_tests/symbolize_heap_diff.py"
if [[ "${mode}" != "asan" && -f "${sym_py}" ]] && command -v python3 &> /dev/null; then
  python3 "${sym_py}" --binary "${stirling_wrapper}" --outputs-dir "${prof_dir}" \
    | tee "${prof_dir}/heap_diff_report.txt" || true
fi

if [[ -n "${TEST_UNDECLARED_OUTPUTS_DIR:-}" ]]; then
  mkdir -p "${TEST_UNDECLARED_OUTPUTS_DIR}"
  cp -f "${wrapper_log}" "${TEST_UNDECLARED_OUTPUTS_DIR}/stirling_wrapper.log"
  for f in "${prof_dir}"/*.log "${prof_dir}"/*.txt "${prof_dir}"/*.heap "${prof_dir}"/*.prof; do
    if [[ -f "${f}" ]]; then
      cp -f "${f}" "${TEST_UNDECLARED_OUTPUTS_DIR}/"
    fi
  done
fi

if [[ "${wrapper_rc}" -ne 0 ]]; then
  echo "=== Tail of stirling_wrapper.log ==="
  tail -n 120 "${wrapper_log}" || true
  exit "${wrapper_rc}"
fi

grep -q "PEM_KPI:" "${wrapper_log}" || {
  echo "Missing PEM_KPI summary in stirling_wrapper.log"
  tail -n 80 "${wrapper_log}" || true
  exit 1
}

grep "PEM_KPI:" "${wrapper_log}" | tail -n 1
exit 0
