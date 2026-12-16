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
#include <absl/strings/match.h>
#include <elfio/elfio.hpp>

#include "src/common/fs/fs_wrapper.h"
#include "src/common/system/proc_pid_path.h"
#include "src/common/testing/temp_dir.h"
#include "src/common/testing/testing.h"

DECLARE_string(offsetgen_filepath);

namespace px {
namespace stirling {

namespace {

using ::testing::Each;
using ::testing::Eq;
using ::testing::Field;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::SizeIs;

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
    if (!fail_on_binary_substr_.empty() &&
        absl::StrContains(probe.binary_path.string(), fail_on_binary_substr_)) {
      return error::Internal("Unable to find offset for binary $0 symbol $1 address $2",
                             probe.binary_path.string(), probe.symbol, probe.address);
    }
    attached_probes_.push_back(probe);
    return Status::OK();
  }

  void SetBeforeAttach(std::function<Status(const bpf_tools::UProbeSpec&)> fn) {
    before_attach_ = std::move(fn);
  }

  void FailAttachOnBinarySubstr(std::string substr) { fail_on_binary_substr_ = std::move(substr); }

  const std::vector<bpf_tools::UProbeSpec>& attached_probes() const { return attached_probes_; }
  void ClearAttachedProbes() { attached_probes_.clear(); }

 private:
  std::vector<bpf_tools::UProbeSpec> attached_probes_;
  std::function<Status(const bpf_tools::UProbeSpec&)> before_attach_;
  std::string fail_on_binary_substr_;
};

void WriteMinimalELF64(const std::filesystem::path& path, ELFIO::Elf_Word sym_section_type,
                       const std::string& sym_name, ELFIO::Elf64_Addr sym_addr,
                       ELFIO::Elf_Xword sym_size, bool defined_in_text) {
  ELFIO::elfio writer;
  writer.create(ELFIO::ELFCLASS64, ELFIO::ELFDATA2LSB);
  writer.set_os_abi(ELFIO::ELFOSABI_LINUX);
  writer.set_type(ELFIO::ET_DYN);
  writer.set_machine(ELFIO::EM_X86_64);

  ELFIO::section* text_sec = writer.sections.add(".text");
  text_sec->set_type(ELFIO::SHT_PROGBITS);
  text_sec->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_EXECINSTR);
  text_sec->set_addr_align(0x10);
  text_sec->set_address(0x401000);
  const char kRetInsts[64] = {'\xc3'};
  text_sec->set_data(kRetInsts, sizeof(kRetInsts));

  ELFIO::segment* text_seg = writer.segments.add();
  text_seg->set_type(ELFIO::PT_LOAD);
  text_seg->set_virtual_address(0x401000);
  text_seg->set_physical_address(0x401000);
  text_seg->set_flags(ELFIO::PF_X | ELFIO::PF_R);
  text_seg->set_align(0x1000);
  text_seg->add_section_index(text_sec->get_index(), text_sec->get_addr_align());

  const char* str_sec_name = (sym_section_type == ELFIO::SHT_DYNSYM) ? ".dynstr" : ".strtab";
  const char* sym_sec_name = (sym_section_type == ELFIO::SHT_DYNSYM) ? ".dynsym" : ".symtab";

  ELFIO::section* str_sec = writer.sections.add(str_sec_name);
  str_sec->set_type(ELFIO::SHT_STRTAB);
  str_sec->set_addr_align(0x1);
  ELFIO::string_section_accessor str_writer(str_sec);

  ELFIO::section* sym_sec = writer.sections.add(sym_sec_name);
  sym_sec->set_type(sym_section_type);
  sym_sec->set_info(1);
  sym_sec->set_addr_align(0x8);
  sym_sec->set_entry_size(sizeof(ELFIO::Elf64_Sym));
  sym_sec->set_link(str_sec->get_index());

  ELFIO::symbol_section_accessor sym_writer(writer, sym_sec);
  const ELFIO::Elf_Half shndx = defined_in_text ? text_sec->get_index() : ELFIO::SHN_UNDEF;
  sym_writer.add_symbol(str_writer, sym_name.c_str(), sym_addr, sym_size, ELFIO::STB_GLOBAL,
                        ELFIO::STT_FUNC, 0, shndx);

