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

#include "src/common/base/base.h"
#include "src/stirling/upid/upid.h"

namespace px {
namespace stirling {
namespace java {

// Loads the Java TLS agent into a JVM: copies the agent jar and its native library into the file
// system of the JVM and asks the JVM to load the jar. Returns OK if the JVM has the native library
// mapped afterwards, which includes the case that an earlier call has loaded the agent.
//
// Asking the JVM moves the calling process into the namespaces of the JVM, so this can be called
// once per process.
Status LoadJavaTLSAgent(const struct upid_t& upid, const std::filesystem::path& agent_jar,
                        const std::filesystem::path& native_lib);

}  // namespace java
}  // namespace stirling
}  // namespace px
