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

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <elfio/elfio.hpp>

#include "src/common/exec/subprocess.h"
#include "src/common/fs/fs_wrapper.h"
#include "src/common/system/proc_parser.h"
#include "src/common/system/proc_pid_path.h"
#include "src/common/testing/testing.h"
#include "src/stirling/bpf_tools/macros.h"

OBJ_STRVIEW(socket_trace_bcc_script, socket_trace);

namespace px {
namespace stirling {

namespace {

using ::testing::Contains;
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
    ++attach_calls_;
    if (fail_on_nth_attach_ > 0 && attach_calls_ == fail_on_nth_attach_) {
      return error::Internal("Injected attach failure on call $0 for $1", attach_calls_,
                             probe.ToString());
    }
    if (!fail_on_probe_fn_.empty() && probe.probe_fn == fail_on_probe_fn_) {
      return error::Internal("Injected attach failure on probe_fn $0", probe.probe_fn);
    }
    if (!fail_on_binary_substr_.empty() &&
        absl::StrContains(probe.binary_path.string(), fail_on_binary_substr_)) {
      return error::Internal("Unable to find offset for binary $0 symbol $1 address $2",
                             probe.binary_path.string(), probe.symbol, probe.address);
    }
    attached_probes_.push_back(probe);
    return Status::OK();
  }

  Status DetachUProbe(const bpf_tools::UProbeSpec& probe) override {
    detached_probes_.push_back(probe);
    for (auto it = attached_probes_.rbegin(); it != attached_probes_.rend(); ++it) {
      if (it->binary_path == probe.binary_path && it->symbol == probe.symbol &&
          it->address == probe.address && it->pid == probe.pid &&
          it->attach_type == probe.attach_type) {
        attached_probes_.erase(std::next(it).base());
        return Status::OK();
      }
    }
    if (probe.is_optional) {
      return Status::OK();
    }
    return error::NotFound("UProbe not found in attached_probes_: $0", probe.ToString());
  }

  void FailAttachOnBinarySubstr(std::string substr) { fail_on_binary_substr_ = std::move(substr); }
  void FailOnProbeFn(std::string probe_fn) { fail_on_probe_fn_ = std::move(probe_fn); }
  void FailOnNthAttach(int n) {
    attach_calls_ = 0;
    fail_on_nth_attach_ = n;
  }

  const std::vector<bpf_tools::UProbeSpec>& attached_probes() const { return attached_probes_; }
  const std::vector<bpf_tools::UProbeSpec>& detached_probes() const { return detached_probes_; }
  void ClearAttachedProbes() {
    attached_probes_.clear();
    detached_probes_.clear();
    attach_calls_ = 0;
  }

