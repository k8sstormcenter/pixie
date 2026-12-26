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

#include "src/stirling/source_connectors/perf_profiler/java/px_jattach/java_tls_agent.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/substitute.h>

#include "src/common/system/proc_parser.h"
#include "src/common/system/proc_pid_path.h"
#include "src/stirling/source_connectors/perf_profiler/java/attach.h"

extern "C" {
// NOLINTNEXTLINE: build/include_subdir
#include "jattach.h"
}

namespace px {
namespace stirling {
namespace java {

namespace {

using ::px::system::ProcPidPath;

// JVM options with which a JVM does not load an agent on request. With the first one, the JVM
// answers the request with a thread dump on the stdout of the application.
constexpr std::string_view kNoAgentOptions[] = {
    "-XX:+DisableAttachMechanism",
    "-XX:-EnableDynamicAgentLoading",
};

// The name of HotSpot's signal dispatcher thread, cut to the length that the kernel keeps.
constexpr std::string_view kSignalDispatcherComm = "Signal Dispatch";

// Reads a whole file through a file descriptor that stays open.
StatusOr<std::string> ReadFromStart(const int fd) {
  if (lseek(fd, 0, SEEK_SET) != 0) {
    return error::System("lseek failed: $0", std::strerror(errno));
  }
  std::string contents;
  char buf[4096];
  ssize_t n;
  while ((n = read(fd, buf, sizeof(buf))) > 0) {
    contents.append(buf, n);
  }
  if (n < 0) {
    return error::System("read failed: $0", std::strerror(errno));
  }
  return contents;
}

bool HasThread(const uint32_t pid, std::string_view comm) {
  std::error_code ec;
  for (const auto& task : std::filesystem::directory_iterator(ProcPidPath(pid, "task"), ec)) {
    const StatusOr<std::string> name = ReadFileToString((task.path() / "comm").string());
    if (name.ok() && absl::StripAsciiWhitespace(name.ValueOrDie()) == comm) {
      return true;
    }
  }
  return false;
}

// Returns OK if the JVM can be asked to load the agent without a risk for the application.
// maps is the content of /proc/<pid>/maps.
Status CheckLoadable(const uint32_t pid, std::string_view maps) {
  // The agent is supported on HotSpot.
  if (!absl::StrContains(maps, "/libjvm.so") || absl::StrContains(maps, "libj9vm")) {
    return error::Unimplemented("pid $0 is not a HotSpot JVM", pid);
  }

  for (const char* file : {"cmdline", "environ"}) {
    const StatusOr<std::string> contents = ReadFileToString(ProcPidPath(pid, file).string());
    for (const std::string_view option : kNoAgentOptions) {
      if (contents.ok() && absl::StrContains(contents.ValueOrDie(), option)) {
        return error::FailedPrecondition("pid $0 runs with $1", pid, option);
      }
    }
  }

  // The request to load an agent starts with a SIGQUIT. HotSpot handles that signal once its
  // signal dispatcher runs. A JVM that is still starting, and one that runs without a dispatcher
  // (-Xrs), has the default action for it, which ends the process.
  if (!HasThread(pid, kSignalDispatcherComm)) {
    return error::FailedPrecondition("pid $0 has no signal dispatcher thread", pid);
  }
  return Status::OK();
}

// The directory in the /tmp of the target process that holds the agent jar and its native
// library.
//
// The target controls everything below /proc/<pid>/root and may be hostile, while px_jattach runs
// as root. A symlink that the target plants where px_jattach is about to write would redirect the
// write to a file of the target's choice, which can be outside of the target's file system. A
// directory that another user of the same /tmp prepares would let that user replace the jar that
// the JVM is asked to load. So this class follows no symlink in the target, does not use a
// directory that it has not created, and keeps the directory and its files owned by its own user
// and read-only for everyone else. Reading them is all that the JVM has to do.
class TargetArtifactsDir : public NotCopyMoveable {
 public:
  explicit TargetArtifactsDir(const struct upid_t& upid)
      : tmp_path_(StirlingTmpPathForUPID(upid)),
        name_(JavaTLSAgentArtifactsPath(upid).filename().string()) {}

  ~TargetArtifactsDir() {
    if (dir_fd_ >= 0) {
      close(dir_fd_);
    }
    if (tmp_fd_ >= 0) {
      close(tmp_fd_);
    }
  }

  Status Create() {
    constexpr int kDirFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    tmp_fd_ = open(tmp_path_.c_str(), kDirFlags);
    if (tmp_fd_ < 0) {
      return error::System("Could not open $0: $1", tmp_path_.string(), std::strerror(errno));
    }
    if (mkdirat(tmp_fd_, name_.c_str(), 0755) != 0) {
      return error::System("Could not create $0 in $1: $2", name_, tmp_path_.string(),
                           std::strerror(errno));
    }
    created_ = true;

    // What is opened here has to be the directory that mkdirat created, and not something that
    // the target has put in its place since.
    dir_fd_ = openat(tmp_fd_, name_.c_str(), kDirFlags);
    struct stat sb;
    if (dir_fd_ < 0 || fstat(dir_fd_, &sb) != 0 || sb.st_uid != geteuid()) {
      return error::System("$0 in $1 was replaced", name_, tmp_path_.string());
    }
    // The mode that mkdirat was given is subject to the umask.
    if (fchmod(dir_fd_, 0755) != 0) {
      return error::System("Could not set the mode of $0: $1", name_, std::strerror(errno));
    }
    return Status::OK();
  }

