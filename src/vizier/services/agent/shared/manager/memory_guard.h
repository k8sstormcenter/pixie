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

#include <cstdint>
#include <filesystem>
#include <functional>

#include "src/common/base/base.h"
#include "src/common/perf/tcmalloc.h"

DECLARE_double(agent_query_memory_limit_ratio);
DECLARE_int64(agent_query_max_rss_mb);
DECLARE_int32(pem_max_pending_queries);
DECLARE_int32(kelvin_max_concurrent_queries);

namespace px {
namespace vizier {
namespace agent {

struct AgentMemorySample {
  uint64_t usage_bytes = 0;
  uint64_t limit_bytes = 0;
};

using AgentMemorySampleFn = std::function<AgentMemorySample()>;

// Reads current process / container working-set memory usage and cgroup limit.
AgentMemorySample ReadAgentMemorySample();

// Testable helper reading cgroup v2/v1 and procfs paths rooted at custom locations.
AgentMemorySample ReadAgentMemorySampleFromPaths(const std::filesystem::path& proc_cgroup_path,
                                                 const std::filesystem::path& cgroup_root,
                                                 const std::filesystem::path& proc_statm_path);

uint64_t ComputeEffectiveMemoryThresholdBytes(const AgentMemorySample& sample, double limit_ratio,
                                              int64_t max_rss_mb);

// Checks whether agent memory usage allows admitting a new query. When usage initially
// exceeds the configured threshold, releases free heap pages once and re-samples before
// returning RESOURCE_UNAVAILABLE.
Status CheckAgentQueryMemoryAdmission(
    const AgentMemorySampleFn& sample_fn, double limit_ratio, int64_t max_rss_mb,
    const std::function<void()>& release_fn = &px::ReleaseFreeMemory);

}  // namespace agent
}  // namespace vizier
}  // namespace px