 private:
  std::vector<bpf_tools::UProbeSpec> attached_probes_;
  std::vector<bpf_tools::UProbeSpec> detached_probes_;
  std::string fail_on_binary_substr_;
  std::string fail_on_probe_fn_;
  int attach_calls_ = 0;
  int fail_on_nth_attach_ = 0;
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

void OverwriteHeaderPreserveInode(const std::filesystem::path& path) {
  std::filesystem::permissions(path, std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::add);
  const int fd = open(path.c_str(), O_WRONLY);
  ASSERT_GE(fd, 0);
  struct stat st = {};
  ASSERT_EQ(fstat(fd, &st), 0);
  const char kCorruptMagic[4] = {'X', 'X', 'X', 'X'};
  ASSERT_EQ(pwrite(fd, kCorruptMagic, sizeof(kCorruptMagic), 0),
            static_cast<ssize_t>(sizeof(kCorruptMagic)));
  const struct timespec times[2] = {st.st_atim, st.st_mtim};
  ASSERT_EQ(futimens(fd, times), 0);
  close(fd);
}

void CopyPreservingMtime(const std::filesystem::path& src, const std::filesystem::path& dst) {
  ASSERT_OK(fs::Copy(src, dst));
  struct stat st = {};
  ASSERT_EQ(stat(src.c_str(), &st), 0);
  const struct timespec times[2] = {st.st_atim, st.st_mtim};
  ASSERT_EQ(utimensat(AT_FDCWD, dst.c_str(), times, 0), 0);
}

}  // namespace

TEST(ProbedBinaryKeyTest, SameInodeAcrossMountPathsHasSameKey) {
  ::px::testing::TempDir tmp_dir;
  const std::filesystem::path dir1 = tmp_dir.path() / "root1";
  const std::filesystem::path dir2 = tmp_dir.path() / "root2";
  ASSERT_OK(fs::CreateDirectories(dir1));

  const std::filesystem::path file1 = dir1 / "binary";
  std::ofstream(file1) << "elf-content";
  ASSERT_OK(fs::CreateSymlink(dir1, dir2));

  EXPECT_EQ(ProbedBinaryKey(file1), ProbedBinaryKey(dir2 / "binary"));
}

TEST(ProbedBinaryKeyTest, DifferentInodesHaveDifferentKeys) {
  ::px::testing::TempDir tmp_dir;
  const std::filesystem::path file1 = tmp_dir.path() / "binary1";
  const std::filesystem::path file2 = tmp_dir.path() / "binary2";
  std::ofstream(file1) << "elf-content";
  std::ofstream(file2) << "elf-content";

  EXPECT_NE(ProbedBinaryKey(file1), ProbedBinaryKey(file2));
}

TEST(ProbedBinaryKeyTest, BackingVMADeduplicatesAcrossDistinctOverlayPathsAndGuardsSizeMtime) {
  ::px::testing::TempDir tmp_dir;
  const std::filesystem::path ovl1 = tmp_dir.path() / "ovl1_bin";
  const std::filesystem::path ovl2 = tmp_dir.path() / "ovl2_bin";
  std::ofstream(ovl1) << "identical-elf-payload";
  CopyPreservingMtime(ovl1, ovl2);

  // Simulate two overlayfs container paths whose stat() st_ino/st_dev differ, while /proc/pid/maps
  // reports the shared lowerdir backing VMA (08:01 inode 987654).
  system::ProcParser::MapEntry backing_vma;
  backing_vma.permissions = "r-xp";
  backing_vma.dev_major = 8;
  backing_vma.dev_minor = 1;
  backing_vma.inode = 987654;

  EXPECT_EQ(ResolveBackingBinaryKey(ovl1, &backing_vma),
            ResolveBackingBinaryKey(ovl2, &backing_vma));

  // Simulate anonymous bdev/inode reuse (0:56 inode 2) after container unmount for a different
  // binary: differing size or mtime must prevent a false cache hit.
  system::ProcParser::MapEntry anon_vma;
  anon_vma.permissions = "r-xp";
  anon_vma.dev_major = 0;
  anon_vma.dev_minor = 56;
  anon_vma.inode = 2;

  const std::filesystem::path diff_size = tmp_dir.path() / "diff_size_bin";
  std::ofstream(diff_size) << "identical-elf-payload-plus-extra-bytes";
  struct stat st1 = {};
  ASSERT_EQ(stat(ovl1.c_str(), &st1), 0);
  const struct timespec same_times[2] = {st1.st_atim, st1.st_mtim};
  ASSERT_EQ(utimensat(AT_FDCWD, diff_size.c_str(), same_times, 0), 0);
  EXPECT_NE(ResolveBackingBinaryKey(ovl1, &anon_vma),
            ResolveBackingBinaryKey(diff_size, &anon_vma));

  const std::filesystem::path diff_mtime = tmp_dir.path() / "diff_mtime_bin";
  CopyPreservingMtime(ovl1, diff_mtime);
  struct timespec newer_times[2] = {st1.st_atim, st1.st_mtim};
  newer_times[1].tv_sec += 10;
  ASSERT_EQ(utimensat(AT_FDCWD, diff_mtime.c_str(), newer_times, 0), 0);
  EXPECT_NE(ResolveBackingBinaryKey(ovl1, &anon_vma),
            ResolveBackingBinaryKey(diff_mtime, &anon_vma));
}

class UProbeManagerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    orig_proc_path_ = FLAGS_proc_path;
    orig_trace_static_tls_ = FLAGS_stirling_trace_static_tls_binaries;

    proc_dir_ = tmp_dir_.path() / "proc";
    rootfs_dir_ = tmp_dir_.path() / "rootfs";
    ASSERT_OK(fs::CreateDirectories(proc_dir_));
    ASSERT_OK(fs::CreateDirectories(rootfs_dir_));

    FLAGS_proc_path = proc_dir_.string();
    FLAGS_stirling_trace_static_tls_binaries = true;

