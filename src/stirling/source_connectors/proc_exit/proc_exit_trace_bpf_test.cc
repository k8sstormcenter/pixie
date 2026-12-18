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

#include "src/stirling/source_connectors/proc_exit/proc_exit_connector.h"

#include <fcntl.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "src/common/exec/subprocess.h"
#include "src/common/metrics/metrics.h"
#include "src/common/system/proc_parser.h"
#include "src/common/testing/testing.h"
#include "src/stirling/core/connector_context.h"
#include "src/stirling/core/data_tables.h"
#include "src/stirling/testing/common.h"

namespace px {
namespace stirling {
namespace proc_exit_tracer {

using ::px::SubProcess;
using ::px::stirling::testing::RecordBatchSizeIs;
using ::px::testing::BazelRunfilePath;
using ::testing::ElementsAre;
using ::testing::Pair;
using ::testing::SizeIs;

class ProcessParentContext : public StandaloneContext {
 public:
  using StandaloneContext::StandaloneContext;

  void AddProcessParent(const md::UPID& upid, const md::UPID& parent_upid) override {
    parents_[upid] = parent_upid;
  }

  void AddProcessCgroup(const md::UPID& upid, uint64_t cgroup_id,
                        const std::string& cgroup_path) override {
    cgroups_[upid] = cgroup_id;
    cgroup_paths_[upid] = cgroup_path;
  }

  const absl::flat_hash_map<md::UPID, md::UPID>& parents() const { return parents_; }
  const absl::flat_hash_map<md::UPID, uint64_t>& cgroups() const { return cgroups_; }
  const absl::flat_hash_map<md::UPID, std::string>& cgroup_paths() const { return cgroup_paths_; }

 private:
  absl::flat_hash_map<md::UPID, md::UPID> parents_;
  absl::flat_hash_map<md::UPID, uint64_t> cgroups_;
  absl::flat_hash_map<md::UPID, std::string> cgroup_paths_;
};

// Tests that ProcExitConnector::TransferData() does not throw any failures.
TEST(ProcExitConnectorTest, TransferData) {
  auto connector = ProcExitConnector::Create("test_proc_exit_connector");
  ASSERT_TRUE(connector != nullptr);
  EXPECT_OK(connector->Init());
  StandaloneContext context({md::UPID{0, 1, 1}});

  DataTables data_tables{ProcExitConnector::kTables};
  DataTable* data_table = data_tables.tables().front();

  connector->set_data_tables(data_tables.tables());

  const std::filesystem::path sleep_path =
      BazelRunfilePath("src/stirling/source_connectors/proc_exit/testing/sleep");
  SubProcess proc;
  ASSERT_OK(proc.Start({sleep_path.string()}));
  ASSERT_TRUE(proc.IsRunning());
  proc.Kill();
  int retval = proc.Wait();
  EXPECT_EQ(retval, 9) << "Exit should not be 0 when killed";
  connector->TransferData(&context);

  types::ColumnWrapperRecordBatch result = testing::ExtractRecordsMatchingPID(
      data_table, kProcExitEventsTable.ColIndex("upid"), proc.child_pid());
  ASSERT_THAT(result, RecordBatchSizeIs(1));
  EXPECT_EQ(result[proc_exit_tracer::kSignalIdx]->Get<types::Int64Value>(0), 9);
  // Process abnormally terminated will not have a meaningful exit code.
  // So here 0 means it's not set, instead of that it succeeded.
  EXPECT_EQ(result[proc_exit_tracer::kExitCodeIdx]->Get<types::Int64Value>(0), 0);
  EXPECT_EQ(result[proc_exit_tracer::kCommIdx]->Get<types::StringValue>(0), "sleep");

  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());
  const double initial_exit_loss = proc_connector->ProcExitEventLossCount();
  proc_connector->AcceptProcExitEventLoss(7);
  EXPECT_DOUBLE_EQ(initial_exit_loss + 7.0, proc_connector->ProcExitEventLossCount());

  const double initial_cgroup_loss = proc_connector->CgroupEventLossCount();
  proc_connector->AcceptCgroupEventLoss(5);
  EXPECT_DOUBLE_EQ(initial_cgroup_loss + 5.0, proc_connector->CgroupEventLossCount());

