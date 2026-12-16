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

#include "src/stirling/source_connectors/socket_tracer/uprobe_manager.h"

#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "src/common/fs/fs_wrapper.h"
#include "src/common/system/proc_pid_path.h"
#include "src/common/testing/temp_dir.h"
#include "src/common/testing/testing.h"

DECLARE_string(offsetgen_filepath);

namespace px {
namespace stirling {

namespace {

using ::testing::IsEmpty;
using ::testing::Not;

template <typename K, typename V, bool kUserSpaceManaged = true>
class InMemoryBCCMap : public bpf_tools::WrappedBCCMap<K, V, kUserSpaceManaged> {
 public:
  explicit InMemoryBCCMap(absl::flat_hash_map<K, V>* storage) : storage_(storage) {}

  size_t capacity() const override { return 1024; }

  StatusOr<V> GetValue(const K& key) const override {
    auto it = storage_->find(key);
    if (it == storage_->end()) {
      return error::NotFound("Key not found");
    }
    return it->second;
  }

  Status SetValue(const K& key, const V& value) override {
    (*storage_)[key] = value;
    return Status::OK();
  }

  Status RemoveValue(const K& key) override {
    storage_->erase(key);
    return Status::OK();
  }

  std::vector<std::pair<K, V>> GetTableOffline(const bool clear_table) override {
    std::vector<std::pair<K, V>> out(storage_->begin(), storage_->end());
    if (clear_table) {
      storage_->clear();
    }
    return out;
  }

 private:
  absl::flat_hash_map<K, V>* storage_;
};

class RecordingUProbeBCCWrapper : public bpf_tools::ReplayingBCCWrapperImpl {
 public:
  Status AttachUProbe(const bpf_tools::UProbeSpec& probe) override {
    if (before_attach_) {
      PX_RETURN_IF_ERROR(before_attach_(probe));
    }
    attached_probes_.push_back(probe);
    return Status::OK();
  }

  void SetBeforeAttach(std::function<Status(const bpf_tools::UProbeSpec&)> fn) {
    before_attach_ = std::move(fn);
  }

  const std::vector<bpf_tools::UProbeSpec>& attached_probes() const { return attached_probes_; }
  void ClearAttachedProbes() { attached_probes_.clear(); }

 private:
  std::vector<bpf_tools::UProbeSpec> attached_probes_;
  std::function<Status(const bpf_tools::UProbeSpec&)> before_attach_;
};

}  // namespace

TEST(ProbedBinaryKeyTest, SameFileThroughProcRootHasOneKey) {
  ::px::testing::TempDir tmp_dir;
  const std::filesystem::path binary = tmp_dir.path() / "binary";
  std::ofstream(binary) << "binary";

  const std::filesystem::path proc_root_binary =
      std::filesystem::path("/proc/self/root") / binary.relative_path();

  EXPECT_EQ(ProbedBinaryKey(binary), ProbedBinaryKey(proc_root_binary));
}

TEST(ProbedBinaryKeyTest, DifferentFilesHaveDifferentKeys) {
  ::px::testing::TempDir tmp_dir;
  const std::filesystem::path binary1 = tmp_dir.path() / "binary1";
  const std::filesystem::path binary2 = tmp_dir.path() / "binary2";
  std::ofstream(binary1) << "binary";
  std::ofstream(binary2) << "binary";

  EXPECT_NE(ProbedBinaryKey(binary1), ProbedBinaryKey(binary2));
}

TEST(SymbolsWithUniqueAddressesTest, DropsAliasesOfAnAttachedAddress) {
  using SymbolInfo = obj_tools::ElfReader::SymbolInfo;
  std::vector<SymbolInfo> symbols = {
      {"crypto/tls.(*Conn).Write", ELFIO::STT_FUNC, 0x3218a20, 1999},
      {"local.crypto/tls.(*Conn).Write", ELFIO::STT_FUNC, 0x3218a20, 1999},
      {"vendor/crypto/tls.(*Conn).Write", ELFIO::STT_FUNC, 0x4000000, 100},
  };
  std::vector<SymbolInfo> unique = SymbolsWithUniqueAddresses(symbols);
  ASSERT_EQ(unique.size(), 2U);
  EXPECT_EQ(unique[0].name, "crypto/tls.(*Conn).Write");
  EXPECT_EQ(unique[1].address, 0x4000000U);
}

class UProbeManagerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    orig_proc_path_ = FLAGS_proc_path;
    orig_trace_static_tls_ = FLAGS_stirling_trace_static_tls_binaries;
    orig_offsetgen_ = FLAGS_offsetgen_filepath;

    FLAGS_offsetgen_filepath =
        ::px::testing::BazelRunfilePath("src/stirling/offsetgen_offsets.json").string();
    FLAGS_stirling_trace_static_tls_binaries = false;

    proc_dir_ = tmp_dir_.path() / "proc";
    rootfs_dir_ = tmp_dir_.path() / "rootfs";
    ASSERT_OK(fs::CreateDirectories(proc_dir_));
    ASSERT_OK(fs::CreateDirectories(rootfs_dir_));
    FLAGS_proc_path = proc_dir_.string();

    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords();

    uprobe_mgr_ = std::make_unique<UProbeManager>(&bcc_);
    uprobe_mgr_->Init(/*disable_go_tls_tracing*/ false, /*enable_http2_tracing*/ true,
                      /*disable_self_tracing*/ true);
    uprobe_mgr_->go_common_symaddrs_map_ =
        std::make_unique<InMemoryBCCMap<uint32_t, struct go_common_symaddrs_t>>(
            &go_common_symaddrs_);
    uprobe_mgr_->go_tls_symaddrs_map_ =
        std::make_unique<InMemoryBCCMap<uint32_t, struct go_tls_symaddrs_t>>(&go_tls_symaddrs_);
    uprobe_mgr_->go_http2_symaddrs_map_ =
        std::make_unique<InMemoryBCCMap<uint32_t, struct go_http2_symaddrs_t>>(
            &go_http2_symaddrs_);
  }