    // Drain any prior singleton monitor records.
    StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords();
    StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords();
  }

  void TearDown() override {
    FLAGS_proc_path = orig_proc_path_;
    FLAGS_stirling_trace_static_tls_binaries = orig_trace_static_tls_;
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
        std::make_unique<InMemoryBCCMap<uint32_t, struct go_http2_symaddrs_t>>(&go_http2_symaddrs_);
    uprobe_mgr_->grpc_c_versions_map_ =
        std::make_unique<InMemoryBCCMap<uint32_t, uint64_t>>(&grpc_c_versions_);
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

  size_t ExpectedOpenSSLUProbeCount() const { return UProbeManager::kOpenSSLUProbes.size(); }
  static std::vector<std::string> AllConfiguredUProbeFunctions() {
    std::vector<std::string> fns;
    for (const auto& spec : UProbeManager::kOpenSSLUProbes) {
      fns.push_back(spec.probe_fn);
      fns.push_back(absl::StrCat(spec.probe_fn, "_syscall_fd_access"));
    }
    fns.push_back(UProbeManager::kNodeOpenSSLNewUProbe.probe_fn);
    for (const auto& spec : UProbeManager::kWolfSSLUProbes) {
      fns.push_back(spec.probe_fn);
    }
    for (const auto& spec : UProbeManager::kGrpcCUProbes) {
      fns.push_back(spec.probe_fn);
    }
    for (const auto& spec : UProbeManager::kGrpcCDataParserParseUProbes) {
      fns.push_back(spec.probe_fn);
    }
    for (const auto& tmpl : UProbeManager::kHTTP2ProbeTmpls) {
      fns.emplace_back(tmpl.probe_fn);
    }
    for (const auto& tmpl : UProbeManager::kGoTLSUProbeTmpls) {
      fns.emplace_back(tmpl.probe_fn);
    }
    for (const auto& tmpl : UProbeManager::kNodeOpenSSLUProbeTmplsV12_3_1) {
      fns.emplace_back(tmpl.probe_fn);
    }
    for (const auto& tmpl : UProbeManager::kNodeOpenSSLUProbeTmplsV15_0_0) {
      fns.emplace_back(tmpl.probe_fn);
    }
    return fns;
  }
  size_t OpenSSLProbedBinariesSize() const { return uprobe_mgr_->openssl_probed_binaries_.size(); }
  size_t GoTLSProbedBinariesSize() const { return uprobe_mgr_->go_tls_probed_binaries_.size(); }
  size_t StaticTLSBinariesSize() const { return uprobe_mgr_->static_tls_binaries_.size(); }
  size_t ScannedBinariesSize() const { return uprobe_mgr_->scanned_binaries_.size(); }
  void SeedGrpcCVersion(uint32_t pid, uint64_t ver) {
    PX_CHECK_OK(uprobe_mgr_->grpc_c_versions_map_->SetValue(pid, ver));
  }
  StatusOr<std::string> MD5onFile(const std::string& path) { return uprobe_mgr_->MD5onFile(path); }

  std::string orig_proc_path_;
  bool orig_trace_static_tls_ = true;

  ::px::testing::TempDir tmp_dir_;
  std::filesystem::path proc_dir_;
  std::filesystem::path rootfs_dir_;

  RecordingUProbeBCCWrapper bcc_;
  std::unique_ptr<UProbeManager> uprobe_mgr_;

  absl::flat_hash_map<uint32_t, ssl_source_t> openssl_sources_;
  absl::flat_hash_map<uint32_t, struct go_common_symaddrs_t> go_common_symaddrs_;
  absl::flat_hash_map<uint32_t, struct go_tls_symaddrs_t> go_tls_symaddrs_;
  absl::flat_hash_map<uint32_t, struct go_http2_symaddrs_t> go_http2_symaddrs_;
  absl::flat_hash_map<uint32_t, uint64_t> grpc_c_versions_;
};

TEST_F(UProbeManagerTest, DynamicOpenSSLWithUndefinedSSLWriteAcrossForkedPIDs) {
  InitManager(/*disable_go_tls_tracing*/ true, /*enable_http2_tracing*/ false);

  const std::filesystem::path bin_dir = rootfs_dir_ / "usr" / "bin";
  const std::filesystem::path lib_dir = rootfs_dir_ / "usr" / "lib";
  ASSERT_OK(fs::CreateDirectories(bin_dir));
  ASSERT_OK(fs::CreateDirectories(lib_dir));

  // Create an executable (like postgres) that dynamically imports SSL_write (SHN_UNDEF, addr == 0)
  // and maps dynamic libssl.so.3 + libcrypto.so.3.
  WriteMinimalELF64(bin_dir / "postgres", ELFIO::SHT_DYNSYM, "SSL_write", /*sym_addr*/ 0,
                    /*sym_size*/ 0, /*defined_in_text*/ false);
  WriteMinimalELF64(lib_dir / "libssl.so.3", ELFIO::SHT_DYNSYM, "SSL_write", /*sym_addr*/ 0x401000,
                    /*sym_size*/ 32, /*defined_in_text*/ true);
  WriteMinimalELF64(lib_dir / "libcrypto.so.3", ELFIO::SHT_DYNSYM, "OPENSSL_init_crypto",
                    /*sym_addr*/ 0x401000, /*sym_size*/ 32, /*defined_in_text*/ true);

  // Real BCC fails if UProbeManager ever attempts to attach static uprobes to postgres's SHN_UNDEF.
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

  // Fork a second backend PID sharing the same libssl.so.3 and postgres inodes via /proc/1002/root.
  bcc_.ClearAttachedProbes();
  const md::UPID upid2 = CreateFakeProcess(1002, 200, "/usr/bin/postgres", libs);
  DeployUProbes({upid1, upid2});

  // Zero new uprobes attached, zero static fallback errors, and PID 1002 still gets ssl_source set.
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

  // Binary with an undefined dynamic SSL_write import (and PLT-like non-zero value with size == 0)
  // when no recognized libssl.so is mapped yet.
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

  // Subsequent PID of the same inode skips ELF parsing via static_tls_binaries_ cache.
  OverwriteHeaderPreserveInode(client_bin);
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
  EXPECT_EQ(ScannedBinariesSize(), 1U);

  // Overwrite the ELF header in-place (preserving st_dev:st_ino) before respawning PID 2002 to
  // prove neither AttachOpenSSLUProbesOnStaticBinary nor DeployGoUProbes re-parses the ELF.
  OverwriteHeaderPreserveInode(chrome_bin);
  bcc_.ClearAttachedProbes();

  const md::UPID upid2 = CreateFakeProcess(2002, 200, "/opt/chrome/chrome");
  DeployUProbes({upid2});

  // PID 2001 exited (cleaned up from openssl_sources_) and PID 2002 gets kStaticallyLinkedSource
  // with zero new uprobe attachments and zero ELF parse errors.
  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_FALSE(openssl_sources_.contains(2001));
  ASSERT_TRUE(openssl_sources_.contains(2002));
  EXPECT_EQ(openssl_sources_.at(2002), kStaticallyLinkedSource);
  EXPECT_EQ(StaticTLSBinariesSize(), 1U);
  EXPECT_EQ(ScannedBinariesSize(), 1U);
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeProbeStatusRecords(), IsEmpty());
  EXPECT_THAT(StirlingMonitor::GetInstance()->ConsumeSourceStatusRecords(), IsEmpty());
}