  proc_exit_event_t unterminated_event{};
  struct timespec ts {};
  ASSERT_EQ(clock_gettime(CLOCK_MONOTONIC, &ts), 0);
  unterminated_event.timestamp_ns =
      static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
  unterminated_event.upid.pid = 999999;
  unterminated_event.upid.start_time_ticks = 12345;
  unterminated_event.exit_code = 9;
  std::memset(unterminated_event.comm, 'Z', sizeof(unterminated_event.comm));
  proc_connector->AcceptProcExitEvent(unterminated_event);
  std::this_thread::sleep_for(ProcExitConnector::kSamplingPeriod + std::chrono::milliseconds{10});
  connector->TransferData(&context);

  types::ColumnWrapperRecordBatch synthetic_result = testing::ExtractRecordsMatchingPID(
      data_table, kProcExitEventsTable.ColIndex("upid"), unterminated_event.upid.pid);
  ASSERT_THAT(synthetic_result, RecordBatchSizeIs(1));
  EXPECT_EQ(synthetic_result[proc_exit_tracer::kCommIdx]->Get<types::StringValue>(0),
            std::string(sizeof(unterminated_event.comm), 'Z'));
}

TEST(ProcExitConnectorTest, ReportsParentOfNewProcess) {
  auto connector = ProcExitConnector::Create("test_proc_exit_connector");
  ASSERT_TRUE(connector != nullptr);
  EXPECT_OK(connector->Init());
  ProcessParentContext context({md::UPID{0, 1, 1}});

  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  const std::filesystem::path sleep_path =
      BazelRunfilePath("src/stirling/source_connectors/proc_exit/testing/sleep");
  SubProcess proc;
  ASSERT_OK(proc.Start({sleep_path.string()}));
  system::ProcParser proc_parser;
  ASSERT_OK_AND_ASSIGN(int64_t start_time, proc_parser.GetPIDStartTimeTicks(proc.child_pid()));
  ASSERT_OK_AND_ASSIGN(int64_t parent_start_time, proc_parser.GetPIDStartTimeTicks(getpid()));
  proc.Kill();
  proc.Wait();
  connector->TransferData(&context);

  const md::UPID upid(0, proc.child_pid(), start_time);
  ASSERT_TRUE(context.parents().contains(upid));
  EXPECT_EQ(context.parents().at(upid), md::UPID(0, getpid(), parent_start_time));
}

TEST(ProcExitConnectorTest, ReportsCgroupOfExitedProcess) {
  auto connector = ProcExitConnector::Create("test_proc_exit_connector");
  ASSERT_TRUE(connector != nullptr);
  EXPECT_OK(connector->Init());
  ProcessParentContext context({md::UPID{0, 1, 1}});

  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  std::string cgroup;
  std::ifstream ifs("/proc/self/cgroup");
  for (std::string line; std::getline(ifs, line);) {
    if (absl::StartsWith(line, "0::")) {
      cgroup = line.substr(3);
    }
  }
  struct stat st;
  ASSERT_EQ(0, stat(("/sys/fs/cgroup" + cgroup).c_str(), &st));

  SubProcess proc;
  ASSERT_OK(proc.Start([] { return 0; }, {}));
  proc.Wait();
  connector->TransferData(&context);

  std::vector<uint64_t> cgroups;
  for (const auto& [upid, cgroup_id] : context.cgroups()) {
    if (upid.pid() == static_cast<uint32_t>(proc.child_pid())) {
      cgroups.push_back(cgroup_id);
    }
  }
  EXPECT_THAT(cgroups, ElementsAre(st.st_ino));
}

TEST(ProcExitConnectorTest, ReportsParentsOfProcessesCreatedBeforeTheFirstTransfer) {
  constexpr int kProcesses = 8000;

  cpu_set_t cpus;
  CPU_ZERO(&cpus);
  CPU_SET(sched_getcpu(), &cpus);
  ASSERT_EQ(0, sched_setaffinity(0, sizeof(cpus), &cpus));

  auto connector = ProcExitConnector::Create("test_proc_exit_connector");
  ASSERT_TRUE(connector != nullptr);
  EXPECT_OK(connector->Init());
  ProcessParentContext context({md::UPID{0, 1, 1}});

  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  absl::flat_hash_set<uint32_t> pids;
  for (int i = 0; i < kProcesses; ++i) {
    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
      _exit(0);
    }
    ASSERT_EQ(pid, waitpid(pid, nullptr, 0));
    pids.insert(pid);
  }
  connector->TransferData(&context);