  void TearDown() override {
    FLAGS_proc_path = orig_proc_path_;
    FLAGS_stirling_trace_static_tls_binaries = orig_trace_static_tls_;
    FLAGS_offsetgen_filepath = orig_offsetgen_;
    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords();
  }

  md::UPID CreateFakeProcess(uint32_t pid, int64_t start_time_ticks,
                             const std::string& container_exe_path) {
    const std::filesystem::path pid_dir = proc_dir_ / std::to_string(pid);
    EXPECT_OK(fs::CreateDirectories(pid_dir));
    EXPECT_OK(fs::CreateSymlink(rootfs_dir_, pid_dir / "root"));
    EXPECT_OK(fs::CreateSymlink(container_exe_path, pid_dir / "exe"));
    std::ofstream(pid_dir / "cmdline") << container_exe_path;
    std::ofstream(pid_dir / "maps")
        << "00400000-00500000 r-xp 00000000 08:01 100 " << container_exe_path << "\n";
    return md::UPID{/*asid*/ 0, pid, start_time_ticks};
  }

  void DeployUProbes(const absl::flat_hash_set<md::UPID>& upids) {
    uprobe_mgr_->DeployUProbes(upids);
  }

  size_t GoBinaryCacheSize() const { return uprobe_mgr_->go_binary_cache_.size(); }
  size_t GoTLSProbedSize() const { return uprobe_mgr_->go_tls_probed_binaries_.size(); }
  size_t GoHTTP2ProbedSize() const { return uprobe_mgr_->go_http2_probed_binaries_.size(); }

  std::string orig_proc_path_;
  bool orig_trace_static_tls_ = true;
  std::string orig_offsetgen_;

  ::px::testing::TempDir tmp_dir_;
  std::filesystem::path proc_dir_;
  std::filesystem::path rootfs_dir_;

  RecordingUProbeBCCWrapper bcc_;
  std::unique_ptr<UProbeManager> uprobe_mgr_;

  absl::flat_hash_map<uint32_t, struct go_common_symaddrs_t> go_common_symaddrs_;
  absl::flat_hash_map<uint32_t, struct go_tls_symaddrs_t> go_tls_symaddrs_;
  absl::flat_hash_map<uint32_t, struct go_http2_symaddrs_t> go_http2_symaddrs_;
};

TEST_F(UProbeManagerTest, EphemeralGoProcessExitingBeforeAttachRecoversOnSubsequentSpawn) {
  const std::filesystem::path bin_dir = rootfs_dir_ / "bin";
  ASSERT_OK(fs::CreateDirectories(bin_dir));
  const std::filesystem::path go_src = ::px::testing::BazelRunfilePath(
      "src/stirling/testing/demo_apps/go_grpc_tls_pl/server/golang_1_24_grpc_tls_server_binary");
  ASSERT_OK(fs::Copy(go_src, bin_dir / "grpc_health_probe"));

  // Simulate ephemeral /bin/grpc_health_probe (PID 4001) exiting right after AnalyzeGoUProbeBinary
  // so /proc/4001/root vanishes when BCC attempts to open the binary for uprobe attachment.
  bcc_.SetBeforeAttach([this](const bpf_tools::UProbeSpec& spec) -> Status {
    PX_UNUSED(fs::RemoveAll(proc_dir_ / "4001"));
    return error::Internal("Unable to find offset for binary $0 symbol $1 address $2",
                           spec.binary_path.string(), spec.symbol, spec.address);
  });

  const md::UPID upid1 = CreateFakeProcess(4001, 100, "/bin/grpc_health_probe");
  DeployUProbes({upid1});

  // No probe_status or source_status errors logged, binary analysis is cached via open binary_fd,
  // and go_tls_probed_binaries_ / go_http2_probed_binaries_ are not poisoned.
  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_EQ(GoBinaryCacheSize(), 1U);
  EXPECT_EQ(GoTLSProbedSize(), 0U);
  EXPECT_EQ(GoHTTP2ProbedSize(), 0U);
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords(), IsEmpty());
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords(), IsEmpty());

  // Next probe invocation (PID 4002) hits go_binary_cache_ immediately and attaches uprobes.
  bcc_.SetBeforeAttach(nullptr);
  const md::UPID upid2 = CreateFakeProcess(4002, 200, "/bin/grpc_health_probe");
  DeployUProbes({upid2});

  EXPECT_THAT(bcc_.attached_probes(), Not(IsEmpty()));
  EXPECT_EQ(GoTLSProbedSize(), 1U);
  EXPECT_EQ(GoHTTP2ProbedSize(), 1U);
  EXPECT_TRUE(go_common_symaddrs_.contains(4002));
  EXPECT_TRUE(go_tls_symaddrs_.contains(4002));
  EXPECT_TRUE(go_http2_symaddrs_.contains(4002));

  // Third invocation (PID 4003) updates BPF symaddrs maps with zero redundant uprobe attachments.
  bcc_.ClearAttachedProbes();
  const md::UPID upid3 = CreateFakeProcess(4003, 300, "/bin/grpc_health_probe");
  DeployUProbes({upid2, upid3});

  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_TRUE(go_common_symaddrs_.contains(4003));
  EXPECT_TRUE(go_tls_symaddrs_.contains(4003));
  EXPECT_TRUE(go_http2_symaddrs_.contains(4003));
}

}  // namespace stirling
}  // namespace px