TEST_F(UProbeManagerTest, DeployGoUProbesDeduplicatesByInodeAndPopulatesSymAddrsForNewPIDs) {
  InitManager(/*disable_go_tls_tracing*/ false, /*enable_http2_tracing*/ true);

  const std::filesystem::path app_dir = rootfs_dir_ / "app";
  ASSERT_OK(fs::CreateDirectories(app_dir));
  const std::filesystem::path go_src = px::testing::BazelRunfilePath(
      "src/stirling/testing/demo_apps/go_grpc_tls_pl/server/golang_1_24_grpc_tls_server_binary");
  const std::filesystem::path go_bin = app_dir / "go_grpc_server";
  ASSERT_OK(fs::Copy(go_src, go_bin));

  const md::UPID upid1 = CreateFakeProcess(3001, 100, "/app/go_grpc_server");
  DeployUProbes({upid1});

  EXPECT_THAT(bcc_.attached_probes(), Not(IsEmpty()));
  EXPECT_EQ(ScannedBinariesSize(), 1U);
  ASSERT_TRUE(go_common_symaddrs_.contains(3001));
  ASSERT_TRUE(go_tls_symaddrs_.contains(3001));
  ASSERT_TRUE(go_http2_symaddrs_.contains(3001));
  const auto expected_common = go_common_symaddrs_.at(3001);
  const auto expected_tls = go_tls_symaddrs_.at(3001);
  const auto expected_http2 = go_http2_symaddrs_.at(3001);
  EXPECT_NE(expected_common.FD_Sysfd_offset, -1);
  EXPECT_NE(expected_tls.Write_b_loc.type, kLocationTypeInvalid);
  EXPECT_NE(expected_http2.transport_bufWriter, -1);

  // Overwrite ELF header in-place (same inode) and spawn a second PID referencing the same inode
  // through a distinct "/proc/3002/root/app/go_grpc_server" path.
  OverwriteHeaderPreserveInode(go_bin);
  bcc_.ClearAttachedProbes();

  const md::UPID upid2 = CreateFakeProcess(3002, 200, "/app/go_grpc_server");
  DeployUProbes({upid1, upid2});

  // Zero new uprobes attached, scanned_binaries_ stays size 1, and PID 3002 still receives cached
  // Go common/TLS/HTTP2 symbol addresses.
  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_EQ(ScannedBinariesSize(), 1U);
  ASSERT_TRUE(go_common_symaddrs_.contains(3002));
  ASSERT_TRUE(go_tls_symaddrs_.contains(3002));
  ASSERT_TRUE(go_http2_symaddrs_.contains(3002));
  EXPECT_EQ(go_common_symaddrs_.at(3002).FD_Sysfd_offset, expected_common.FD_Sysfd_offset);
  EXPECT_EQ(go_common_symaddrs_.at(3002).tls_Conn, expected_common.tls_Conn);
  EXPECT_EQ(go_tls_symaddrs_.at(3002).Write_b_loc, expected_tls.Write_b_loc);
  EXPECT_EQ(go_http2_symaddrs_.at(3002).transport_bufWriter, expected_http2.transport_bufWriter);
}