  int reported = 0;
  for (const auto& [upid, parent_upid] : context.parents()) {
    if (pids.contains(upid.pid()) && parent_upid.pid() == static_cast<uint32_t>(getpid())) {
      ++reported;
    }
  }
  EXPECT_EQ(reported, kProcesses);
}

TEST(ProcExitConnectorTest, ReportsPathOfCgroupCreatedWhileTracing) {
  auto connector = ProcExitConnector::Create("test_proc_exit_connector");
  ASSERT_TRUE(connector != nullptr);
  EXPECT_OK(connector->Init());
  ProcessParentContext context({md::UPID{0, 1, 1}});

  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  const std::string name = absl::Substitute("proc_exit_test_$0", getpid());
  const std::string dir = "/sys/fs/cgroup/" + name;
  ASSERT_EQ(0, mkdir(dir.c_str(), 0755));
  struct stat st;
  ASSERT_EQ(0, stat(dir.c_str(), &st));

  SubProcess proc;
  ASSERT_OK(proc.Start(
      [&dir] {
        std::ofstream(dir + "/cgroup.procs") << getpid();
        return 0;
      },
      {}));
  proc.Wait();
  ASSERT_EQ(0, rmdir(dir.c_str()));
  connector->TransferData(&context);

  std::vector<std::pair<uint64_t, std::string>> cgroups;
  for (const auto& [upid, cgroup_path] : context.cgroup_paths()) {
    if (upid.pid() == static_cast<uint32_t>(proc.child_pid())) {
      cgroups.emplace_back(context.cgroups().at(upid), cgroup_path);
    }
  }
  EXPECT_THAT(cgroups, ElementsAre(Pair(st.st_ino, "/" + name)));
}

TEST(ProcExitConnectorTest, ReportsParentOfShortLivedProcess) {
  auto connector = ProcExitConnector::Create("test_proc_exit_connector");
  ASSERT_TRUE(connector != nullptr);
  EXPECT_OK(connector->Init());
  ProcessParentContext context({md::UPID{0, 1, 1}});

  DataTables data_tables{ProcExitConnector::kTables};
  connector->set_data_tables(data_tables.tables());

  system::ProcParser proc_parser;
  ASSERT_OK_AND_ASSIGN(int64_t parent_start_time, proc_parser.GetPIDStartTimeTicks(getpid()));
  SubProcess proc;
  ASSERT_OK(proc.Start([] { return 0; }, {}));
  proc.Wait();
  connector->TransferData(&context);

  std::vector<md::UPID> parents;
  for (const auto& [upid, parent_upid] : context.parents()) {
    if (upid.pid() == static_cast<uint32_t>(proc.child_pid())) {
      parents.push_back(parent_upid);
    }
  }
  EXPECT_THAT(parents, ElementsAre(md::UPID(0, getpid(), parent_start_time)));
}

TEST(ProcExitConnectorTest, CountsLostForkEvents) {
  auto connector = ProcExitConnector::Create("test_proc_exit_connector");
  static_cast<ProcExitConnector*>(connector.get())->AcceptProcForkEventLoss(3);

  double lost = 0;
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name == "proc_fork_events_lost") {
      lost = family.metric[0].counter.value;
    }
  }
  EXPECT_EQ(lost, 3);
}

