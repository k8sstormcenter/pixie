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

#include "src/stirling/utils/proc_path_tools.h"

#include <filesystem>
#include <memory>
#include <utility>

#include "src/common/fs/fs_wrapper.h"
#include "src/common/system/config.h"
#include "src/common/system/proc_pid_path.h"

namespace px {
namespace stirling {

StatusOr<std::filesystem::path> GetSelfPath() {
  // Resolve via /proc/self/exe instead of /proc/<getpid()>/exe so this still points to the
  // calling process when running in a nested PID namespace with an ancestor /proc mount.
  const auto exe_link = px::system::ProcPath("self", "exe");
  PX_ASSIGN_OR_RETURN(const std::filesystem::path self_exe, fs::ReadSymlink(exe_link));
  if (self_exe.empty() || self_exe == "/") {
    return error::Internal("Symlink appears malformed.");
  }
  return self_exe;
}

}  // namespace stirling
}  // namespace px
