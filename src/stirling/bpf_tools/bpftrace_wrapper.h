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

#include <bpftrace.h>
#include <driver.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "src/common/base/base.h"

DECLARE_uint32(stirling_bpftrace_perf_rb_pages);

namespace px {
namespace stirling {
namespace bpf_tools {

// Clamps perf ring buffer page count to [1, 16384] and rounds up to a power of two.
uint64_t NormalizeBPFTracePerfRBPages(uint32_t pages);

// Dump the bpftrace program's syntax data and other relevant internal process data.
std::string DumpDriver(const bpftrace::Driver& driver);

/**
 * Wrapper around BPFTrace, as a convenience.
 */
class BPFTraceWrapper {
 public:
  /**
   * Callback from BPFTrace is a raw pointer to data which needs to be
   * interpreted as the printf data.
   */
  using PrintfCallback = std::function<void(uint8_t*)>;

  /**
   * Callback invoked whenever BPFTrace reports lost perf ring buffer events.
   */
  using LostEventsCallback = std::function<void(uint64_t)>;

  BPFTraceWrapper();

  void SetLostEventsCallback(LostEventsCallback cb) { lost_events_cb_ = std::move(cb); }

  uint64_t events_lost() const { return lost_events_->load(std::memory_order_relaxed); }

  uint64_t perf_rb_pages() const { return bpftrace_.perf_rb_pages_; }

  ~BPFTraceWrapper() { Stop(); }

  /**
   * Compiles the BPFTrace program, assuming the output mode is via printfs.
   *
   * @return error if there is a syntax or semantic error.
   *         Also errors if there is no printf statement in the compiled program,
   *         or if all the printfs in the program do not have a consistent format string.
   */
  Status CompileForPrintfOutput(std::string_view script,
                                const std::vector<std::string>& params = {});

  /**
   * Compiles the BPFTrace program, but without treating printfs in any special way.
   * Meant for model where output is through BPF maps.
   *
   * @return error if there is a syntax or semantic error.
   */
  Status CompileForMapOutput(std::string_view script, const std::vector<std::string>& params = {});

  /**
   * Deploys the previously compiled BPFTrace program.
   */
  Status Deploy(const PrintfCallback& printf_callback = nullptr);

  /**
   * Drains all of the managed perf buffers, calling the handle function for each event.
   */
  void PollPerfBuffers(int timeout_ms = 100);

  /**
   * Stops the running BPFTrace program.
   */
  void Stop();

  /**
   * Returns the fields of the BPFTrace program's printf.
   * Only valid if compiled with printf_to_table option; undefined behavior otherwise.
   */
  const std::vector<bpftrace::Field>& OutputFields() const;

  /**
   * Returns the format string of the BPFTrace program's printf.
   * Only valid if compiled with printf_to_table option, undefined behavior otherwise.
   */
  std::string_view OutputFmtStr() const;

  /**
   * Gets the specified map name, using BPFTrace name. Map name should include the '@' prefix.
   */
  bpftrace::BPFTraceMap GetBPFMap(const std::string& name);

  /**
   * Get direct access to the BPFTrace object.
   */
  bpftrace::BPFtrace* mutable_bpftrace() { return &bpftrace_; }

  static std::mutex& bpftrace_mutex();

  /**
   * Adjusts a bpftrace `nsecs` timestamp from CLOCK_BOOTTIME to CLOCK_MONOTONIC when
   * bpftrace compiles `nsecs` using bpf_ktime_get_boot_ns().
   */
  static uint64_t AdjustBPFTraceTimeToMono(uint64_t bpftrace_nsecs, bool uses_boot_clock,
                                           int64_t boot_minus_mono_ns);

  /**
   * Samples CLOCK_BOOTTIME - CLOCK_MONOTONIC in nanoseconds using back-to-back reads.
   */
  static int64_t SampleBootMinusMonoNs();

  /**
   * Returns true if the compiled bpftrace program uses bpf_ktime_get_boot_ns() for `nsecs`.
   */
  bool UsesBootTimeClock() const;

  /**
   * Converts a bpftrace `nsecs` value to CLOCK_MONOTONIC nanoseconds.
   */
  uint64_t ConvertBPFTraceTimeToMono(uint64_t bpftrace_nsecs) const {
    return AdjustBPFTraceTimeToMono(bpftrace_nsecs, UsesBootTimeClock(), boot_minus_mono_ns_);
  }

 private:
  Status Compile(std::string_view script, const std::vector<std::string>& params);

  // Checks the output for dynamic tracing:
  //  1) There must be at least one printf.
  //  2) If there is more than one printf, all printfs have a consistent format string.
  //     In other words, all printfs must output to the same table.
  Status CheckPrintfs() const;

  // Shared with CountingTextOutput so bpftrace's Output owns the pointer safely.
  std::shared_ptr<std::atomic<uint64_t>> lost_events_ = std::make_shared<std::atomic<uint64_t>>(0);
  LostEventsCallback lost_events_cb_;

  // The primary BPFtrace object.
  bpftrace::BPFtrace bpftrace_;

  // The compiled BPF bytecode.
  bpftrace::BpfBytecode bytecode_;

  int64_t boot_minus_mono_ns_ = 0;
  bool compiled_ = false;
  bool printf_to_table_ = false;
};

}  // namespace bpf_tools
}  // namespace stirling
}  // namespace px