  CHECK(writer.save(path.string()));
}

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

    proc_dir_ = tmp_dir_.path() / "proc";
    rootfs_dir_ = tmp_dir_.path() / "rootfs";
    ASSERT_OK(fs::CreateDirectories(proc_dir_));
    ASSERT_OK(fs::CreateDirectories(rootfs_dir_));

    FLAGS_proc_path = proc_dir_.string();
    FLAGS_stirling_trace_static_tls_binaries = true;

    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords();
  }

  void TearDown() override {
    FLAGS_proc_path = orig_proc_path_;
    FLAGS_stirling_trace_static_tls_binaries = orig_trace_static_tls_;
    FLAGS_offsetgen_filepath = orig_offsetgen_;
    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords();
  }

  void InitManager(bool disable_go_tls_tracing, bool enable_http2_tracing) {
    uprobe_mgr_ = std::make_unique<UProbeManager>(&bcc_);
    uprobe_mgr_->Init(disable_go_tls_tracing, enable_http2_tracing, /*disable_self_tracing*/ true);
    uprobe_mgr_->openssl_source_map_ =
        std::make_unique<InMemoryBCCMap<uint32_t, ssl_source_t>>(&openssl_sources_);
    uprobe_mgr_->go_common_symaddrs_map_ =
        std::make_unique<InMemoryBCCMap<uint32_t, struct go_common_symaddrs_t>>(
            &go_common_symaddrs_);
    uprobe_mgr_->go_tls_symaddrs_map_ =
        std::make_unique<InMemoryBCCMap<uint32_t, struct go_tls_symaddrs_t>>(&go_tls_symaddrs_);
    uprobe_mgr_->go_http2_symaddrs_map_ =
        std::make_unique<InMemoryBCCMap<uint32_t, struct go_http2_symaddrs_t>>(
            &go_http2_symaddrs_);
  }

  md::UPID CreateFakeProcess(uint32_t pid, int64_t start_time_ticks,
                             const std::string& container_exe_path,
                             const std::vector<std::string>& mapped_libs = {}) {
    const std::filesystem::path pid_dir = proc_dir_ / std::to_string(pid);
    EXPECT_OK(fs::CreateDirectories(pid_dir));
    EXPECT_OK(fs::CreateSymlink(rootfs_dir_, pid_dir / "root"));
    EXPECT_OK(fs::CreateSymlink(container_exe_path, pid_dir / "exe"));
    std::ofstream(pid_dir / "cmdline") << container_exe_path;

    std::ofstream maps_ofs(pid_dir / "maps");
    maps_ofs << "555555554000-555555558000 r-xp 00001000 08:01 100 " << container_exe_path << "\n";
    for (size_t i = 0; i < mapped_libs.size(); ++i) {
      maps_ofs << "7f00000" << (i * 2) << "0000-7f00000" << (i * 2 + 1)
               << "0000 r-xp 00000000 08:01 200 " << mapped_libs[i] << "\n";
    }
    return md::UPID{/*asid*/ 0, pid, start_time_ticks};
  }

  void DeployUProbes(const absl::flat_hash_set<md::UPID>& upids) {
    uprobe_mgr_->DeployUProbes(upids);
  }

  size_t ExpectedOpenSSLUProbeCount() const {
    return UProbeManager::kOpenSSLUProbes.size() + UProbeManager::kOpenSSLFDUProbes.size();
  }
  size_t OpenSSLProbedBinariesSize() const { return uprobe_mgr_->openssl_probed_binaries_.size(); }
  size_t StaticTLSBinariesSize() const { return uprobe_mgr_->static_tls_binaries_.size(); }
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

  absl::flat_hash_map<uint32_t, ssl_source_t> openssl_sources_;
  absl::flat_hash_map<uint32_t, struct go_common_symaddrs_t> go_common_symaddrs_;
  absl::flat_hash_map<uint32_t, struct go_tls_symaddrs_t> go_tls_symaddrs_;
  absl::flat_hash_map<uint32_t, struct go_http2_symaddrs_t> go_http2_symaddrs_;
};