namespace {

struct FastExitBinarySpec {
  std::string path;
  bool use_sh_exit_cmd = false;
};

FastExitBinarySpec FindFastExitBinary() {
  if (access("/bin/true", X_OK) == 0) {
    return {"/bin/true", false};
  }
  if (access("/usr/bin/true", X_OK) == 0) {
    return {"/usr/bin/true", false};
  }
  return {"/bin/sh", true};
}

uint64_t CurrentCgroupInode() {
  std::string rel_cgroup;
  std::ifstream ifs("/proc/self/cgroup");
  for (std::string line; std::getline(ifs, line);) {
    if (absl::StartsWith(line, "0::")) {
      rel_cgroup = line.substr(3);
    }
  }
  struct stat st = {};
  if (stat(("/sys/fs/cgroup" + rel_cgroup).c_str(), &st) == 0) {
    return st.st_ino;
  }
  if (stat("/sys/fs/cgroup", &st) == 0) {
    return st.st_ino;
  }
  return 0;
}

class ScopedTestCgroup {
 public:
  explicit ScopedTestCgroup(const std::string& suffix) {
    name_ = absl::Substitute("px_storm_$0_$1", suffix, getpid());
    dir_ = "/sys/fs/cgroup/" + name_;
    if (mkdir(dir_.c_str(), 0755) == 0) {
      struct stat st = {};
      if (stat(dir_.c_str(), &st) == 0 && access((dir_ + "/cgroup.procs").c_str(), W_OK) == 0) {
        created_ = true;
        cgroup_id_ = st.st_ino;
        return;
      }
      rmdir(dir_.c_str());
    }
    cgroup_id_ = CurrentCgroupInode();
  }

  ~ScopedTestCgroup() { Remove(); }

  void Remove() {
    if (created_) {
      rmdir(dir_.c_str());
      created_ = false;
    }
  }

  bool created() const { return created_; }
  uint64_t cgroup_id() const { return cgroup_id_; }
  const std::string& dir() const { return dir_; }
  std::string cgroup_rel_path() const { return "/" + name_; }

 private:
  std::string name_;
  std::string dir_;
  bool created_ = false;
  uint64_t cgroup_id_ = 0;
};

bool MoveCurrentPidIntoCgroup(const std::string& cgroup_dir) {
  const std::string procs_path = cgroup_dir + "/cgroup.procs";
  int fd = open(procs_path.c_str(), O_WRONLY);
  if (fd < 0) {
    return false;
  }
  char buf[32];
  int len = std::snprintf(buf, sizeof(buf), "%d\n", static_cast<int>(getpid()));
  ssize_t written = write(fd, buf, static_cast<size_t>(len));
  close(fd);
  return written == len;
}

// Spawns a worker process that optionally enters `cgroup_dir`, then executes `count` short-lived
// child processes round-robin across `exec_paths` and streams their PIDs back over a pipe.
struct SpawnedBurstHandle {
  pid_t worker_pid = -1;
  int read_fd = -1;
};

SpawnedBurstHandle StartBurstWorker(const std::string& cgroup_dir, bool enter_cgroup,
                                    const std::vector<std::string>& exec_paths, bool use_sh_exit,
                                    int count, int inter_proc_sleep_us) {
  int pipefd[2] = {-1, -1};
  if (pipe(pipefd) != 0) {
    return {};
  }

  pid_t worker = fork();
  if (worker < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return {};
  }

  if (worker == 0) {
    close(pipefd[0]);
    if (enter_cgroup && !MoveCurrentPidIntoCgroup(cgroup_dir)) {
      close(pipefd[1]);
      _exit(2);
    }

    char arg0[] = "px_storm_bin";
    char arg1[] = "-c";
    char arg2[] = "exit 0";
    char* argv_true[] = {arg0, nullptr};
    char* argv_sh[] = {arg0, arg1, arg2, nullptr};

    for (int i = 0; i < count; ++i) {
      const std::string& bin = exec_paths[static_cast<size_t>(i) % exec_paths.size()];
      pid_t child = fork();
      if (child < 0) {
        close(pipefd[1]);
        _exit(3);
      }
      if (child == 0) {
        close(pipefd[1]);
        execv(bin.c_str(), use_sh_exit ? argv_sh : argv_true);
        _exit(127);
      }
      int status = 0;
      if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        close(pipefd[1]);
        _exit(4);
      }
      uint32_t cpid = static_cast<uint32_t>(child);
      if (write(pipefd[1], &cpid, sizeof(cpid)) != static_cast<ssize_t>(sizeof(cpid))) {
        close(pipefd[1]);
        _exit(5);
      }
      if (inter_proc_sleep_us > 0) {
        usleep(static_cast<useconds_t>(inter_proc_sleep_us));
      }
    }

    close(pipefd[1]);
    _exit(0);
  }