TEST_F(UProbeManagerTest,
       OverlayfsContainersWithDistinctAnonDevsDeduplicateDynamicAndStaticProbes) {
  InitManager(/*disable_go_tls_tracing*/ true, /*enable_http2_tracing*/ false);

  // Create a shared lowerdir containing libssl.so.3 + libcrypto.so.3 + server binary, and 3
  // separate container root directories simulating 3 overlayfs container mounts (0:56, 0:91, 0:143)
  // on Linux >= 6.5 where both stat() and /proc/<pid>/maps report 0:<overlay_minor>.
  const std::filesystem::path lower_dir = tmp_dir_.path() / "lower";
  ASSERT_OK(fs::CreateDirectories(lower_dir / "usr/bin"));
  ASSERT_OK(fs::CreateDirectories(lower_dir / "usr/lib"));
  WriteMinimalELF64(lower_dir / "usr/bin/app", ELFIO::SHT_DYNSYM, "SSL_write", /*sym_addr*/ 0,
                    /*sym_size*/ 0, /*defined_in_text*/ false);
  WriteMinimalELF64(lower_dir / "usr/lib/libssl.so.3", ELFIO::SHT_DYNSYM, "SSL_write",
                    /*sym_addr*/ 0x401000, /*sym_size*/ 32, /*defined_in_text*/ true);
  WriteMinimalELF64(lower_dir / "usr/lib/libcrypto.so.3", ELFIO::SHT_DYNSYM, "OPENSSL_init_crypto",
                    /*sym_addr*/ 0x401000, /*sym_size*/ 32, /*defined_in_text*/ true);

  auto make_overlay_proc = [&](uint32_t pid, int64_t start_ticks, const std::string& hex_minor,
                               uint32_t dec_minor) {
    const std::filesystem::path mnt_root = tmp_dir_.path() / absl::StrCat("merged_", pid);
    EXPECT_OK(fs::CreateDirectories(mnt_root / "usr/bin"));
    EXPECT_OK(fs::CreateDirectories(mnt_root / "usr/lib"));
    CopyPreservingMtime(lower_dir / "usr/bin/app", mnt_root / "usr/bin/app");
    CopyPreservingMtime(lower_dir / "usr/lib/libssl.so.3", mnt_root / "usr/lib/libssl.so.3");
    CopyPreservingMtime(lower_dir / "usr/lib/libcrypto.so.3", mnt_root / "usr/lib/libcrypto.so.3");

    const std::filesystem::path pid_dir = proc_dir_ / std::to_string(pid);
    EXPECT_OK(fs::CreateDirectories(pid_dir));
    EXPECT_OK(fs::CreateSymlink(mnt_root, pid_dir / "root"));
    EXPECT_OK(fs::CreateSymlink("/usr/bin/app", pid_dir / "exe"));
    std::ofstream(pid_dir / "cmdline") << "/usr/bin/app";

    // Simulate Linux >= 6.5 overlayfs where /proc/<pid>/maps exposes distinct per-container
    // 00:<hex_minor> anonymous devices (0:56, 0:91, 0:143), unwrapped via /proc/<pid>/mountinfo
    // to the shared lowerdir regardless of whether the host filesystem is ext4 or btrfs.
    const std::string maps_dev = absl::StrCat("00:", hex_minor);
    std::ofstream maps_ofs(pid_dir / "maps");
    maps_ofs << "555555554000-555555558000 r-xp 00001000 " << maps_dev << " 1001 /usr/bin/app\n";
    maps_ofs << "7f0000000000-7f0000010000 r-xp 00000000 " << maps_dev
             << " 2001 /usr/lib/libssl.so.3\n";
    maps_ofs << "7f0000020000-7f0000030000 r-xp 00000000 " << maps_dev
             << " 2002 /usr/lib/libcrypto.so.3\n";

    std::ofstream mnt_ofs(pid_dir / "mountinfo");
    mnt_ofs << "500 200 0:" << dec_minor
            << " / / rw,relatime - overlay overlay rw,lowerdir=" << lower_dir.string()
            << ",upperdir=/nonexistent_upper_" << pid << ",workdir=/nonexistent_work_" << pid
            << "\n";
    return md::UPID{/*asid*/ 0, pid, start_ticks};
  };

  const md::UPID upid1 = make_overlay_proc(4001, 100, "38", 56);
  const md::UPID upid2 = make_overlay_proc(4002, 200, "5b", 91);
  const md::UPID upid3 = make_overlay_proc(4003, 300, "8f", 143);

  DeployUProbes({upid1, upid2, upid3});

  // Uprobes must be attached ONCE across all 3 overlayfs containers, while every PID gets its
  // openssl_source_map entry populated.
  EXPECT_THAT(bcc_.attached_probes(), SizeIs(ExpectedOpenSSLUProbeCount()));
  EXPECT_EQ(OpenSSLProbedBinariesSize(), 1U);
  EXPECT_EQ(openssl_sources_.at(4001), kLibSSL_3_Source);
  EXPECT_EQ(openssl_sources_.at(4002), kLibSSL_3_Source);
  EXPECT_EQ(openssl_sources_.at(4003), kLibSSL_3_Source);
}