  // Copies a file into the directory, where it keeps its name.
  Status Add(const std::filesystem::path& src) {
    PX_ASSIGN_OR_RETURN(const std::string contents,
                        ReadFileToString(src.string(), std::ios_base::binary));
    const std::string name = src.filename().string();
    constexpr int kFileFlags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    const int fd = openat(dir_fd_, name.c_str(), kFileFlags, 0444);
    if (fd < 0) {
      return error::System("Could not create $0: $1", name, std::strerror(errno));
    }
    DEFER(close(fd));
    files_.push_back(name);

    size_t written = 0;
    while (written < contents.size()) {
      const ssize_t n = write(fd, contents.data() + written, contents.size() - written);
      if (n < 0) {
        return error::System("Could not write $0: $1", name, std::strerror(errno));
      }
      written += n;
    }
    if (fchmod(fd, 0444) != 0) {
      return error::System("Could not set the mode of $0: $1", name, std::strerror(errno));
    }
    return Status::OK();
  }

  // Removes the directory and the files that were added to it.
  void Remove() {
    for (const std::string& file : files_) {
      unlinkat(dir_fd_, file.c_str(), 0);
    }
    if (created_) {
      unlinkat(tmp_fd_, name_.c_str(), AT_REMOVEDIR);
    }
  }

 private:
  const std::filesystem::path tmp_path_;
  const std::string name_;
  int tmp_fd_ = -1;
  int dir_fd_ = -1;
  bool created_ = false;
  std::vector<std::string> files_;
};

}  // namespace

Status LoadJavaTLSAgent(const struct upid_t& upid, const std::filesystem::path& agent_jar,
                        const std::filesystem::path& native_lib) {
  // The memory map is read again after the JVM was asked to load the agent. By then, this process
  // is in the mount namespace of the JVM, where /proc may show other processes.
  const int maps_fd = open(ProcPidPath(upid.pid, "maps").c_str(), O_RDONLY | O_CLOEXEC);
  if (maps_fd < 0) {
    return error::NotFound("Could not open the memory map of pid $0: $1", upid.pid,
                           std::strerror(errno));
  }
  DEFER(close(maps_fd));

  // A pid is given to a new process after its process has exited.
  PX_ASSIGN_OR_RETURN(const int64_t start_time_ticks,
                      system::GetPIDStartTimeTicks(ProcPidPath(upid.pid)));
  if (static_cast<uint64_t>(start_time_ticks) != upid.start_time_ticks) {
    return error::NotFound("pid $0 is another process by now", upid.pid);
  }

  const std::filesystem::path target_dir = JavaTLSAgentArtifactsPath(upid);
  const std::string target_jar = (target_dir / agent_jar.filename()).string();
  const std::string target_lib = (target_dir / native_lib.filename()).string();

  PX_ASSIGN_OR_RETURN(const std::string maps, ReadFromStart(maps_fd));
  if (absl::StrContains(maps, target_lib)) {
    // An earlier run has loaded the agent.
    return Status::OK();
  }
  PX_RETURN_IF_ERROR(CheckLoadable(upid.pid, maps));

  TargetArtifactsDir dir(upid);
  Status s = dir.Create();
  if (s.ok()) {
    s = dir.Add(agent_jar);
  }
  if (s.ok()) {
    s = dir.Add(native_lib);
  }
  if (!s.ok()) {
    dir.Remove();
    return s;
  }

  // jattach gives this process the effective user and group of the target.
  const uid_t euid = geteuid();
  const gid_t egid = getegid();

  // "instrument" is the JVM's built-in agent library that loads a Java agent jar. Its option
  // string is <jar>=<agent args>; the agent takes the path of its native library as argument.
  const std::string agent_arg = absl::Substitute("$0=$1", target_jar, target_lib);
  constexpr int argc = 4;
  const char* argv[argc] = {"load", "instrument", "false", agent_arg.c_str()};
  const int r = jattach(upid.pid, argc, argv);

  // The agent is of use once the JVM has mapped the native library, where the uprobes go. The
  // result of jattach does not tell: the JVM also reports success for an agent that could not
  // load its library.
  const StatusOr<std::string> maps_after = ReadFromStart(maps_fd);
  if (maps_after.ok() && absl::StrContains(maps_after.ValueOrDie(), target_lib)) {
    return Status::OK();
  }

  if (seteuid(euid) != 0 || setegid(egid) != 0) {
    LOG(WARNING) << "Could not switch back to the user of px_jattach: " << std::strerror(errno);
  }
  dir.Remove();
  return error::Internal("The JVM with pid $0 did not load the Java TLS agent (jattach: $1)",
                         upid.pid, r);
}

}  // namespace java
}  // namespace stirling
}  // namespace px