  close(pipefd[1]);
  return {worker, pipefd[0]};
}

StatusOr<absl::flat_hash_set<uint32_t>> CollectBurstWorkerPIDs(SpawnedBurstHandle handle) {
  absl::flat_hash_set<uint32_t> pids;
  uint32_t pid = 0;
  while (true) {
    ssize_t n = read(handle.read_fd, &pid, sizeof(pid));
    if (n == 0) {
      break;
    }
    if (n != static_cast<ssize_t>(sizeof(pid))) {
      close(handle.read_fd);
      waitpid(handle.worker_pid, nullptr, 0);
      return error::Internal("Short read from burst worker pipe");
    }
    pids.insert(pid);
  }
  close(handle.read_fd);

  int wstatus = 0;
  if (waitpid(handle.worker_pid, &wstatus, 0) != handle.worker_pid || !WIFEXITED(wstatus) ||
      WEXITSTATUS(wstatus) != 0) {
    return error::Internal(
        absl::Substitute("Burst worker failed: wstatus=$0 exit=$1", wstatus, WEXITSTATUS(wstatus)));
  }
  return pids;
}

absl::flat_hash_set<uint32_t> ConsumeCapturedExitPIDs(DataTable* data_table) {
  absl::flat_hash_set<uint32_t> captured_pids;
  const int upid_col = kProcExitEventsTable.ColIndex("upid");
  for (auto& tagged_batch : data_table->ConsumeRecords()) {
    const auto& upid_col_wrapper = tagged_batch.records[upid_col];
    for (size_t row = 0; row < upid_col_wrapper->Size(); ++row) {
      md::UPID upid(upid_col_wrapper->Get<types::UInt128Value>(row).val);
      captured_pids.insert(upid.pid());
    }
  }
  return captured_pids;
}

absl::flat_hash_map<std::string, double> CollectCgroupMetricFamily(const std::string& family_name) {
  absl::flat_hash_map<std::string, double> values;
  for (const auto& family : GetMetricsRegistry().Collect()) {
    if (family.name != family_name) {
      continue;
    }
    for (const auto& metric : family.metric) {
      for (const auto& label : metric.label) {
        if (label.name == "cgroup") {
          values[label.value] = metric.counter.value;
        }
      }
    }
  }
  return values;
}

}  // namespace