TEST_F(UProbeManagerTest, PartialAttachFailureRollsBackAsymmetricProbesAndAllowsRetry) {
  // 1. Dynamic OpenSSL batch rollback: fail on probe_ret_SSL_read_syscall_fd_access (last mandatory
  // probe in kOpenSSLUProbes) after probe_entry_SSL_write / probe_ret_SSL_write /
  // probe_entry_SSL_read have already attached.
  InitManager(/*disable_go_tls_tracing*/ false, /*enable_http2_tracing*/ false);

  const std::filesystem::path bin_dir = rootfs_dir_ / "usr" / "bin";
  const std::filesystem::path lib_dir = rootfs_dir_ / "usr" / "lib";
  ASSERT_OK(fs::CreateDirectories(bin_dir));
  ASSERT_OK(fs::CreateDirectories(lib_dir));

  WriteMinimalELF64(bin_dir / "client", ELFIO::SHT_DYNSYM, "SSL_write", /*sym_addr*/ 0,
                    /*sym_size*/ 0, /*defined_in_text*/ false);
  WriteMinimalELF64(lib_dir / "libssl.so.3", ELFIO::SHT_DYNSYM, "SSL_write", /*sym_addr*/ 0x401000,
                    /*sym_size*/ 32, /*defined_in_text*/ true);
  WriteMinimalELF64(lib_dir / "libcrypto.so.3", ELFIO::SHT_DYNSYM, "OPENSSL_init_crypto",
                    /*sym_addr*/ 0x401000, /*sym_size*/ 32, /*defined_in_text*/ true);

  bcc_.FailOnProbeFn("probe_ret_SSL_read_syscall_fd_access");

  const std::vector<std::string> libs = {"/usr/lib/libssl.so.3", "/usr/lib/libcrypto.so.3"};
  const md::UPID upid1 = CreateFakeProcess(5001, 100, "/usr/bin/client", libs);
  DeployUProbes({upid1});

  // Zero probes remain attached after rollback, and libssl.so.3 is not cached as probed.
  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_THAT(bcc_.detached_probes(), SizeIs(3));
  EXPECT_EQ(OpenSSLProbedBinariesSize(), 0U);

  // Clear failure injection: a new PID mapping the same libssl.so.3 cleanly attaches all probes.
  bcc_.FailOnProbeFn("");
  bcc_.ClearAttachedProbes();
  const md::UPID upid2 = CreateFakeProcess(5002, 200, "/usr/bin/client", libs);
  DeployUProbes({upid1, upid2});
  EXPECT_THAT(bcc_.attached_probes(), SizeIs(ExpectedOpenSSLUProbeCount()));
  EXPECT_EQ(OpenSSLProbedBinariesSize(), 1U);

  // 2. Go TLS template batch rollback: fail on probe_return_tls_conn_write after
  // probe_entry_tls_conn_write has attached, ensuring zero orphan entry probes remain.
  const std::filesystem::path app_dir = rootfs_dir_ / "app";
  ASSERT_OK(fs::CreateDirectories(app_dir));
  const std::filesystem::path go_src = px::testing::BazelRunfilePath(
      "src/stirling/testing/demo_apps/go_grpc_tls_pl/server/golang_1_24_grpc_tls_server_binary");
  ASSERT_OK(fs::Copy(go_src, app_dir / "go_server"));

  bcc_.ClearAttachedProbes();
  bcc_.FailOnProbeFn("probe_return_tls_conn_write");

  const md::UPID go_upid = CreateFakeProcess(5003, 300, "/app/go_server");
  DeployUProbes({upid1, upid2, go_upid});

  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());
  EXPECT_THAT(bcc_.detached_probes(), Not(IsEmpty()));
  EXPECT_EQ(GoTLSProbedBinariesSize(), 0U);
}

TEST_F(UProbeManagerTest, CleanupPIDMapsRemovesGrpcCVersionsMapEntryOnExit) {
  InitManager(/*disable_go_tls_tracing*/ true, /*enable_http2_tracing*/ false);

  const std::filesystem::path bin_dir = rootfs_dir_ / "usr" / "bin";
  ASSERT_OK(fs::CreateDirectories(bin_dir));
  WriteMinimalELF64(bin_dir / "py_worker", ELFIO::SHT_DYNSYM, "main", /*sym_addr*/ 0x401000,
                    /*sym_size*/ 16, /*defined_in_text*/ true);

  const md::UPID upid1 = CreateFakeProcess(6001, 100, "/usr/bin/py_worker");
  const md::UPID upid2 = CreateFakeProcess(6002, 200, "/usr/bin/py_worker");
  DeployUProbes({upid1, upid2});

  SeedGrpcCVersion(6001, GRPC_C_V1_33_2);
  SeedGrpcCVersion(6002, GRPC_C_V1_33_2);
  ASSERT_TRUE(grpc_c_versions_.contains(6001));
  ASSERT_TRUE(grpc_c_versions_.contains(6002));

  // Simulate PID 6001 exiting while PID 6002 stays alive.
  DeployUProbes({upid2});

  EXPECT_FALSE(grpc_c_versions_.contains(6001));
  EXPECT_TRUE(grpc_c_versions_.contains(6002));
}

