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

#include "src/stirling/source_connectors/process_stats/process_stats_connector.h"

#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/strings/substitute.h>

#include "src/common/base/file.h"
#include "src/common/system/proc_pid_path.h"
#include "src/common/system/system.h"
#include "src/common/testing/testing.h"
#include "src/stirling/core/connector_context.h"
#include "src/stirling/core/data_tables.h"
#include "src/stirling/testing/common.h"

namespace px {
namespace stirling {

namespace {

using ::px::stirling::testing::RecordBatchSizeIs;

constexpr uint32_t kTestASID = 7;

class RecordingParentContext : public StandaloneContext {
 public:
  explicit RecordingParentContext(const std::filesystem::path& proc_path)
      : StandaloneContext({}, proc_path) {}

  uint32_t GetASID() const override { return kTestASID; }

  void AddProcessParent(const md::UPID& upid, const md::UPID& parent_upid) override {
    parents_[upid] = parent_upid;
  }

  const absl::flat_hash_map<md::UPID, md::UPID>& parents() const { return parents_; }

 private:
  absl::flat_hash_map<md::UPID, md::UPID> parents_;
};

std::string MakeProcStatLine(int32_t pid, std::string_view comm, char state, int32_t ppid,
                             int64_t start_ticks) {
  // Fields 1..4: pid, (comm), state, ppid; fields 5..21: 17 zeros; field 22: starttime;
  // fields 23..52: 30 zeros (52 fields total, matching Linux 3.5+ /proc/<pid>/stat).
  std::string line = absl::Substitute("$0 ($1) $2 $3", pid, comm, std::string(1, state), ppid);
  for (int i = 5; i <= 21; ++i) {
    line += " 0";
  }
  line += absl::Substitute(" $0", start_ticks);
  for (int i = 23; i <= 52; ++i) {
    line += " 0";
  }
  line += "\n";
  return line;
}

std::string MakeNullTerminatedCmdline(std::initializer_list<std::string_view> argv) {
  std::string out;
  for (std::string_view arg : argv) {
    out.append(arg.data(), arg.size());
    out.push_back('\0');
  }
  return out;
}

void WriteFakeProcEntry(const std::filesystem::path& proc_root, int32_t pid, std::string_view comm,
                        char state, int32_t ppid, int64_t start_ticks, std::string_view cmdline_raw,
                        std::string_view exe_target = "") {
  const std::filesystem::path pid_dir = proc_root / std::to_string(pid);
  ASSERT_TRUE(std::filesystem::create_directories(pid_dir));
  ASSERT_OK(WriteFileFromString((pid_dir / "stat").string(),
                                MakeProcStatLine(pid, comm, state, ppid, start_ticks)));
  if (!cmdline_raw.empty()) {
    ASSERT_OK(WriteFileFromString((pid_dir / "cmdline").string(), cmdline_raw,
                                  std::ios::out | std::ios::binary));
  }
  if (!exe_target.empty()) {
    std::filesystem::create_symlink(exe_target, pid_dir / "exe");
  }
}

}  // namespace

TEST(ProcessStatsConnectorTest, EmitsRunningProcessesOnceAtStartWithParentLineage) {
  px::testing::TempDir temp_dir;
  const std::filesystem::path& proc_root = temp_dir.path();

  // Non-numeric /proc entries should be ignored.
  ASSERT_OK(WriteFileFromString((proc_root / "stat").string(), "cpu  1 0 1 100 0 0 0 0 0 0\n"));

  const std::string init_cmd = MakeNullTerminatedCmdline({"/sbin/init", "--system"});
  const std::string shim_cmd =
      MakeNullTerminatedCmdline({"/usr/bin/containerd-shim-runc-v2", "-id", "abc"});
  const std::string worker_cmd = MakeNullTerminatedCmdline({"php-fpm: pool www"});
  const std::string orphan_cmd = MakeNullTerminatedCmdline({"sleep", "3600"});

  WriteFakeProcEntry(proc_root, 1, "systemd", 'S', 0, 12, init_cmd, "/lib/systemd/systemd");
  WriteFakeProcEntry(proc_root, 100, "containerd-shim", 'S', 1, 450, shim_cmd,
                     "/usr/bin/containerd-shim-runc-v2");
  // Include spaces and nested parentheses inside (comm) to exercise /proc/<pid>/stat parsing.
  WriteFakeProcEntry(proc_root, 250, "my (worker)  1", 'R', 100, 980, worker_cmd,
                     "/usr/sbin/php-fpm8.2");
  // Orphaned/reparented process whose recorded ppid no longer exists in /proc.
  WriteFakeProcEntry(proc_root, 300, "orphan-proc", 'S', 9999, 1200, orphan_cmd);
  // Process whose recorded ppid (360) was recycled to a younger process (start_ticks 1400 > 1250).
  WriteFakeProcEntry(proc_root, 350, "recycled-child", 'S', 360, 1250, orphan_cmd);
  WriteFakeProcEntry(proc_root, 360, "younger-reuse", 'S', 1, 1400, orphan_cmd);
  // Zombie process already exited before PEM start: must not be reported as running.
  WriteFakeProcEntry(proc_root, 400, "defunct-child", 'Z', 100, 1300, "");

  PX_SET_FOR_SCOPE(FLAGS_proc_path, proc_root.string());

  auto connector = ProcessStatsConnector::Create("test_process_stats");
  ASSERT_NE(nullptr, connector);
  ASSERT_OK(connector->Init());

  DataTables data_tables{ProcessStatsConnector::kTables};
  connector->set_data_tables(data_tables.tables());
  DataTable* init_table = data_tables.tables()[ProcessStatsConnector::kProcInitialTableNum];
  ASSERT_NE(nullptr, init_table);

  RecordingParentContext ctx(proc_root);
  connector->TransferData(&ctx);

  std::vector<TaggedRecordBatch> tablets = init_table->ConsumeRecords();
  ASSERT_EQ(1U, tablets.size());
  const types::ColumnWrapperRecordBatch& records = tablets[0].records;
  ASSERT_THAT(records, RecordBatchSizeIs(6));

  const int64_t tick_ns = system::Config::GetInstance().KernelTickTimeNS();

  constexpr int kUPIDIdx = kProcessInitialTable.ColIndex("upid");
  constexpr int kParentUPIDIdx = kProcessInitialTable.ColIndex("parent_upid");
  constexpr int kPIDIdx = kProcessInitialTable.ColIndex("pid");
  constexpr int kPPIDIdx = kProcessInitialTable.ColIndex("ppid");
  constexpr int kPIDStartNSIdx = kProcessInitialTable.ColIndex("pid_start_ns");
  constexpr int kPPIDStartNSIdx = kProcessInitialTable.ColIndex("ppid_start_ns");
  constexpr int kCommIdx = kProcessInitialTable.ColIndex("comm");
  constexpr int kPCommIdx = kProcessInitialTable.ColIndex("pcomm");
  constexpr int kExeIdx = kProcessInitialTable.ColIndex("exe");
  constexpr int kCmdlineIdx = kProcessInitialTable.ColIndex("cmdline");

  // Row 0: PID 1 (ppid = 0 -> zero parent_upid).
  const md::UPID upid_1(kTestASID, 1, 12);
  EXPECT_EQ(upid_1.value(), records[kUPIDIdx]->Get<types::UInt128Value>(0).val);
  EXPECT_EQ(md::UPID().value(), records[kParentUPIDIdx]->Get<types::UInt128Value>(0).val);
  EXPECT_EQ(1, records[kPIDIdx]->Get<types::Int64Value>(0).val);
  EXPECT_EQ(0, records[kPPIDIdx]->Get<types::Int64Value>(0).val);
  EXPECT_EQ(12 * tick_ns, records[kPIDStartNSIdx]->Get<types::Int64Value>(0).val);
  EXPECT_EQ(0, records[kPPIDStartNSIdx]->Get<types::Int64Value>(0).val);
  EXPECT_EQ("systemd", records[kCommIdx]->Get<types::StringValue>(0));
  EXPECT_EQ("", records[kPCommIdx]->Get<types::StringValue>(0));
  EXPECT_EQ("/lib/systemd/systemd", records[kExeIdx]->Get<types::StringValue>(0));
  EXPECT_EQ("/sbin/init --system", records[kCmdlineIdx]->Get<types::StringValue>(0));

  // Row 1: PID 100 (parent PID 1).
  const md::UPID upid_100(kTestASID, 100, 450);
  EXPECT_EQ(upid_100.value(), records[kUPIDIdx]->Get<types::UInt128Value>(1).val);
  EXPECT_EQ(upid_1.value(), records[kParentUPIDIdx]->Get<types::UInt128Value>(1).val);
  EXPECT_EQ(100, records[kPIDIdx]->Get<types::Int64Value>(1).val);
  EXPECT_EQ(1, records[kPPIDIdx]->Get<types::Int64Value>(1).val);
  EXPECT_EQ(450 * tick_ns, records[kPIDStartNSIdx]->Get<types::Int64Value>(1).val);
  EXPECT_EQ(12 * tick_ns, records[kPPIDStartNSIdx]->Get<types::Int64Value>(1).val);
  EXPECT_EQ("containerd-shim", records[kCommIdx]->Get<types::StringValue>(1));
  EXPECT_EQ("systemd", records[kPCommIdx]->Get<types::StringValue>(1));
  EXPECT_EQ("/usr/bin/containerd-shim-runc-v2", records[kExeIdx]->Get<types::StringValue>(1));
  EXPECT_EQ("/usr/bin/containerd-shim-runc-v2 -id abc",
            records[kCmdlineIdx]->Get<types::StringValue>(1));

  // Row 2: PID 250 (comm with nested parens and multiple spaces, parent PID 100).
  const md::UPID upid_250(kTestASID, 250, 980);
  EXPECT_EQ(upid_250.value(), records[kUPIDIdx]->Get<types::UInt128Value>(2).val);
  EXPECT_EQ(upid_100.value(), records[kParentUPIDIdx]->Get<types::UInt128Value>(2).val);
  EXPECT_EQ(250, records[kPIDIdx]->Get<types::Int64Value>(2).val);
  EXPECT_EQ(100, records[kPPIDIdx]->Get<types::Int64Value>(2).val);
  EXPECT_EQ(980 * tick_ns, records[kPIDStartNSIdx]->Get<types::Int64Value>(2).val);
  EXPECT_EQ(450 * tick_ns, records[kPPIDStartNSIdx]->Get<types::Int64Value>(2).val);
  EXPECT_EQ("my (worker)  1", records[kCommIdx]->Get<types::StringValue>(2));
  EXPECT_EQ("containerd-shim", records[kPCommIdx]->Get<types::StringValue>(2));
  EXPECT_EQ("/usr/sbin/php-fpm8.2", records[kExeIdx]->Get<types::StringValue>(2));
  EXPECT_EQ("php-fpm: pool www", records[kCmdlineIdx]->Get<types::StringValue>(2));

  // Row 3: PID 300 (vanished parent 9999 -> ppid preserved, parent_upid zero).
  const md::UPID upid_300(kTestASID, 300, 1200);
  EXPECT_EQ(upid_300.value(), records[kUPIDIdx]->Get<types::UInt128Value>(3).val);
  EXPECT_EQ(md::UPID().value(), records[kParentUPIDIdx]->Get<types::UInt128Value>(3).val);
  EXPECT_EQ(300, records[kPIDIdx]->Get<types::Int64Value>(3).val);
  EXPECT_EQ(9999, records[kPPIDIdx]->Get<types::Int64Value>(3).val);
  EXPECT_EQ(1200 * tick_ns, records[kPIDStartNSIdx]->Get<types::Int64Value>(3).val);
  EXPECT_EQ(0, records[kPPIDStartNSIdx]->Get<types::Int64Value>(3).val);
  EXPECT_EQ("orphan-proc", records[kCommIdx]->Get<types::StringValue>(3));
  EXPECT_EQ("", records[kPCommIdx]->Get<types::StringValue>(3));

  // Row 4: PID 350 (ppid 360 has younger start_ticks 1400 > 1250 -> PID-reuse guard leaves
  // parent_upid/ppid_start_ns/pcomm empty).
  const md::UPID upid_350(kTestASID, 350, 1250);
  EXPECT_EQ(upid_350.value(), records[kUPIDIdx]->Get<types::UInt128Value>(4).val);
  EXPECT_EQ(md::UPID().value(), records[kParentUPIDIdx]->Get<types::UInt128Value>(4).val);
  EXPECT_EQ(350, records[kPIDIdx]->Get<types::Int64Value>(4).val);
  EXPECT_EQ(360, records[kPPIDIdx]->Get<types::Int64Value>(4).val);
  EXPECT_EQ(1250 * tick_ns, records[kPIDStartNSIdx]->Get<types::Int64Value>(4).val);
  EXPECT_EQ(0, records[kPPIDStartNSIdx]->Get<types::Int64Value>(4).val);
  EXPECT_EQ("recycled-child", records[kCommIdx]->Get<types::StringValue>(4));
  EXPECT_EQ("", records[kPCommIdx]->Get<types::StringValue>(4));

  // Row 5: PID 360 (parent PID 1 -> start_ticks 12 <= 1400 resolves normally).
  const md::UPID upid_360(kTestASID, 360, 1400);
  EXPECT_EQ(upid_360.value(), records[kUPIDIdx]->Get<types::UInt128Value>(5).val);
  EXPECT_EQ(upid_1.value(), records[kParentUPIDIdx]->Get<types::UInt128Value>(5).val);
  EXPECT_EQ(360, records[kPIDIdx]->Get<types::Int64Value>(5).val);
  EXPECT_EQ(1, records[kPPIDIdx]->Get<types::Int64Value>(5).val);
  EXPECT_EQ(1400 * tick_ns, records[kPIDStartNSIdx]->Get<types::Int64Value>(5).val);
  EXPECT_EQ(12 * tick_ns, records[kPPIDStartNSIdx]->Get<types::Int64Value>(5).val);
  EXPECT_EQ("younger-reuse", records[kCommIdx]->Get<types::StringValue>(5));
  EXPECT_EQ("systemd", records[kPCommIdx]->Get<types::StringValue>(5));

  // Context parent map receives valid resolved parent edges only (excluding recycled ppid).
  ASSERT_EQ(3U, ctx.parents().size());
  EXPECT_EQ(upid_1, ctx.parents().at(upid_100));
  EXPECT_EQ(upid_100, ctx.parents().at(upid_250));
  EXPECT_EQ(upid_1, ctx.parents().at(upid_360));
  EXPECT_FALSE(ctx.parents().contains(upid_350));

  // Subsequent transfers must not emit any additional rows even when new PIDs appear.
  WriteFakeProcEntry(proc_root, 500, "later-proc", 'S', 100, 1500,
                     MakeNullTerminatedCmdline({"echo", "hi"}));
  connector->TransferData(&ctx);
  connector->TransferData(&ctx);
  EXPECT_TRUE(init_table->ConsumeRecords().empty());

  ASSERT_OK(connector->Stop());
}

}  // namespace stirling
}  // namespace px