TEST_F(UProbeManagerTest, DynamicOpenSSLWithUndefinedSSLWriteAcrossForkedPIDs) {
  InitManager(/*disable_go_tls_tracing*/ true, /*enable_http2_tracing*/ false);

  const std::filesystem::path bin_dir = rootfs_dir_ / "usr" / "bin";
  const std::filesystem::path lib_dir = rootfs_dir_ / "usr" / "lib";
  ASSERT_OK(fs::CreateDirectories(bin_dir));
  ASSERT_OK(fs::CreateDirectories(lib_dir));

  WriteMinimalELF64(bin_dir / "postgres", ELFIO::SHT_DYNSYM, "SSL_write", /*sym_addr*/ 0,
                    /*sym_size*/ 0, /*defined_in_text*/ false);
  WriteMinimalELF64(lib_dir / "libssl.so.3", ELFIO::SHT_DYNSYM, "SSL_write", /*sym_addr*/ 0x401000,
                    /*sym_size*/ 32, /*defined_in_text*/ true);
  WriteMinimalELF64(lib_dir / "libcrypto.so.3", ELFIO::SHT_DYNSYM, "OPENSSL_init_crypto",
                    /*sym_addr*/ 0x401000, /*sym_size*/ 32, /*defined_in_text*/ true);

  bcc_.FailAttachOnBinarySubstr("/usr/bin/postgres");

  const std::vector<std::string> libs = {"/usr/lib/libssl.so.3", "/usr/lib/libcrypto.so.3"};
  const md::UPID upid1 = CreateFakeProcess(1001, 100, "/usr/bin/postgres", libs);

  DeployUProbes({upid1});

  EXPECT_THAT(bcc_.attached_probes(), SizeIs(ExpectedOpenSSLUProbeCount()));
  EXPECT_THAT(bcc_.attached_probes(),
              Each(Field(&bpf_tools::UProbeSpec::binary_path,
                         Eq((proc_dir_ / "1001/root/usr/lib/libssl.so.3").string()))));
  ASSERT_TRUE(openssl_sources_.contains(1001));
  EXPECT_EQ(openssl_sources_.at(1001), kLibSSL_3_Source);
  EXPECT_EQ(OpenSSLProbedBinariesSize(), 1U);
  EXPECT_EQ(StaticTLSBinariesSize(), 0U);
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords(), IsEmpty());
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords(), IsEmpty());

  bcc_.ClearAttachedProbes();
  const md::UPID upid2 = CreateFakeProcess(1002, 200, "/usr/bin/postgres", libs);
  DeployUProbes({upid1, upid2});

  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  ASSERT_TRUE(openssl_sources_.contains(1002));
  EXPECT_EQ(openssl_sources_.at(1002), kLibSSL_3_Source);
  EXPECT_EQ(OpenSSLProbedBinariesSize(), 1U);
  EXPECT_EQ(StaticTLSBinariesSize(), 0U);
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords(), IsEmpty());
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords(), IsEmpty());
}

TEST_F(UProbeManagerTest, UndefinedSSLWriteWithoutMatchedDynamicLibAttachesZeroStaticProbes) {
  InitManager(/*disable_go_tls_tracing*/ true, /*enable_http2_tracing*/ false);

  const std::filesystem::path bin_dir = rootfs_dir_ / "usr" / "bin";
  ASSERT_OK(fs::CreateDirectories(bin_dir));

  const std::filesystem::path client_bin = bin_dir / "custom_tls_client";
  WriteMinimalELF64(client_bin, ELFIO::SHT_DYNSYM, "SSL_write", /*sym_addr*/ 0, /*sym_size*/ 0,
                    /*defined_in_text*/ false);
  bcc_.FailAttachOnBinarySubstr("custom_tls_client");

  const md::UPID upid1 = CreateFakeProcess(1101, 100, "/usr/bin/custom_tls_client");
  DeployUProbes({upid1});

  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_FALSE(openssl_sources_.contains(1101));
  EXPECT_EQ(StaticTLSBinariesSize(), 1U);
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords(), IsEmpty());
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords(), IsEmpty());

  const md::UPID upid2 = CreateFakeProcess(1102, 200, "/usr/bin/custom_tls_client");
  DeployUProbes({upid1, upid2});

  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_FALSE(openssl_sources_.contains(1102));
  EXPECT_EQ(StaticTLSBinariesSize(), 1U);
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords(), IsEmpty());
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords(), IsEmpty());
}