TEST(ProcExitConnectorTest, MultiBinaryBurstDoesNotTripTwoFactorBreaker) {
  gflags::FlagSaver flag_saver;
  TestOnlyResetMetricsRegistry();

  FLAGS_stirling_proc_storm_breaker_enabled = true;
  FLAGS_stirling_proc_storm_two_factor_per_min = 10;
  FLAGS_stirling_proc_storm_hard_cap_per_min = 1000;
  FLAGS_stirling_proc_storm_sample_modulo = 8;

  auto connector = ProcExitConnector::Create("test_proc_storm_multibin");
  ASSERT_NE(nullptr, connector);
  ASSERT_OK(connector->Init());
  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());

  ProcessParentContext context({md::UPID{0, 1, 1}});
  DataTables data_tables{ProcExitConnector::kTables};
  DataTable* data_table = data_tables.tables().front();
  connector->set_data_tables(data_tables.tables());

  const FastExitBinarySpec fast_bin = FindFastExitBinary();
  const std::filesystem::path symlink_dir =
      absl::Substitute("/tmp/px_storm_mb_$0", static_cast<int>(getpid()));
  std::error_code ec;
  std::filesystem::remove_all(symlink_dir, ec);
  ASSERT_TRUE(std::filesystem::create_directories(symlink_dir, ec)) << ec.message();

  std::vector<std::string> bins;
  for (int i = 1; i <= 5; ++i) {
    const std::filesystem::path link_path = symlink_dir / absl::Substitute("bin$0", i);
    ASSERT_EQ(0, symlink(fast_bin.path.c_str(), link_path.c_str()));
    bins.push_back(link_path.string());
  }

  ScopedTestCgroup test_cgroup("multibin");
  constexpr int kNumProcs = 25;
  absl::flat_hash_set<uint32_t> spawned_pids;
  if (test_cgroup.created()) {
    auto handle = StartBurstWorker(test_cgroup.dir(), /*enter_cgroup=*/true, bins,
                                   fast_bin.use_sh_exit_cmd, kNumProcs, /*inter_proc_sleep_us=*/0);
    ASSERT_GT(handle.worker_pid, 0);
    ASSERT_OK_AND_ASSIGN(spawned_pids, CollectBurstWorkerPIDs(handle));
  } else {
    char arg0[] = "px_storm_bin";
    char arg1[] = "-c";
    char arg2[] = "exit 0";
    char* argv_true[] = {arg0, nullptr};
    char* argv_sh[] = {arg0, arg1, arg2, nullptr};
    for (int i = 0; i < kNumProcs; ++i) {
      const std::string& bin = bins[static_cast<size_t>(i) % bins.size()];
      pid_t child = fork();
      ASSERT_GE(child, 0);
      if (child == 0) {
        execv(bin.c_str(), fast_bin.use_sh_exit_cmd ? argv_sh : argv_true);
        _exit(127);
      }
      int status = 0;
      ASSERT_EQ(child, waitpid(child, &status, 0));
      ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
      spawned_pids.insert(static_cast<uint32_t>(child));
    }
  }
  test_cgroup.Remove();
  std::filesystem::remove_all(symlink_dir, ec);

  ASSERT_EQ(static_cast<size_t>(kNumProcs), spawned_pids.size());

  connector->TransferData(&context);

  // 25 fork+execs = 50 fork_exec events (>= two_factor 10, < hard_cap 1000) across 5 distinct
  // binaries (> 4) must pass 100% unthrottled.
  EXPECT_EQ(0U, proc_connector->ThrottledExitCountForCgroup(test_cgroup.cgroup_id()));
  EXPECT_EQ(0U, proc_connector->ThrottledForkCountForCgroup(test_cgroup.cgroup_id()));

  const absl::flat_hash_set<uint32_t> captured_pids = ConsumeCapturedExitPIDs(data_table);
  int captured_count = 0;
  for (uint32_t pid : spawned_pids) {
    if (captured_pids.contains(pid)) {
      ++captured_count;
    }
  }
  EXPECT_EQ(kNumProcs, captured_count);

  const auto throttled_exit_metrics = CollectCgroupMetricFamily("proc_exit_cgroup_throttled");
  const auto throttled_fork_metrics = CollectCgroupMetricFamily("proc_fork_cgroup_throttled");
  EXPECT_TRUE(throttled_exit_metrics.empty());
  EXPECT_TRUE(throttled_fork_metrics.empty());
}

