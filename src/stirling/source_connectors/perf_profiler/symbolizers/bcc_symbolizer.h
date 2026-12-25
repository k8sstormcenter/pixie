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

#include <memory>

#include "src/stirling/source_connectors/perf_profiler/symbolizers/symbolizer.h"

namespace px {
namespace stirling {

/**
 * A Symbolizer that uses BCC's symbolizer under the hood.
 */
class BCCSymbolizer : public Symbolizer, public NotCopyMoveable {
 public:
  static StatusOr<std::unique_ptr<Symbolizer>> Create();

  profiler::SymbolizerFn GetSymbolizerFn(const struct upid_t& upid) override;
  void IterationPreTick() override {}
  void IterationPostTick() override;
  void ResetSweepStats() override { bcc_symbolizer_.ResetSweepStats(); }
  SymbolizerSweepStats GetSweepStats() const override {
    return {
        .symbolizers_created = bcc_symbolizer_.sweep_symbolizers_created(),
        .create_ns = bcc_symbolizer_.sweep_create_ns(),
        .lookup_ns = bcc_symbolizer_.sweep_lookup_ns(),
        .max_lookup_ns = bcc_symbolizer_.sweep_max_lookup_ns(),
    };
  }
  void DeleteUPID(const struct upid_t& upid) override;
  bool Uncacheable(const struct upid_t& /*upid*/) override { return false; }

  size_t num_sym_caches() const { return bcc_symbolizer_.num_sym_caches(); }
  size_t sym_caches_bucket_count() const { return bcc_symbolizer_.sym_caches_bucket_count(); }

 private:
  BCCSymbolizer() = default;
  bpf_tools::BCCSymbolizer bcc_symbolizer_;
};

}  // namespace stirling
}  // namespace px