TEST_F(UProbeManagerTest, StaticTLSBinaryAcrossRespawningPIDsProbesOnceAndUpdatesSourceMap) {
  InitManager(/*disable_go_tls_tracing*/ true, /*enable_http2_tracing*/ false);

  const std::filesystem::path opt_dir = rootfs_dir_ / "opt" / "chrome";
  ASSERT_OK(fs::CreateDirectories(opt_dir));
  const std::filesystem::path chrome_bin = opt_dir / "chrome";
  WriteMinimalELF64(chrome_bin, ELFIO::SHT_SYMTAB, "SSL_write", /*sym_addr*/ 0x401000,
                    /*sym_size*/ 64, /*defined_in_text*/ true);

  const md::UPID upid1 = CreateFakeProcess(2001, 100, "/opt/chrome/chrome");
  DeployUProbes({upid1});

  EXPECT_THAT(bcc_.attached_probes(), SizeIs(ExpectedOpenSSLUProbeCount()));
  EXPECT_THAT(bcc_.attached_probes(),
              Each(Field(&bpf_tools::UProbeSpec::binary_path,
                         Eq((proc_dir_ / "2001/root/opt/chrome/chrome").string()))));
  ASSERT_TRUE(openssl_sources_.contains(2001));
  EXPECT_EQ(openssl_sources_.at(2001), kStaticallyLinkedSource);
  EXPECT_EQ(StaticTLSBinariesSize(), 1U);
  EXPECT_EQ(GoBinaryCacheSize(), 1U);

  bcc_.ClearAttachedProbes();
  const md::UPID upid2 = CreateFakeProcess(2002, 200, "/opt/chrome/chrome");
  DeployUProbes({upid2});

  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_FALSE(openssl_sources_.contains(2001));
  ASSERT_TRUE(openssl_sources_.contains(2002));
  EXPECT_EQ(openssl_sources_.at(2002), kStaticallyLinkedSource);
  EXPECT_EQ(StaticTLSBinariesSize(), 1U);
  EXPECT_EQ(GoBinaryCacheSize(), 1U);
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords(), IsEmpty());
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords(), IsEmpty());
}

TEST_F(UProbeManagerTest, DeployGoUProbesDeduplicatesByInodeAndPopulatesSymAddrsForNewPIDs) {
  FLAGS_stirling_trace_static_tls_binaries = false;
  InitManager(/*disable_go_tls_tracing*/ false, /*enable_http2_tracing*/ true);

  const std::filesystem::path app_dir = rootfs_dir_ / "app";
  ASSERT_OK(fs::CreateDirectories(app_dir));
  const std::filesystem::path go_src = ::px::testing::BazelRunfilePath(
      "src/stirling/testing/demo_apps/go_grpc_tls_pl/server/golang_1_24_grpc_tls_server_binary");
  const std::filesystem::path go_bin = app_dir / "go_grpc_server";
  ASSERT_OK(fs::Copy(go_src, go_bin));

  const md::UPID upid1 = CreateFakeProcess(3001, 100, "/app/go_grpc_server");
  DeployUProbes({upid1});

  EXPECT_THAT(bcc_.attached_probes(), Not(IsEmpty()));
  EXPECT_EQ(GoBinaryCacheSize(), 1U);
  EXPECT_EQ(GoTLSProbedSize(), 1U);
  EXPECT_EQ(GoHTTP2ProbedSize(), 1U);
  ASSERT_TRUE(go_common_symaddrs_.contains(3001));
  ASSERT_TRUE(go_tls_symaddrs_.contains(3001));
  ASSERT_TRUE(go_http2_symaddrs_.contains(3001));
  const auto expected_common = go_common_symaddrs_.at(3001);
  const auto expected_tls = go_tls_symaddrs_.at(3001);
  const auto expected_http2 = go_http2_symaddrs_.at(3001);

  bcc_.ClearAttachedProbes();
  const md::UPID upid2 = CreateFakeProcess(3002, 200, "/app/go_grpc_server");
  DeployUProbes({upid1, upid2});

  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_EQ(GoBinaryCacheSize(), 1U);
  ASSERT_TRUE(go_common_symaddrs_.contains(3002));
  ASSERT_TRUE(go_tls_symaddrs_.contains(3002));
  ASSERT_TRUE(go_http2_symaddrs_.contains(3002));
  EXPECT_EQ(go_common_symaddrs_.at(3002).FD_Sysfd_offset, expected_common.FD_Sysfd_offset);
  EXPECT_EQ(go_common_symaddrs_.at(3002).tls_Conn, expected_common.tls_Conn);
  EXPECT_EQ(go_tls_symaddrs_.at(3002).Write_b_loc, expected_tls.Write_b_loc);
  EXPECT_EQ(go_http2_symaddrs_.at(3002).transport_bufWriter, expected_http2.transport_bufWriter);
}

TEST_F(UProbeManagerTest, EphemeralGoProcessExitingBeforeAttachRecoversOnSubsequentSpawn) {
  FLAGS_stirling_trace_static_tls_binaries = false;
  InitManager(/*disable_go_tls_tracing*/ false, /*enable_http2_tracing*/ true);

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