TEST_F(UProbeManagerTest, AllConfiguredSocketTracerUProbeFunctionsExistInBPFScript) {
  ASSERT_FALSE(socket_trace_bcc_script.empty());
  const std::vector<std::string> probe_fns = AllConfiguredUProbeFunctions();
  ASSERT_THAT(probe_fns, Not(IsEmpty()));
  for (const std::string& fn_name : probe_fns) {
    EXPECT_TRUE(absl::StrContains(socket_trace_bcc_script, absl::StrCat("int ", fn_name, "(")))
        << "Missing BPF uprobe entry-point definition in socket_trace_bcc_script: " << fn_name;
  }
}

TEST_F(UProbeManagerTest, MD5onFileHandlesEmptyAndUnmappableFilesWithoutLeakingFDs) {
  InitManager(/*disable_go_tls_tracing*/ true, /*enable_http2_tracing*/ false);

  auto count_open_fds = []() {
    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
      PX_UNUSED(entry);
      ++count;
    }
    return count;
  };

  const std::filesystem::path empty_file = tmp_dir_.path() / "empty.bin";
  { std::ofstream ofs(empty_file, std::ios::binary); }

  const std::filesystem::path hello_file = tmp_dir_.path() / "hello.bin";
  { std::ofstream(hello_file, std::ios::binary) << "abc"; }

  const size_t baseline_fds = count_open_fds();

  ASSERT_OK_AND_ASSIGN(const std::string empty_md5, MD5onFile(empty_file.string()));
  EXPECT_EQ(empty_md5, "d41d8cd98f00b204e9800998ecf8427e");

  ASSERT_OK_AND_ASSIGN(const std::string hello_md5, MD5onFile(hello_file.string()));
  EXPECT_EQ(hello_md5, "900150983cd24fb0d6963f7d28e17f72");

  // Opening a directory succeeds with O_RDONLY, while mmap() fails with MAP_FAILED (ENODEV/EINVAL).
  EXPECT_NOT_OK(MD5onFile(tmp_dir_.path().string()));

  EXPECT_EQ(count_open_fds(), baseline_fds);
}