TEST(ProcExitConnectorTest, SingleBinaryStormSamplesAndIsolatesNeighbourCgroup) {
  gflags::FlagSaver flag_saver;
  TestOnlyResetMetricsRegistry();

  FLAGS_stirling_proc_storm_breaker_enabled = true;
  FLAGS_stirling_proc_storm_two_factor_per_min = 16;
  FLAGS_stirling_proc_storm_hard_cap_per_min = 1000;
  FLAGS_stirling_proc_storm_sample_modulo = 4;

  auto connector = ProcExitConnector::Create("test_proc_storm_isolation");
  ASSERT_NE(nullptr, connector);
  ASSERT_OK(connector->Init());
  auto* proc_connector = static_cast<ProcExitConnector*>(connector.get());

  ProcessParentContext context({md::UPID{0, 1, 1}});
  DataTables data_tables{ProcExitConnector::kTables};
  DataTable* data_table = data_tables.tables().front();
  connector->set_data_tables(data_tables.tables());

  const FastExitBinarySpec fast_bin = FindFastExitBinary();
  const std::vector<std::string> single_bin = {fast_bin.path};

  ScopedTestCgroup cgroup_a("test_a");
  ScopedTestCgroup cgroup_b("test_b");
  const bool isolated_cgroups =
      cgroup_a.created() && cgroup_b.created() && (cgroup_a.cgroup_id() != cgroup_b.cgroup_id());

  constexpr int kStormProcsA = 60;
  constexpr int kBenignProcsB = 5;

  auto handle_a = StartBurstWorker(cgroup_a.dir(), cgroup_a.created(), single_bin,
                                   fast_bin.use_sh_exit_cmd, kStormProcsA,
                                   /*inter_proc_sleep_us=*/0);
  ASSERT_GT(handle_a.worker_pid, 0);

  SpawnedBurstHandle handle_b{};
  if (isolated_cgroups) {
    handle_b = StartBurstWorker(cgroup_b.dir(), /*enter_cgroup=*/true, single_bin,
                                fast_bin.use_sh_exit_cmd, kBenignProcsB,
                                /*inter_proc_sleep_us=*/1000);
    ASSERT_GT(handle_b.worker_pid, 0);
  }

  ASSERT_OK_AND_ASSIGN(absl::flat_hash_set<uint32_t> pids_a, CollectBurstWorkerPIDs(handle_a));
  ASSERT_EQ(static_cast<size_t>(kStormProcsA), pids_a.size());

  absl::flat_hash_set<uint32_t> pids_b;
  if (isolated_cgroups) {
    ASSERT_OK_AND_ASSIGN(pids_b, CollectBurstWorkerPIDs(handle_b));
    ASSERT_EQ(static_cast<size_t>(kBenignProcsB), pids_b.size());
  }

  cgroup_a.Remove();
  cgroup_b.Remove();

  connector->TransferData(&context);

  const absl::flat_hash_set<uint32_t> captured_pids = ConsumeCapturedExitPIDs(data_table);

  int captured_a = 0;
  for (uint32_t pid : pids_a) {
    if (captured_pids.contains(pid)) {
      ++captured_a;
    }
  }

  // Cgroup A must trip in-BPF, emit a non-zero 1-in-4 sampled stream (0 < captured_a < 60),
  // and record throttled exit + fork counts in Prometheus.
  EXPECT_GT(captured_a, 0);
  EXPECT_LT(captured_a, kStormProcsA);
  EXPECT_GT(proc_connector->ThrottledExitCountForCgroup(cgroup_a.cgroup_id()), 0U);
  EXPECT_GT(proc_connector->ThrottledForkCountForCgroup(cgroup_a.cgroup_id()), 0U);

  const std::string label_a = proc_connector->CgroupLabel(cgroup_a.cgroup_id());
  if (cgroup_a.created()) {
    EXPECT_EQ(cgroup_a.cgroup_rel_path(), label_a);
  }
  const auto exit_metrics = CollectCgroupMetricFamily("proc_exit_cgroup_throttled");
  ASSERT_TRUE(exit_metrics.contains(label_a));
  EXPECT_DOUBLE_EQ(
      static_cast<double>(proc_connector->ThrottledExitCountForCgroup(cgroup_a.cgroup_id())),
      exit_metrics.at(label_a));

  const auto fork_metrics = CollectCgroupMetricFamily("proc_fork_cgroup_throttled");
  ASSERT_TRUE(fork_metrics.contains(label_a));
  EXPECT_DOUBLE_EQ(
      static_cast<double>(proc_connector->ThrottledForkCountForCgroup(cgroup_a.cgroup_id())),
      fork_metrics.at(label_a));

  if (isolated_cgroups) {
    int captured_b = 0;
    int parent_links_b = 0;
    for (const auto& [upid, _] : context.parents()) {
      if (pids_b.contains(upid.pid())) {
        ++parent_links_b;
      }
    }
    for (uint32_t pid : pids_b) {
      if (captured_pids.contains(pid)) {
        ++captured_b;
      }
    }
    EXPECT_EQ(kBenignProcsB, captured_b);
    EXPECT_EQ(kBenignProcsB, parent_links_b);
    EXPECT_EQ(0U, proc_connector->ThrottledExitCountForCgroup(cgroup_b.cgroup_id()));
    EXPECT_EQ(0U, proc_connector->ThrottledForkCountForCgroup(cgroup_b.cgroup_id()));
    EXPECT_FALSE(exit_metrics.contains(proc_connector->CgroupLabel(cgroup_b.cgroup_id())));
    EXPECT_FALSE(fork_metrics.contains(proc_connector->CgroupLabel(cgroup_b.cgroup_id())));
  } else {
    LOG(WARNING) << "Skipping neighbour cgroup assertion because /sys/fs/cgroup is not writable";
  }
}

}  // namespace proc_exit_tracer
}  // namespace stirling
}  // namespace px