namespace {

Status WaitForStdoutSubstr(SubProcess* proc, std::string_view marker, std::string* accum) {
  for (int i = 0; i < 200; ++i) {
    PX_RETURN_IF_ERROR(proc->Stdout(accum));
    if (absl::StrContains(*accum, marker)) {
      return Status::OK();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return error::DeadlineExceeded("Timed out waiting for '$0', got '$1'", marker, *accum);
}

StatusOr<md::UPID> MakeUPID(pid_t pid) {
  PX_ASSIGN_OR_RETURN(int64_t start_time, system::GetPIDStartTimeTicks(system::ProcPidPath(pid)));
  return md::UPID(/* asid */ 0U, static_cast<uint32_t>(pid), start_time);
}

std::vector<std::string> AttachedSymbols(const std::vector<bpf_tools::UProbeSpec>& specs) {
  std::vector<std::string> syms;
  syms.reserve(specs.size());
  for (const auto& s : specs) {
    syms.push_back(s.symbol);
  }
  return syms;
}

class UProbeManagerWolfSSLTest : public ::testing::Test {
 protected:
  void SetUp() override {
    FLAGS_stirling_trace_static_tls_binaries = true;
    uprobe_mgr_ = std::make_unique<UProbeManager>(&bcc_);
    uprobe_mgr_->Init(/*disable_go_tls_tracing*/ true, /*enable_http2_tracing*/ false,
                      /*disable_self_tracing*/ true);
  }

  void DeployBlocking(const absl::flat_hash_set<md::UPID>& upids) {
    std::thread t = uprobe_mgr_->RunDeployUProbesThread(upids);
    if (t.joinable()) {
      t.join();
    }
  }

  RecordingUProbeBCCWrapper bcc_;
  std::unique_ptr<UProbeManager> uprobe_mgr_;
};

TEST_F(UProbeManagerWolfSSLTest, AttachesWolfSSLUProbesToVersionedDynamicLibraryOnce) {
  const std::filesystem::path lib_src = px::testing::BazelRunfilePath(
      "src/stirling/source_connectors/socket_tracer/testing/wolfssl/libwolfssl.so");
  const std::filesystem::path app_path = px::testing::BazelRunfilePath(
      "src/stirling/source_connectors/socket_tracer/testing/wolfssl/wolfssl_dyn_app");

  ::px::testing::TempDir tmp_dir;
  const std::filesystem::path versioned_so = tmp_dir.path() / "libwolfssl.so.35";
  ASSERT_OK(fs::Copy(lib_src, versioned_so));

  SubProcess proc1;
  ASSERT_OK(proc1.Start({app_path.string(), "--mode=server", "--num_conns=0", "--wait_for_signal",
                         absl::StrCat("--dlopen_path=", versioned_so.string())}));
  std::string out1;
  ASSERT_OK(WaitForStdoutSubstr(&proc1, "READY ", &out1));
  ASSERT_OK_AND_ASSIGN(md::UPID upid1, MakeUPID(proc1.child_pid()));

  DeployBlocking({upid1});

  const auto syms = AttachedSymbols(bcc_.attached_probes());
  EXPECT_THAT(syms, Contains("wolfSSL_write"));
  EXPECT_THAT(syms, Contains("wolfSSL_read"));
  EXPECT_THAT(syms, Contains("wolfSSL_send"));
  EXPECT_THAT(syms, Contains("wolfSSL_recv"));
  EXPECT_THAT(syms, Contains("wolfSSL_write_ex"));
  EXPECT_THAT(syms, Contains("wolfSSL_read_ex"));
  EXPECT_THAT(syms, Contains("wolfSSL_set_fd"));
  EXPECT_THAT(syms, Contains("wolfSSL_free"));
  EXPECT_THAT(syms, Not(Contains("SSL_write")));

  // A second process mapping the same libwolfssl.so.35 should not re-attach uprobes or fall
  // through to static binary probing.
  bcc_.ClearAttachedProbes();
  SubProcess proc2;
  ASSERT_OK(proc2.Start({app_path.string(), "--mode=server", "--num_conns=0", "--wait_for_signal",
                         absl::StrCat("--dlopen_path=", versioned_so.string())}));
  std::string out2;
  ASSERT_OK(WaitForStdoutSubstr(&proc2, "READY ", &out2));
  ASSERT_OK_AND_ASSIGN(md::UPID upid2, MakeUPID(proc2.child_pid()));

  DeployBlocking({upid1, upid2});
  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());

  proc1.Signal(SIGUSR1);
  proc2.Signal(SIGUSR1);
  proc1.Wait();
  proc2.Wait();
}

TEST_F(UProbeManagerWolfSSLTest, StaticBinaryWithOpenSSLCompatProbesWolfSSLOnly) {
  // wolfssl_static_app statically links both wolfSSL_write and BoringSSL's SSL_write.
  // UProbeManager must attach only WolfSSL uprobes to prevent double-probing plaintext.
  const std::filesystem::path static_app = px::testing::BazelRunfilePath(
      "src/stirling/source_connectors/socket_tracer/testing/wolfssl/wolfssl_static_app");

  SubProcess proc1;
  ASSERT_OK(
      proc1.Start({static_app.string(), "--mode=server", "--num_conns=0", "--wait_for_signal"}));
  std::string out1;
  ASSERT_OK(WaitForStdoutSubstr(&proc1, "READY ", &out1));
  ASSERT_OK_AND_ASSIGN(md::UPID upid1, MakeUPID(proc1.child_pid()));

  DeployBlocking({upid1});

  const auto syms = AttachedSymbols(bcc_.attached_probes());
  EXPECT_THAT(syms, Contains("wolfSSL_write"));
  EXPECT_THAT(syms, Contains("wolfSSL_read"));
  EXPECT_THAT(syms, Contains("wolfSSL_set_fd"));
  EXPECT_THAT(syms, Contains("wolfSSL_free"));
  EXPECT_THAT(syms, Not(Contains("SSL_write")));
  EXPECT_THAT(syms, Not(Contains("SSL_read")));

  // A second process running the same static binary must not re-attach uprobes.
  bcc_.ClearAttachedProbes();
  SubProcess proc2;
  ASSERT_OK(
      proc2.Start({static_app.string(), "--mode=server", "--num_conns=0", "--wait_for_signal"}));
  std::string out2;
  ASSERT_OK(WaitForStdoutSubstr(&proc2, "READY ", &out2));
  ASSERT_OK_AND_ASSIGN(md::UPID upid2, MakeUPID(proc2.child_pid()));

  DeployBlocking({upid1, upid2});
  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());

  proc1.Signal(SIGUSR1);
  proc2.Signal(SIGUSR1);
  proc1.Wait();
  proc2.Wait();
}

TEST_F(UProbeManagerWolfSSLTest, NonTLSProcessAttachesZeroUProbes) {
  const std::filesystem::path app_path = px::testing::BazelRunfilePath(
      "src/stirling/source_connectors/socket_tracer/testing/wolfssl/wolfssl_dyn_app");

  // Start wolfssl_dyn_app with a long delay before dlopen so no TLS library is mapped yet.
  SubProcess proc;
  ASSERT_OK(
      proc.Start({app_path.string(), "--mode=server", "--num_conns=0", "--delay_dlopen_ms=60000"}));
  std::string out;
  ASSERT_OK(WaitForStdoutSubstr(&proc, "PRE_DLOPEN ", &out));
  ASSERT_OK_AND_ASSIGN(md::UPID upid, MakeUPID(proc.child_pid()));

  DeployBlocking({upid});
  EXPECT_THAT(bcc_.attached_probes(), IsEmpty());

  proc.Kill();
  proc.Wait();
}

}  // namespace
}  // namespace stirling
}  // namespace px
