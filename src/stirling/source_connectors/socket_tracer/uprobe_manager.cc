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
#include <openssl/md5.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "src/common/base/base.h"
#include "src/common/base/utils.h"
#include "src/common/exec/subprocess.h"
#include "src/common/fs/fs_wrapper.h"
#include "src/common/perf/tcmalloc.h"
#include "src/common/system/proc_pid_path.h"
#include "src/stirling/bpf_tools/macros.h"
#include "src/stirling/obj_tools/dwarf_reader.h"
#include "src/stirling/obj_tools/go_syms.h"
#include "src/stirling/source_connectors/socket_tracer/bcc_bpf_intf/symaddrs.h"
#include "src/stirling/utils/linux_headers.h"
#include "src/stirling/utils/proc_path_tools.h"

DEFINE_bool(stirling_rescan_for_dlopen, false,
            "If enabled, Stirling will use mmap tracing information to rescan binaries for delay "
            "loaded libraries like OpenSSL");
DEFINE_bool(stirling_enable_grpc_c_tracing,
            gflags::BoolFromEnv("STIRLING_ENABLE_GRPC_C_TRACING", false),
            "If true, enable gRPC tracing for C dynamic libraries used for python");
DEFINE_double(stirling_rescan_exp_backoff_factor, 2.0,
              "Exponential backoff factor used in decided how often to rescan binaries for "
              "dynamically loaded libraries");

DEFINE_string(
    stirling_uprobe_opt_out, "",
    "Comma separated list of binary filenames that should be excluded from uprobe attachment."
    "For a binary at path /path/to/binary, the filename would be binary");

namespace px {
namespace stirling {

using ::px::stirling::obj_tools::DwarfReader;
using ::px::stirling::obj_tools::ElfReader;
using ::px::system::GetKernelVersion;
using ::px::system::KernelVersion;
using ::px::system::KernelVersionOrder;
using ::px::system::ProcPidRootPath;

namespace {

bool ParseProcRootPath(std::string_view binary_str, pid_t* pid_out,
                       std::string* container_path_out) {
  std::string_view proc_prefix = FLAGS_proc_path;
  while (proc_prefix.size() > 1 && proc_prefix.back() == '/') {
    proc_prefix.remove_suffix(1);
  }
  if (absl::StartsWith(binary_str, proc_prefix) && binary_str.size() > proc_prefix.size() + 1 &&
      binary_str[proc_prefix.size()] == '/') {
    std::string_view rest = binary_str.substr(proc_prefix.size() + 1);
    const size_t slash = rest.find('/');
    if (slash != std::string_view::npos) {
      std::string_view pid_str = rest.substr(0, slash);
      std::string_view after_pid = rest.substr(slash);
      pid_t pid = -1;
      if (absl::SimpleAtoi(pid_str, &pid) && pid > 0 && absl::StartsWith(after_pid, "/root/")) {
        *pid_out = pid;
        *container_path_out = std::string(after_pid.substr(5));
        return true;
      }
    }
  }
  *pid_out = -1;
  *container_path_out = std::string(binary_str);
  return false;
}

std::string UnescapeMountInfoField(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 3 < raw.size() && raw[i + 1] >= '0' && raw[i + 1] <= '3' &&
        raw[i + 2] >= '0' && raw[i + 2] <= '7' && raw[i + 3] >= '0' && raw[i + 3] <= '7') {
      char ch = static_cast<char>(((raw[i + 1] - '0') << 6) | ((raw[i + 2] - '0') << 3) |
                                  (raw[i + 3] - '0'));
      out.push_back(ch);
      i += 3;
      continue;
    }
    out.push_back(raw[i]);
  }
  return out;
}

std::vector<std::string> SplitUnescaped(std::string_view s, char delim) {
  std::vector<std::string> parts;
  std::string cur;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      cur.push_back(s[++i]);
    } else if (s[i] == delim) {
      parts.push_back(std::move(cur));
      cur.clear();
    } else {
      cur.push_back(s[i]);
    }
  }
  parts.push_back(std::move(cur));
  return parts;
}

bool PathMatchesMountPoint(std::string_view path, std::string_view mount_point) {
  if (mount_point == "/") {
    return absl::StartsWith(path, "/");
  }
  if (!absl::StartsWith(path, mount_point)) {
    return false;
  }
  return path.size() == mount_point.size() || path[mount_point.size()] == '/';
}

bool IsKnownNonOverlayHostMinor(uint32_t dev_minor, bool mark_if_set = false) {
  static absl::Mutex mu(absl::kConstInit);
  static absl::flat_hash_set<uint32_t>* const known = new absl::flat_hash_set<uint32_t>();
  absl::MutexLock lock(&mu);
  if (mark_if_set) {
    known->insert(dev_minor);
    return true;
  }
  return known->contains(dev_minor);
}

bool TryResolveOverlayBackingStat(pid_t pid, uint32_t dev_minor, std::string_view target_path,
                                  struct stat* out_st, int depth = 0) {
  if (depth >= 4) {
    return false;
  }
  if (FLAGS_proc_path == "/proc" && IsKnownNonOverlayHostMinor(dev_minor)) {
    return false;
  }

  const std::filesystem::path mountinfo_path =
      (pid > 0) ? system::ProcPidPath(pid, "mountinfo")
                : (std::filesystem::path(FLAGS_proc_path) / "self" / "mountinfo");
  PX_ASSIGN_OR(const std::string content, px::ReadFileToString(mountinfo_path), return false);

  const std::string target_dev = absl::StrCat("0:", dev_minor);
  std::string best_root;
  std::string best_mount_point;
  std::string_view best_post;
  bool found_mount = false;

  for (std::string_view line : absl::StrSplit(content, '\n', absl::SkipWhitespace())) {
    const size_t sep = line.find(" - ");
    if (sep == std::string_view::npos) {
      continue;
    }
    std::vector<std::string_view> pre =
        absl::StrSplit(line.substr(0, sep), ' ', absl::SkipWhitespace());
    if (pre.size() < 5 || pre[2] != target_dev) {
      continue;
    }
    std::string mount_root = UnescapeMountInfoField(pre[3]);
    std::string mount_point = UnescapeMountInfoField(pre[4]);
    if (!PathMatchesMountPoint(target_path, mount_point)) {
      continue;
    }
    if (!found_mount || mount_point.size() >= best_mount_point.size()) {
      best_root = std::move(mount_root);
      best_mount_point = std::move(mount_point);
      best_post = line.substr(sep + 3);
      found_mount = true;
    }
  }

  if (!found_mount) {
    if (pid <= 0 && FLAGS_proc_path == "/proc") {
      IsKnownNonOverlayHostMinor(dev_minor, /*mark_if_set*/ true);
    }
    return false;
  }

  std::vector<std::string_view> post =
      absl::StrSplit(best_post, absl::MaxSplits(' ', 2), absl::SkipWhitespace());
  if (post.empty()) {
    return false;
  }
  if (post[0] != "overlay") {
    if (FLAGS_proc_path == "/proc" &&
        (post[0] == "btrfs" || (pid <= 0 && best_mount_point == "/"))) {
      IsKnownNonOverlayHostMinor(dev_minor, /*mark_if_set*/ true);
    }
    return false;
  }
  if (post.size() < 3) {
    return false;
  }

  std::string upperdir;
  std::vector<std::string> lowerdirs;
  // Note: super_opts in mountinfo use unescaped commas; extract raw substrings before unescaping
  // colons inside lowerdir.
  std::string_view super_opts = post[2];
  size_t opt_start = 0;
  while (opt_start <= super_opts.size()) {
    size_t opt_end = opt_start;
    while (opt_end < super_opts.size()) {
      if (super_opts[opt_end] == '\\' && opt_end + 1 < super_opts.size()) {
        opt_end += 2;
        continue;
      }
      if (super_opts[opt_end] == ',') {
        break;
      }
      ++opt_end;
    }
    std::string_view opt = super_opts.substr(opt_start, opt_end - opt_start);
    if (absl::StartsWith(opt, "upperdir=")) {
      upperdir = SplitUnescaped(opt.substr(9), ',')[0];
    } else if (absl::StartsWith(opt, "lowerdir=")) {
      lowerdirs = SplitUnescaped(opt.substr(9), ':');
    }
    opt_start = opt_end + 1;
  }

  std::string_view suffix = (best_mount_point == "/")
                                ? target_path.substr(1)
                                : (target_path.size() > best_mount_point.size()
                                       ? target_path.substr(best_mount_point.size() + 1)
                                       : std::string_view{});
  std::filesystem::path rel_in_ovl =
      (best_root == "/" || best_root.empty())
          ? std::filesystem::path(suffix)
          : (std::filesystem::path(best_root.substr(1)) / std::filesystem::path(suffix));

  std::vector<std::string> layers;
  layers.reserve(1 + lowerdirs.size());
  if (!upperdir.empty()) {
    layers.push_back(std::move(upperdir));
  }
  for (auto& l : lowerdirs) {
    if (!l.empty()) {
      layers.push_back(std::move(l));
    }
  }

  for (const std::string& layer : layers) {
    const std::filesystem::path cand_path = rel_in_ovl.empty()
                                                ? std::filesystem::path(layer)
                                                : (std::filesystem::path(layer) / rel_in_ovl);
    auto cand_st_or = fs::Stat(cand_path);
    if (cand_st_or.ok() && S_ISREG(cand_st_or.ValueOrDie().st_mode)) {
      struct stat cand_st = cand_st_or.ValueOrDie();
      if (major(cand_st.st_dev) == 0) {
        TryResolveOverlayBackingStat(-1, minor(cand_st.st_dev), cand_path.string(), &cand_st,
                                     depth + 1);
      }
      *out_st = cand_st;
      return true;
    }
    if (pid > 0) {
      const std::filesystem::path ns_cand_path = ProcPidRootPath(pid, cand_path);
      auto ns_st_or = fs::Stat(ns_cand_path);
      if (ns_st_or.ok() && S_ISREG(ns_st_or.ValueOrDie().st_mode)) {
        struct stat cand_st = ns_st_or.ValueOrDie();
        if (major(cand_st.st_dev) == 0) {
          TryResolveOverlayBackingStat(pid, minor(cand_st.st_dev), cand_path.string(), &cand_st,
                                       depth + 1);
        }
        *out_st = cand_st;
        return true;
      }
    }
  }

  return false;
}

class ScopedUProbeBatch {
 public:
  ScopedUProbeBatch(bpf_tools::BCCWrapper* bcc,
                    std::function<Status(const bpf_tools::UProbeSpec&)> attach_fn)
      : bcc_(bcc), attach_fn_(std::move(attach_fn)) {}

  ~ScopedUProbeBatch() {
    if (!committed_) {
      Rollback();
    }
  }

  Status Attach(const bpf_tools::UProbeSpec& spec) {
    Status s = attach_fn_(spec);
    if (s.ok()) {
      attached_.push_back(spec);
    }
    return s;
  }

  void Rollback() {
    for (auto it = attached_.rbegin(); it != attached_.rend(); ++it) {
      Status s = bcc_->DetachUProbe(*it);
      LOG_IF(WARNING, !s.ok()) << absl::Substitute("Failed to roll back uprobe $0: $1",
                                                   it->ToString(), s.msg());
    }
    attached_.clear();
  }

  void Commit() { committed_ = true; }
  int count() const { return static_cast<int>(attached_.size()); }

 private:
  bpf_tools::BCCWrapper* bcc_;
  std::function<Status(const bpf_tools::UProbeSpec&)> attach_fn_;
  std::vector<bpf_tools::UProbeSpec> attached_;
  bool committed_ = false;
};

}  // namespace

std::string ResolveBackingBinaryKey(const std::filesystem::path& binary,
                                    const system::ProcParser::MapEntry* map_entry) {
  const std::string binary_str = binary.string();
  PX_ASSIGN_OR(struct stat st, fs::Stat(binary), return binary_str);

  uint32_t dev_major = major(st.st_dev);
  uint32_t dev_minor = minor(st.st_dev);
  uint64_t ino = st.st_ino;

  pid_t parsed_pid = -1;
  std::string container_path;
  const bool is_proc_root = ParseProcRootPath(binary_str, &parsed_pid, &container_path);

  if (map_entry != nullptr && map_entry->inode != 0) {
    dev_major = map_entry->dev_major;
    dev_minor = map_entry->dev_minor;
    ino = map_entry->inode;
  } else if (is_proc_root) {
    std::vector<system::ProcParser::MapEntry> entries;
    if (system::ProcParser().ParseProcPIDMaps(parsed_pid, &entries).ok()) {
      const system::ProcParser::MapEntry* matched = nullptr;
      for (const auto& entry : entries) {
        if (entry.inode == 0 || entry.pathname != container_path) {
          continue;
        }
        matched = &entry;
        if (absl::StrContains(entry.permissions, "x")) {
          break;
        }
      }
      if (matched != nullptr) {
        dev_major = matched->dev_major;
        dev_minor = matched->dev_minor;
        ino = matched->inode;
      }
    }
  }

  // On Linux >= 6.5 (ovl_mmap backing_file) and nested overlay-on-overlay setups, /proc/<pid>/maps
  // reports an anonymous superblock (0:<minor>). When dev_major == 0, check mountinfo to unwrap
  // any overlayfs mount to its real lowerdir/upperdir backing file.
  if (dev_major == 0) {
    struct stat backing_st = {};
    if (TryResolveOverlayBackingStat(parsed_pid, dev_minor, container_path, &backing_st)) {
      dev_major = major(backing_st.st_dev);
      dev_minor = minor(backing_st.st_dev);
      ino = backing_st.st_ino;
      st = backing_st;
    }
  }

  return absl::StrCat(dev_major, ":", dev_minor, ":", ino, ":", st.st_size, ":", st.st_mtim.tv_sec,
                      ".", st.st_mtim.tv_nsec);
}

std::string ProbedBinaryKey(const std::filesystem::path& binary) {
  return ResolveBackingBinaryKey(binary, nullptr);
}

constexpr std::string_view kUprobeSkippedMessage =
    "binary filename '$0' contained in uprobe opt out list, skipping.";

UProbeManager::UProbeManager(bpf_tools::BCCWrapper* bcc) : bcc_(bcc) {
  proc_parser_ = std::make_unique<system::ProcParser>();
  auto opt_out_list = absl::StrSplit(FLAGS_stirling_uprobe_opt_out, ",", absl::SkipWhitespace());
  uprobe_opt_out_ = absl::flat_hash_set<std::string>(opt_out_list.begin(), opt_out_list.end());
}

void UProbeManager::Init(bool disable_go_tls_tracing, bool enable_http2_tracing,
                         bool disable_self_probing) {
  cfg_disable_go_tls_tracing_ = disable_go_tls_tracing;
  cfg_enable_http2_tracing_ = enable_http2_tracing;
  cfg_disable_self_probing_ = disable_self_probing;

  openssl_source_map_ = MapT<ssl_source_t>::Create(bcc_, "openssl_source_map");
  openssl_symaddrs_map_ = MapT<struct openssl_symaddrs_t>::Create(bcc_, "openssl_symaddrs_map");
  go_common_symaddrs_map_ =
      MapT<struct go_common_symaddrs_t>::Create(bcc_, "go_common_symaddrs_map");
  go_http2_symaddrs_map_ = MapT<struct go_http2_symaddrs_t>::Create(bcc_, "http2_symaddrs_map");
  go_tls_symaddrs_map_ = MapT<struct go_tls_symaddrs_t>::Create(bcc_, "go_tls_symaddrs_map");
  node_tlswrap_symaddrs_map_ =
      MapT<struct node_tlswrap_symaddrs_t>::Create(bcc_, "node_tlswrap_symaddrs_map");
  grpc_c_versions_map_ = MapT<uint64_t>::Create(bcc_, "grpc_c_versions");
  wolfssl_fd_map_ =
      WrappedBCCMap<struct wolfssl_fd_key_t, int32_t, /* user space managed */ false>::Create(
          bcc_, "wolfssl_fd_map");
}

void UProbeManager::NotifyMMapEvent(upid_t upid) {
  if (FLAGS_stirling_rescan_for_dlopen) {
    const std::lock_guard<std::mutex> lock(upids_with_mmap_mutex_);
    upids_with_mmap_.insert(upid);
  }
}

Status UProbeManager::LogAndAttachUProbe(const bpf_tools::UProbeSpec& spec) {
  auto s = bcc_->AttachUProbe(spec);
  if (!s.ok()) {
    monitor_.AppendProbeStatusRecord("socket_tracer", spec.probe_fn, s, spec.ToJSON());
  }
  return s;
}

StatusOr<int> UProbeManager::AttachUProbeTmpl(const ArrayView<UProbeTmpl>& probe_tmpls,
                                              const std::string& binary,
                                              obj_tools::ElfReader* elf_reader) {
  using bpf_tools::BPFProbeAttachType;

  ScopedUProbeBatch batch(bcc_,
                          [this](const bpf_tools::UProbeSpec& s) { return LogAndAttachUProbe(s); });
  for (const auto& tmpl : probe_tmpls) {
    bpf_tools::UProbeSpec spec = {binary,
                                  /*symbol*/ {},
                                  /*address*/ 0,    bpf_tools::UProbeSpec::kDefaultPID,
                                  tmpl.attach_type, std::string(tmpl.probe_fn)};

    StatusOr<std::vector<ElfReader::SymbolInfo>> symbol_infos_status =
        elf_reader->ListFuncSymbols(tmpl.symbol, tmpl.match_type);
    if (!symbol_infos_status.ok()) {
      VLOG(1) << absl::Substitute("Could not list symbols [error=$0]",
                                  symbol_infos_status.ToString());
      continue;
    }
    const std::vector<ElfReader::SymbolInfo>& symbol_infos = symbol_infos_status.ValueOrDie();

    for (const auto& symbol_info : symbol_infos) {
      switch (tmpl.attach_type) {
        case BPFProbeAttachType::kEntry:
        case BPFProbeAttachType::kReturn: {
          spec.symbol = symbol_info.name;
          PX_RETURN_IF_ERROR(batch.Attach(spec));
          break;
        }
        case BPFProbeAttachType::kReturnInsts: {
          // TODO(yzhao): The following code that produces multiple UProbeSpec objects cannot be
          // replaced by TransformGolangReturnProbe(), because LLVM and ELFIO defines conflicting
          // symbol: EI_MAG0 appears as enum in include/llvm/BinaryFormat/ELF.h [1] and
          // EI_MAG0 appears as a macro in elfio/elf_types.hpp [2]. And there are many other such
          // symbols as well.
          //
          // [1] https://llvm.org/doxygen/BinaryFormat_2ELF_8h_source.html
          // [2] https://github.com/eth-sri/debin/blob/master/cpp/elfio/elf_types.hpp
          PX_ASSIGN_OR_RETURN(std::vector<uint64_t> ret_inst_addrs,
                              elf_reader->FuncRetInstAddrs(symbol_info));
          for (const uint64_t& addr : ret_inst_addrs) {
            spec.attach_type = BPFProbeAttachType::kEntry;
            spec.address = addr;
            PX_RETURN_IF_ERROR(batch.Attach(spec));
          }
          break;
        }
        default:
          LOG(DFATAL) << "Invalid attach type in switch statement.";
      }
    }
  }
  batch.Commit();
  return batch.count();
}

Status UProbeManager::UpdateOpenSSLSymAddrs(obj_tools::RawFptrManager* fptr_manager,
                                            std::filesystem::path libcrypto_path, uint32_t pid) {
  PX_ASSIGN_OR_RETURN(struct openssl_symaddrs_t symaddrs,
                      OpenSSLSymAddrs(fptr_manager, libcrypto_path, pid));

  PX_RETURN_IF_ERROR(openssl_symaddrs_map_->SetValue(pid, symaddrs));

  return Status::OK();
}

StatusOr<struct go_common_symaddrs_t> UProbeManager::UpdateGoCommonSymAddrs(
    ElfReader* elf_reader, GoOffsetLocator* offset_locator, const std::vector<int32_t>& pids) {
  PX_ASSIGN_OR_RETURN(struct go_common_symaddrs_t symaddrs,
                      GoCommonSymAddrs(elf_reader, offset_locator));

  for (auto& pid : pids) {
    PX_RETURN_IF_ERROR(go_common_symaddrs_map_->SetValue(pid, symaddrs));
  }

  return symaddrs;
}

StatusOr<struct go_http2_symaddrs_t> UProbeManager::UpdateGoHTTP2SymAddrs(
    ElfReader* elf_reader, GoOffsetLocator* offset_locator, const std::vector<int32_t>& pids) {
  PX_ASSIGN_OR_RETURN(struct go_http2_symaddrs_t symaddrs,
                      GoHTTP2SymAddrs(elf_reader, offset_locator));

  for (auto& pid : pids) {
    PX_RETURN_IF_ERROR(go_http2_symaddrs_map_->SetValue(pid, symaddrs));
  }

  return symaddrs;
}

StatusOr<struct go_tls_symaddrs_t> UProbeManager::UpdateGoTLSSymAddrs(
    GoOffsetLocator* offset_locator, const std::vector<int32_t>& pids) {
  PX_ASSIGN_OR_RETURN(struct go_tls_symaddrs_t symaddrs, GoTLSSymAddrs(offset_locator));

  for (auto& pid : pids) {
    PX_RETURN_IF_ERROR(go_tls_symaddrs_map_->SetValue(pid, symaddrs));
  }

  return symaddrs;
}

StatusOr<struct node_tlswrap_symaddrs_t> UProbeManager::UpdateNodeTLSWrapSymAddrs(
    int32_t pid, const std::filesystem::path& node_exe, const SemVer& ver) {
  PX_ASSIGN_OR_RETURN(struct node_tlswrap_symaddrs_t symbol_offsets,
                      NodeTLSWrapSymAddrs(node_exe, ver));
  PX_RETURN_IF_ERROR(node_tlswrap_symaddrs_map_->SetValue(pid, symbol_offsets));
  return symbol_offsets;
}

enum class HostPathForPIDPathSearchType { kSearchTypeEndsWith, kSearchTypeContains };

struct ResolvedPIDLib {
  std::filesystem::path host_path;
  system::ProcParser::MapEntry map_entry;
};

std::vector<ResolvedPIDLib> MatchPIDLibsFromMaps(
    const std::vector<std::string_view>& lib_names, uint32_t pid,
    const std::vector<system::ProcParser::MapEntry>& map_entries,
    HostPathForPIDPathSearchType search_type) {
  std::vector<ResolvedPIDLib> resolved(lib_names.size());
  std::vector<bool> found_exec(lib_names.size(), false);

  for (const auto& [lib_idx, lib_name] : Enumerate(lib_names)) {
    for (const auto& entry : map_entries) {
      if (entry.pathname.empty()) {
        continue;
      }
      if (HostPathForPIDPathSearchType::kSearchTypeEndsWith == search_type) {
        if (!absl::EndsWith(entry.pathname, lib_name)) {
          continue;
        }
      } else if (HostPathForPIDPathSearchType::kSearchTypeContains == search_type) {
        if (!absl::StrContains(entry.pathname, lib_name)) {
          continue;
        }
      }

      const bool is_exec = absl::StrContains(entry.permissions, "x");
      if (resolved[lib_idx].host_path.empty() || (!found_exec[lib_idx] && is_exec)) {
        resolved[lib_idx].host_path = ProcPidRootPath(pid, entry.pathname);
        resolved[lib_idx].map_entry = entry;
        found_exec[lib_idx] = is_exec;
        if (is_exec && entry.inode != 0) {
          break;
        }
      }
    }
    if (!resolved[lib_idx].host_path.empty()) {
      VLOG(1) << absl::Substitute("Resolved lib $0 to $1", lib_name,
                                  resolved[lib_idx].host_path.string());
    }
  }
  return resolved;
}

StatusOr<std::vector<ResolvedPIDLib>> FindHostLibsForPID(
    const std::vector<std::string_view>& lib_names, uint32_t pid, system::ProcParser* proc_parser,
    HostPathForPIDPathSearchType search_type) {
  std::vector<system::ProcParser::MapEntry> map_entries;
  PX_RETURN_IF_ERROR(proc_parser->ParseProcPIDMaps(pid, &map_entries));
  return MatchPIDLibsFromMaps(lib_names, pid, map_entries, search_type);
}

enum class SSLSocketFDAccess {
  // Specifies that a connection's socket fd will be identified by accessing struct members
  // of the SSL struct exposed by OpenSSL's API when the SSL_write/SSL_read functions are called.
  kUserSpaceOffsets,
  // Specifies that a connection's socket fd will be identified based on the underlying syscall
  // (read, write, etc) while a user space tls function is on the stack.
  kNestedSyscall,
};

// SSLLibMatcher allows customizing the search of shared object files
// that need to be traced with the SSL_write and SSL_read uprobes.
// In dynamically linked cases, it's likely that there are two
// shared libraries (libssl and libcrypto). In constrast, statically
// linked cases are contained within the same binary.
struct SSLLibMatcher {
  std::string_view libssl;
  std::string_view libcrypto;
  HostPathForPIDPathSearchType search_type;
  SSLSocketFDAccess socket_fd_access;
};

constexpr char kLibSSL_1_1[] = "libssl.so.1.1";
constexpr char kLibSSL_3[] = "libssl.so.3";
constexpr char kLibPython[] = "libpython";
constexpr std::string_view kLibWolfSSL = "libwolfssl.so";

static constexpr const auto kLibSSLMatchers = MakeArray<SSLLibMatcher>({
    SSLLibMatcher{
        .libssl = kLibSSL_1_1,
        .libcrypto = "libcrypto.so.1.1",
        .search_type = HostPathForPIDPathSearchType::kSearchTypeEndsWith,
        .socket_fd_access = SSLSocketFDAccess::kNestedSyscall,
    },
    SSLLibMatcher{
        .libssl = kLibSSL_3,
        .libcrypto = "libcrypto.so.3",
        .search_type = HostPathForPIDPathSearchType::kSearchTypeEndsWith,
        .socket_fd_access = SSLSocketFDAccess::kNestedSyscall,
    },
    SSLLibMatcher{
        // This must match independent of python version and INSTSONAME suffix
        // (e.g. libpython3.10.so.0.1).
        .libssl = kLibPython,
        .libcrypto = kLibPython,
        .search_type = HostPathForPIDPathSearchType::kSearchTypeContains,
        .socket_fd_access = SSLSocketFDAccess::kNestedSyscall,
    },
    // non BIO native TLS applications cannot be probed by accessing the socket fd
    // within the underlying syscall.
    SSLLibMatcher{
        .libssl = kLibNettyTcnativePrefix,
        .libcrypto = kLibNettyTcnativePrefix,
        .search_type = HostPathForPIDPathSearchType::kSearchTypeContains,
        .socket_fd_access = SSLSocketFDAccess::kUserSpaceOffsets,
    },
});

ssl_source_t SSLSourceFromLib(std::string_view libssl) {
  if (libssl == kLibSSL_1_1) {
    return kLibSSL_1_1_Source;
  } else if (libssl == kLibSSL_3) {
    return kLibSSL_3_Source;
  } else if (libssl == kLibPython) {
    return kLibPythonSource;
  } else if (libssl == kLibNettyTcnativePrefix) {
    return kLibNettyTcnativeSource;
  }

  DCHECK(false) << "Unable to find matching ssl_source_t for library matcher: " << libssl;

  return kSSLUnspecified;
}

std::string ProbeFuncForSocketAccessMethod(std::string_view probe_fn,
                                           SSLSocketFDAccess socket_fd_access) {
  std::string probe_suffix = "";
  switch (socket_fd_access) {
    case SSLSocketFDAccess::kUserSpaceOffsets:
      break;
    case SSLSocketFDAccess::kNestedSyscall:
      probe_suffix = "_syscall_fd_access";
  }

  return absl::StrCat(probe_fn, probe_suffix);
}

// Return error if something unexpected occurs.
// Return 0 if nothing unexpected, but there is nothing to deploy (e.g. no OpenSSL detected).
StatusOr<int> UProbeManager::AttachOpenSSLUProbesOnDynamicLib(
    uint32_t pid, const std::vector<system::ProcParser::MapEntry>& map_entries, bool* matched_lib) {
  int uprobe_count = 0;
  for (auto ssl_library_match : kLibSSLMatchers) {
    const auto libssl = ssl_library_match.libssl;
    const auto libcrypto = ssl_library_match.libcrypto;

    const std::vector<std::string_view> lib_names = {libssl, libcrypto};
    const auto search_type = ssl_library_match.search_type;

    // Find paths to libssl.so and libcrypto.so for the pid, if they are in use (i.e. mapped).
    const std::vector<ResolvedPIDLib> resolved_libs =
        MatchPIDLibsFromMaps(lib_names, pid, map_entries, search_type);

    const std::filesystem::path& container_libssl = resolved_libs[0].host_path;
    const std::filesystem::path& container_libcrypto = resolved_libs[1].host_path;

    if ((container_libssl.empty() || container_libcrypto.empty())) {
      // Looks like this process doesn't have dynamic OpenSSL library installed, because it did not
      // map both of libssl.so.x.x & libcrypto.so.x.x or another compatible library.
      // Move on to the next possible SSL library. This is not an error.
      continue;
    }

    if (!fs::Exists(container_libssl)) {
      return error::Internal("libssl not found [path = $0]", container_libssl.string());
    }
    if (!fs::Exists(container_libcrypto)) {
      return error::Internal("libcrypto not found [path = $0]", container_libcrypto.string());
    }

    if (matched_lib != nullptr) {
      *matched_lib = true;
    }

    if (libssl == kLibNettyTcnativePrefix) {
      auto fptr_manager = std::make_unique<obj_tools::RawFptrManager>(container_libcrypto);

      PX_RETURN_IF_ERROR(UpdateOpenSSLSymAddrs(fptr_manager.get(), container_libcrypto, pid));
    }

    auto ssl_source = SSLSourceFromLib(libssl);
    // Optimistically update the SSL lib source for every PID mapping libssl (even if the .so
    // inode already had uprobes attached on an earlier PID), since the probes can trigger before
    // the BPF map is updated. This value is cleaned up when the upid terminates.
    PX_UNUSED(openssl_source_map_->SetValue(pid, ssl_source));

    // Only try probing .so files whose backing inode we haven't already set probes on.
    const std::string binary_key =
        ResolveBackingBinaryKey(container_libssl, &resolved_libs[0].map_entry);
    if (openssl_probed_binaries_.contains(binary_key)) {
      continue;
    }

    ScopedUProbeBatch batch(
        bcc_, [this](const bpf_tools::UProbeSpec& s) { return LogAndAttachUProbe(s); });
    for (auto spec : kOpenSSLUProbes) {
      spec.binary_path = container_libssl.string();
      spec.probe_fn =
          ProbeFuncForSocketAccessMethod(spec.probe_fn, ssl_library_match.socket_fd_access);

      PX_RETURN_IF_ERROR(batch.Attach(spec));
    }
    batch.Commit();
    uprobe_count += batch.count();
    openssl_probed_binaries_.insert(binary_key);
  }
  return uprobe_count;
}

StatusOr<int> UProbeManager::AttachWolfSSLUProbesOnDynamicLib(
    uint32_t pid, const std::vector<system::ProcParser::MapEntry>& map_entries, bool* matched_lib) {
  const std::vector<ResolvedPIDLib> resolved_libs = MatchPIDLibsFromMaps(
      {kLibWolfSSL}, pid, map_entries, HostPathForPIDPathSearchType::kSearchTypeContains);

  const std::filesystem::path& container_libwolfssl = resolved_libs[0].host_path;
  if (container_libwolfssl.empty()) {
    return 0;
  }

  if (!fs::Exists(container_libwolfssl)) {
    return error::Internal("libwolfssl not found [path = $0]", container_libwolfssl.string());
  }

  if (matched_lib != nullptr) {
    *matched_lib = true;
  }

  PX_UNUSED(openssl_source_map_->SetValue(pid, kLibWolfSSLSource));

  const std::string binary_key =
      ResolveBackingBinaryKey(container_libwolfssl, &resolved_libs[0].map_entry);
  if (wolfssl_probed_binaries_.contains(binary_key)) {
    return 0;
  }

  ScopedUProbeBatch batch(bcc_,
                          [this](const bpf_tools::UProbeSpec& s) { return LogAndAttachUProbe(s); });
  for (auto spec : kWolfSSLUProbes) {
    spec.binary_path = container_libwolfssl.string();
    PX_RETURN_IF_ERROR(batch.Attach(spec));
  }
  batch.Commit();
  wolfssl_probed_binaries_.insert(binary_key);
  return batch.count();
}

namespace {

StatusOr<SemVer> GetNodeVersion(pid_t node_pid, const std::filesystem::path& node_exe) {
  SubProcess node_version_proc(node_pid);
  PX_RETURN_IF_ERROR(node_version_proc.Start({node_exe.string(), "--version"}));
  // Wont check the exit code since we are only interested in the output.
  node_version_proc.Wait(/*close_pipe*/ false);

  std::string ver_str;
  // Wait subprocess to finish and then get stdout, to avoid race condition.
  PX_RETURN_IF_ERROR(node_version_proc.Stdout(&ver_str));
  PX_ASSIGN_OR_RETURN(SemVer ver, GetSemVer(ver_str));
  return ver;
}

}  // namespace

StatusOr<std::array<UProbeTmpl, 6>> UProbeManager::GetNodeOpensslUProbeTmpls(const SemVer& ver) {
  static const std::map<SemVer, std::array<UProbeTmpl, 6>> kNodeVersionUProbeTmpls = {
      {SemVer{12, 3, 1}, kNodeOpenSSLUProbeTmplsV12_3_1},
      {SemVer{15, 0, 0}, kNodeOpenSSLUProbeTmplsV15_0_0},
  };
  auto iter = Floor(kNodeVersionUProbeTmpls, ver);
  if (iter == kNodeVersionUProbeTmpls.end()) {
    return error::NotFound("The nodejs version cannot be older than 12.3.1, got '$0'",
                           ver.ToString());
  }
  return iter->second;
}

StatusOr<int> UProbeManager::AttachOpenSSLUProbesOnStaticBinary(
    const uint32_t pid, const std::filesystem::path& proc_exe) {
  const auto host_proc_exe = ProcPidRootPath(pid, proc_exe);
  if (!fs::Exists(host_proc_exe)) {
    return 0;
  }

  const std::string binary_key = ProbedBinaryKey(host_proc_exe);
  auto cached_it = static_tls_binaries_.find(binary_key);
  if (cached_it != static_tls_binaries_.end()) {
    if (cached_it->second) {
      PX_UNUSED(openssl_source_map_->SetValue(pid, kStaticallyLinkedSource));
    }
    return 0;
  }

  PX_ASSIGN_OR_RETURN(auto elf_reader, ElfReader::Create(host_proc_exe));

  // Check WolfSSL first: when WolfSSL is built with OpenSSL compatibility (--enable-opensslextra),
  // a static binary exports both wolfSSL_write and SSL_write (where SSL_write wraps wolfSSL_write).
  // Attaching only kWolfSSLUProbes avoids double-probing the same plaintext.
  auto wolfssl_syms_or =
      elf_reader->ListFuncSymbols("wolfSSL_write", obj_tools::SymbolMatchType::kExact);
  if (!wolfssl_syms_or.ok() && !error::IsNotFound(wolfssl_syms_or.status())) {
    return wolfssl_syms_or.status();
  }
  if (wolfssl_syms_or.ok() &&
      std::any_of(
          wolfssl_syms_or.ValueOrDie().begin(), wolfssl_syms_or.ValueOrDie().end(),
          [](const ElfReader::SymbolInfo& sym) { return sym.address != 0 && sym.size > 0; })) {
    int attached = 0;
    if (!wolfssl_probed_binaries_.contains(binary_key)) {
      ScopedUProbeBatch batch(
          bcc_, [this](const bpf_tools::UProbeSpec& s) { return LogAndAttachUProbe(s); });
      for (auto spec : kWolfSSLUProbes) {
        spec.binary_path = host_proc_exe.string();
        PX_RETURN_IF_ERROR(batch.Attach(spec));
      }
      batch.Commit();
      wolfssl_probed_binaries_.insert(binary_key);
      attached = batch.count();
    }
    static_tls_binaries_.emplace(binary_key, true);
    PX_UNUSED(openssl_source_map_->SetValue(pid, kStaticallyLinkedSource));
    return attached;
  }

  auto syms_or = elf_reader->ListFuncSymbols("SSL_write", obj_tools::SymbolMatchType::kExact);
  if (error::IsNotFound(syms_or.status())) {
    static_tls_binaries_.emplace(binary_key, false);
    return 0;
  }
  PX_RETURN_IF_ERROR(syms_or);

  // Ignore undefined dynamic import entries (SHN_UNDEF: address == 0 or size == 0), such as
  // executables dynamically linked against libssl that expose SSL_write in .dynsym.
  const bool has_defined_ssl_write = std::any_of(
      syms_or.ValueOrDie().begin(), syms_or.ValueOrDie().end(),
      [](const ElfReader::SymbolInfo& sym) { return sym.address != 0 && sym.size > 0; });
  if (!has_defined_ssl_write) {
    static_tls_binaries_.emplace(binary_key, false);
    return 0;
  }

  ScopedUProbeBatch batch(bcc_,
                          [this](const bpf_tools::UProbeSpec& s) { return LogAndAttachUProbe(s); });
  for (auto spec : kOpenSSLUProbes) {
    spec.binary_path = host_proc_exe.string();
    spec.probe_fn = absl::StrCat(spec.probe_fn, "_syscall_fd_access");
    PX_RETURN_IF_ERROR(batch.Attach(spec));
  }
  batch.Commit();
  openssl_probed_binaries_.insert(binary_key);
  static_tls_binaries_.emplace(binary_key, true);
  PX_UNUSED(openssl_source_map_->SetValue(pid, kStaticallyLinkedSource));
  return batch.count();
}

StatusOr<int> UProbeManager::AttachNodeJsOpenSSLUprobes(const uint32_t pid,
                                                        const std::filesystem::path& proc_exe,
                                                        bool* matched_node) {
  if (DetectApplication(proc_exe) != Application::kNode) {
    return 0;
  }
  if (matched_node != nullptr) {
    *matched_node = true;
  }

  const std::string exe_cmdline = proc_parser_->GetPIDCmdline(pid);
  const auto node_application_filepath = GetNodeApplicationFilename(exe_cmdline);
  if (node_application_filepath.has_value() &&
      uprobe_opt_out_.contains(node_application_filepath.value())) {
    VLOG(1) << absl::Substitute(kUprobeSkippedMessage, node_application_filepath.value());
    return 0;
  }
  const auto host_proc_exe = ProcPidRootPath(pid, proc_exe);
  if (!fs::Exists(host_proc_exe)) {
    return 0;
  }

  const std::string binary_key = ProbedBinaryKey(host_proc_exe);
  auto cached_it = nodejs_binaries_.find(binary_key);
  if (cached_it != nodejs_binaries_.end()) {
    PX_RETURN_IF_ERROR(node_tlswrap_symaddrs_map_->SetValue(pid, cached_it->second));
    PX_UNUSED(openssl_source_map_->SetValue(pid, kNodeJSSource));
    return 0;
  }

  PX_ASSIGN_OR_RETURN(const SemVer ver, GetNodeVersion(pid, proc_exe));
  PX_ASSIGN_OR_RETURN(const struct node_tlswrap_symaddrs_t symbol_offsets,
                      UpdateNodeTLSWrapSymAddrs(pid, host_proc_exe, ver));

  // Optimisitcally update the SSL lib source since the probes can trigger
  // before the BPF map is updated. This value is cleaned up when the upid is
  // terminated, so if attachment fails it will be deleted prior to the pid being
  // reused.
  PX_UNUSED(openssl_source_map_->SetValue(pid, kNodeJSSource));

  // These probes are attached on OpenSSL dynamic library (if present) as well.
  // Here they are attached on statically linked OpenSSL library (eg. for node).
  ScopedUProbeBatch openssl_batch(
      bcc_, [this](const bpf_tools::UProbeSpec& s) { return LogAndAttachUProbe(s); });
  for (auto spec : kOpenSSLUProbes) {
    spec.binary_path = host_proc_exe.string();
    PX_RETURN_IF_ERROR(openssl_batch.Attach(spec));
  }
  auto ssl_new_spec = kNodeOpenSSLNewUProbe;
  ssl_new_spec.binary_path = host_proc_exe.string();
  PX_RETURN_IF_ERROR(openssl_batch.Attach(ssl_new_spec));

  // These are node-specific probes.
  PX_ASSIGN_OR_RETURN(auto uprobe_tmpls, GetNodeOpensslUProbeTmpls(ver));
  PX_ASSIGN_OR_RETURN(auto elf_reader, ElfReader::Create(host_proc_exe));
  PX_ASSIGN_OR_RETURN(int count, AttachUProbeTmpl(uprobe_tmpls, host_proc_exe, elf_reader.get()));
  openssl_batch.Commit();

  nodejs_binaries_.emplace(binary_key, symbol_offsets);
  return openssl_batch.count() + count;
}

StatusOr<int> UProbeManager::AttachGoTLSUProbes(
    const std::string& binary, obj_tools::ElfReader* elf_reader, GoOffsetLocator* offset_locator,
    const std::vector<int32_t>& pids, std::optional<struct go_tls_symaddrs_t>* symaddrs_out) {
  // Step 1: Update BPF symbols_map on all new PIDs.
  StatusOr<struct go_tls_symaddrs_t> symaddrs_or = UpdateGoTLSSymAddrs(offset_locator, pids);
  if (!symaddrs_or.ok()) {
    // Doesn't appear to be a binary with the mandatory symbols.
    // Might not even be a golang binary.
    // Either way, not of interest to probe.
    return 0;
  }
  if (symaddrs_out != nullptr) {
    *symaddrs_out = symaddrs_or.ValueOrDie();
  }

  // Step 2: Deploy uprobes on all new binaries.
  const std::string binary_key = ProbedBinaryKey(binary);
  if (go_tls_probed_binaries_.contains(binary_key)) {
    // This is not a new binary, so nothing more to do.
    return 0;
  }
  PX_ASSIGN_OR_RETURN(int count, AttachUProbeTmpl(kGoTLSUProbeTmpls, binary, elf_reader));
  go_tls_probed_binaries_.insert(binary_key);
  return count;
}

StatusOr<int> UProbeManager::AttachGoHTTP2UProbes(
    const std::string& binary, obj_tools::ElfReader* elf_reader, GoOffsetLocator* offset_locator,
    const std::vector<int32_t>& pids, std::optional<struct go_http2_symaddrs_t>* symaddrs_out) {
  // Step 1: Update BPF symaddrs for this binary.
  StatusOr<struct go_http2_symaddrs_t> symaddrs_or =
      UpdateGoHTTP2SymAddrs(elf_reader, offset_locator, pids);
  if (!symaddrs_or.ok()) {
    return 0;
  }
  if (symaddrs_out != nullptr) {
    *symaddrs_out = symaddrs_or.ValueOrDie();
  }

  // Step 2: Deploy uprobes on all new binaries.
  const std::string binary_key = ProbedBinaryKey(binary);
  if (go_http2_probed_binaries_.contains(binary_key)) {
    // This is not a new binary, so nothing more to do.
    return 0;
  }
  PX_ASSIGN_OR_RETURN(int count, AttachUProbeTmpl(kHTTP2ProbeTmpls, binary, elf_reader));
  go_http2_probed_binaries_.insert(binary_key);
  return count;
}

namespace {

// Convert PID list from list of UPIDs to a map with key=binary name, value=PIDs
std::map<std::string, std::vector<int32_t>> ConvertPIDsListToMap(
    const absl::flat_hash_set<md::UPID>& upids) {
  const system::ProcParser proc_parser;

  // Convert to a map of binaries, with the upids that are instances of that binary.
  std::map<std::string, std::vector<int32_t>> pids;

  for (const auto& upid : upids) {
    // TODO(yzhao): Might need to check the start time.
    PX_ASSIGN_OR(const auto exe_path, proc_parser.GetExePath(upid.pid()), continue);
    const auto host_exe_path = ProcPidRootPath(upid.pid(), exe_path);

    if (!fs::Exists(host_exe_path)) {
      continue;
    }
    pids[host_exe_path.string()].push_back(upid.pid());
  }

  VLOG(1) << absl::Substitute("New PIDs count = $0", pids.size());

  return pids;
}

}  // namespace

std::thread UProbeManager::RunDeployUProbesThread(const absl::flat_hash_set<md::UPID>& upids) {
  // Increment before starting thread to avoid race in case thread starts late.
  // And, capture upids by *copy* in case this thread outlives the connector context
  // that passed in the const ref. of upids.
  ++num_deploy_uprobes_threads_;
  return std::thread([this, upids]() {
    DeployUProbes(upids);
    --num_deploy_uprobes_threads_;
  });
  return {};
}

void UProbeManager::CleanupPIDMaps(const absl::flat_hash_set<md::UPID>& deleted_upids) {
  if (deleted_upids.empty()) {
    return;
  }
  absl::flat_hash_set<uint64_t> deleted_tgids;
  for (const auto& pid : deleted_upids) {
    deleted_tgids.insert(pid.pid());
    PX_UNUSED(openssl_source_map_->RemoveValue(pid.pid()));
    PX_UNUSED(openssl_symaddrs_map_->RemoveValue(pid.pid()));
    PX_UNUSED(go_common_symaddrs_map_->RemoveValue(pid.pid()));
    PX_UNUSED(go_tls_symaddrs_map_->RemoveValue(pid.pid()));
    PX_UNUSED(go_http2_symaddrs_map_->RemoveValue(pid.pid()));
    PX_UNUSED(node_tlswrap_symaddrs_map_->RemoveValue(pid.pid()));
    if (grpc_c_versions_map_ != nullptr) {
      PX_UNUSED(grpc_c_versions_map_->RemoveValue(pid.pid()));
    }
  }
  if (!wolfssl_probed_binaries_.empty() && wolfssl_fd_map_ != nullptr) {
    for (const auto& [key, _] : wolfssl_fd_map_->GetTableOffline(/*clear_table*/ false)) {
      if (deleted_tgids.contains(key.tgid)) {
        PX_UNUSED(wolfssl_fd_map_->RemoveValue(key));
      }
    }
  }
}

int UProbeManager::DeployOpenSSLUProbes(const absl::flat_hash_set<md::UPID>& pids) {
  int uprobe_count = 0;

  // TODO(yzhao): Change to use ConvertPIDsListToMap() to avoid processing the same executable
  // multiple times for different processes.
  for (const auto& pid : pids) {
    if (cfg_disable_self_probing_ && pid.pid() == static_cast<uint32_t>(getpid())) {
      continue;
    }

    PX_ASSIGN_OR(const auto exe_path, proc_parser_->GetExePath(pid.pid()), continue);

    if (uprobe_opt_out_.contains(exe_path.filename().string())) {
      VLOG(1) << absl::Substitute(kUprobeSkippedMessage, exe_path.string());
      continue;
    }

    bool matched_dynamic_lib = false;
    StatusOr<int> dyn_count_or = 0;
    StatusOr<int> wolfssl_count_or = 0;
    std::vector<system::ProcParser::MapEntry> map_entries;
    Status maps_status = proc_parser_->ParseProcPIDMaps(pid.pid(), &map_entries);
    if (!maps_status.ok()) {
      dyn_count_or = maps_status;
      wolfssl_count_or = maps_status;
      monitor_.AppendSourceStatusRecord("socket_tracer", maps_status, "ParseProcPIDMaps");
      VLOG(1) << absl::Substitute("Reading /proc/$0/maps failed: $1", pid.pid(),
                                  maps_status.ToString());
    } else {
      dyn_count_or = AttachOpenSSLUProbesOnDynamicLib(pid.pid(), map_entries, &matched_dynamic_lib);
      if (dyn_count_or.ok()) {
        uprobe_count += dyn_count_or.ValueOrDie();
        VLOG(1) << absl::Substitute(
            "Attaching OpenSSL uprobes on dynamic library succeeded for PID $0: $1 probes",
            pid.pid(), dyn_count_or.ValueOrDie());
      } else {
        monitor_.AppendSourceStatusRecord("socket_tracer", dyn_count_or.status(),
                                          "AttachOpenSSLUprobesOnDynamicLib");
        VLOG(1) << absl::Substitute(
            "Attaching OpenSSL uprobes on dynamic library failed for PID $0: $1", pid.pid(),
            dyn_count_or.ToString());
      }

      wolfssl_count_or =
          AttachWolfSSLUProbesOnDynamicLib(pid.pid(), map_entries, &matched_dynamic_lib);
      if (wolfssl_count_or.ok()) {
        uprobe_count += wolfssl_count_or.ValueOrDie();
        VLOG(1) << absl::Substitute(
            "Attaching WolfSSL uprobes on dynamic library succeeded for PID $0: $1 probes",
            pid.pid(), wolfssl_count_or.ValueOrDie());
      } else {
        monitor_.AppendSourceStatusRecord("socket_tracer", wolfssl_count_or.status(),
                                          "AttachWolfSSLUprobesOnDynamicLib");
        VLOG(1) << absl::Substitute(
            "Attaching WolfSSL uprobes on dynamic library failed for PID $0: $1", pid.pid(),
            wolfssl_count_or.ToString());
      }
    }

    bool matched_nodejs = false;
    auto node_count_or = AttachNodeJsOpenSSLUprobes(pid.pid(), exe_path, &matched_nodejs);
    if (node_count_or.ok()) {
      uprobe_count += node_count_or.ValueOrDie();
      VLOG(1) << absl::Substitute(
          "Attaching OpenSSL uprobes on NodeJS (statically linked OpenSSL) succeeded for "
          "PID $0: $1 probes",
          pid.pid(), node_count_or.ValueOrDie());
    } else {
      monitor_.AppendSourceStatusRecord("socket_tracer", node_count_or.status(),
                                        "AttachNodeJsOpenSSLUprobes");
      VLOG(1) << absl::Substitute(
          "Attaching OpenSSL uprobes on NodeJS (statically linked OpenSSL) failed for "
          "PID $0: $1",
          pid.pid(), node_count_or.ToString());
    }

    // Attach uprobes to statically linked applications only if no dynamic or NodeJS TLS matched.
    if (FLAGS_stirling_trace_static_tls_binaries && !matched_dynamic_lib && !matched_nodejs &&
        dyn_count_or.ok() && wolfssl_count_or.ok() && node_count_or.ok()) {
      auto static_count_or = AttachOpenSSLUProbesOnStaticBinary(pid.pid(), exe_path);

      if (static_count_or.ok()) {
        uprobe_count += static_count_or.ValueOrDie();
        if (static_count_or.ValueOrDie() > 0) {
          VLOG(1) << absl::Substitute(
              "Attaching TLS uprobes on executable statically linked TLS library "
              "succeeded for PID $0: $1 probes",
              pid.pid(), static_count_or.ValueOrDie());
        }
      } else {
        monitor_.AppendSourceStatusRecord("socket_tracer", static_count_or.status(),
                                          "AttachOpenSSLUprobesStaticBinary");
        VLOG(1) << absl::Substitute(
            "Attaching TLS uprobes on executable statically linked TLS library failed "
            "for PID $0: $1",
            pid.pid(), static_count_or.ToString());
      }
    }
  }

  return uprobe_count;
}

StatusOr<std::string> UProbeManager::MD5onFile(const std::string& file) {
  // Implementation based on
  // https://stackoverflow.com/questions/1220046/how-to-get-the-md5-hash-of-a-file-in-c
  unsigned char md5_hash[MD5_DIGEST_LENGTH] = {0};
  int file_descript = open(file.c_str(), O_RDONLY);
  if (-1 == file_descript) {
    return error::Internal(absl::Substitute(
        "Failed to get the MD5 hash of file $0 because of open failure. errno $1.", file, errno));
  }
  DEFER(close(file_descript));

  struct stat statbuf;
  if (-1 == fstat(file_descript, &statbuf) || statbuf.st_size < 0) {
    return error::Internal(absl::Substitute(
        "Failed to get the MD5 hash of file $0 because of stat failure. errno $1.", file, errno));
  }
  const uint64_t file_size = static_cast<uint64_t>(statbuf.st_size);

  if (file_size == 0) {
    MD5(nullptr, 0, md5_hash);
  } else {
    void* mapped_file_buffer =
        mmap(/*addr*/ nullptr, file_size, PROT_READ, MAP_SHARED, file_descript, /*offset*/ 0);
    if (MAP_FAILED == mapped_file_buffer) {
      return error::Internal(absl::Substitute(
          "Failed to map area to store file $0 that needs hashing. errno $1.", file, errno));
    }
    DEFER(munmap(mapped_file_buffer, file_size));

    // This can't fail, it always returns the pointer to the hash value (3rd argument).
    MD5(static_cast<const unsigned char*>(mapped_file_buffer), file_size, md5_hash);
  }

  std::basic_string_view<char> md5_hash_str_view{reinterpret_cast<char*>(md5_hash),
                                                 MD5_DIGEST_LENGTH};
  std::string hash_str =
      absl::AsciiStrToLower(BytesToString<bytes_format::HexCompact>(md5_hash_str_view));

  return hash_str;
}

StatusOr<int> UProbeManager::AttachGrpcCUProbesOnDynamicPythonLib(uint32_t pid) {
  // grpc-c libraries that are used by python normally have this prefix,
  // I have not seen a case where it's not used.
  static constexpr std::string_view kGrpcCPythonLibPrefix = "cygrpc.cpython";
  const std::vector<std::string_view> lib_names = {kGrpcCPythonLibPrefix};

  // Find path to grpc-c shared object, if it's used (i.e. mapped).
  PX_ASSIGN_OR_RETURN(const std::vector<ResolvedPIDLib> resolved_libs,
                      FindHostLibsForPID(lib_names, pid, proc_parser_.get(),
                                         HostPathForPIDPathSearchType::kSearchTypeContains));

  const std::filesystem::path& container_libgrpcc = resolved_libs[0].host_path;

  if (container_libgrpcc.empty()) {
    // Looks like this process doesn't have dynamic grpc-c library mapped.
    return 0;
  }

  if (!fs::Exists(container_libgrpcc)) {
    return error::Internal("grpc-c library not found [path=$0 pid=$1]", container_libgrpcc.string(),
                           pid);
  }

  // Only try probing .so files whose backing inode we haven't already set probes on.
  const std::string binary_key =
      ResolveBackingBinaryKey(container_libgrpcc, &resolved_libs[0].map_entry);
  auto cached_it = grpc_c_probed_binaries_.find(binary_key);
  if (cached_it != grpc_c_probed_binaries_.end()) {
    PX_RETURN_IF_ERROR(grpc_c_versions_map_->SetValue(pid, cached_it->second));
    return 0;
  }

  // Calculate MD5 hash of the grpc-c library to know which version it is.
  // For further explanation see the definition of kGrpcCMD5HashToVersion.
  PX_ASSIGN_OR_RETURN(const std::string hash_str, MD5onFile(container_libgrpcc.string()));
  VLOG(1) << absl::Substitute("Found MD5 hash $0 of library $1 for pid=$2", hash_str,
                              container_libgrpcc.string(), pid);

  // Find the version of the library by its MD5 hash.
  auto iter = kGrpcCMD5HashToVersion.find(hash_str);
  if (iter == kGrpcCMD5HashToVersion.end()) {
    return error::Unimplemented("Unknown MD5 hash $0 of library $1 and pid=$2.", hash_str,
                                container_libgrpcc.string(), pid);
  }
  const enum grpc_c_version_t version = iter->second;
  VLOG(1) << absl::Substitute("Updating gRPC-C version of pid $0 to $1", pid,
                              magic_enum::enum_name(version));

  PX_RETURN_IF_ERROR(grpc_c_versions_map_->SetValue(pid, version));

  // Attach the needed probes.
  // This currently works only for non-stripped versions of the shared object.
  VLOG(1) << absl::Substitute("Attaching GRPC-C uprobes to $0 for pid $1",
                              container_libgrpcc.string(), pid);
  ScopedUProbeBatch batch(bcc_,
                          [this](const bpf_tools::UProbeSpec& s) { return bcc_->AttachUProbe(s); });
  for (auto spec : kGrpcCUProbes) {
    spec.binary_path = container_libgrpcc.string();
    auto return_value = batch.Attach(spec);
    if (!return_value.ok()) {
      LOG(WARNING) << absl::Substitute("Failed to attach gRPC-C probe $0 to pid $1 and file $2",
                                       spec.symbol, pid, container_libgrpcc.string());
      PX_UNUSED(grpc_c_versions_map_->RemoveValue(pid));
      return return_value;
    }
  }
  bool attached_data_parser_parse_probe = false;
  for (auto spec : kGrpcCDataParserParseUProbes) {
    spec.binary_path = container_libgrpcc.string();
    auto return_value = batch.Attach(spec);
    if (return_value.ok()) {
      attached_data_parser_parse_probe = true;
      break;
    }
  }
  if (!attached_data_parser_parse_probe) {
    PX_UNUSED(grpc_c_versions_map_->RemoveValue(pid));
    return error::Internal("Failed to attach a data parser parse probe, pid=$0.", pid);
  }
  batch.Commit();

  grpc_c_probed_binaries_.emplace(binary_key, version);

  VLOG(1) << absl::Substitute("Successfully attached $0 gRPC-C probes to pid $1",
                              kGrpcCUProbes.size(), pid);

  return batch.count();
}

int UProbeManager::DeployGrpcCUProbes(const absl::flat_hash_set<md::UPID>& pids) {
  int uprobe_count = 0;
  for (const auto& pid : pids) {
    if (cfg_disable_self_probing_ && pid.pid() == static_cast<uint32_t>(getpid())) {
      continue;
    }

    auto count_or = AttachGrpcCUProbesOnDynamicPythonLib(pid.pid());
    if (!count_or.ok()) {
      VLOG(1) << absl::Substitute(
          "Attaching gRPC-C uprobes on dynamic python library failed for PID $0: $1", pid.pid(),
          count_or.ToString());
      continue;
    }

    uprobe_count += count_or.ValueOrDie();
    VLOG(1) << absl::Substitute(
        "Attaching gRPC-C uprobes on dynamic python library succeeded for PID $0: $1 probes",
        pid.pid(), count_or.ValueOrDie());
  }

  return uprobe_count;
}

int UProbeManager::DeployGoUProbes(const absl::flat_hash_set<md::UPID>& pids) {
  int uprobe_count = 0;

  static int32_t kPID = getpid();

  for (const auto& [binary, pid_vec] : ConvertPIDsListToMap(pids)) {
    std::filesystem::path binary_path(binary);
    auto binary_filepath = binary_path.filename().string();
    if (uprobe_opt_out_.contains(binary_filepath)) {
      VLOG(1) << absl::Substitute(kUprobeSkippedMessage, binary_filepath);
      continue;
    }

    if (cfg_disable_self_probing_) {
      // Don't try to attach uprobes to self.
      // This speeds up stirling_wrapper initialization significantly.
      if (pid_vec.size() == 1 && pid_vec[0] == kPID) {
        continue;
      }
    }

    if (!fs::Exists(binary_path)) {
      continue;
    }

    // Deduplicate scanned binaries by underlying inode ("<st_dev>:<st_ino>") rather than the
    // PID-specific "/proc/<pid>/root/..." path string. If the inode was already scanned, skip ELF
    // and DWARF parsing while still populating per-PID Go symaddr maps for traceable Go binaries.
    const std::string binary_key = ProbedBinaryKey(binary_path);
    auto scanned_it = scanned_binaries_.find(binary_key);
    if (scanned_it != scanned_binaries_.end()) {
      const ScannedGoBinary& cached = scanned_it->second;
      if (cached.traceable) {
        for (int32_t pid : pid_vec) {
          PX_UNUSED(go_common_symaddrs_map_->SetValue(pid, cached.common));
          if (cached.tls.has_value()) {
            PX_UNUSED(go_tls_symaddrs_map_->SetValue(pid, cached.tls.value()));
          }
          if (cached.http2.has_value()) {
            PX_UNUSED(go_http2_symaddrs_map_->SetValue(pid, cached.http2.value()));
          }
        }
      }
      continue;
    }

    // Read binary's symbols.
    StatusOr<std::unique_ptr<ElfReader>> elf_reader_status = ElfReader::Create(binary);
    if (!elf_reader_status.ok()) {
      LOG(WARNING) << absl::Substitute(
          "Cannot analyze binary $0 for uprobe deployment. "
          "If file is under /var/lib, container may have terminated. "
          "Message = $1",
          binary, elf_reader_status.msg());
      continue;
    }
    std::unique_ptr<ElfReader> elf_reader = elf_reader_status.ConsumeValueOrDie();

    // Avoid going past this point if not a golang program.
    // The DwarfReader is memory intensive, and the remaining probes are Golang specific.
    if (!IsGoExecutable(elf_reader.get())) {
      scanned_binaries_.emplace(binary_key, ScannedGoBinary{.traceable = false});
      continue;
    }

    StatusOr<std::unique_ptr<DwarfReader>> dwarf_reader_status =
        DwarfReader::CreateIndexingAll(binary);
    if (!dwarf_reader_status.ok()) {
      if (fs::Exists(binary_path)) {
        scanned_binaries_.emplace(binary_key, ScannedGoBinary{.traceable = false});
      }
      VLOG(1) << absl::Substitute(
          "Failed to get binary $0 debug symbols. Cannot deploy uprobes. "
          "Message = $1",
          binary, dwarf_reader_status.msg());
      continue;
    }

    auto build_info_s = ReadGoBuildInfo(elf_reader.get());
    obj_tools::BuildInfo build_info;
    std::string go_version;
    if (build_info_s.ok()) {
      auto& build_info_pair = build_info_s.ValueOrDie();
      go_version = build_info_pair.first;
      build_info = std::move(build_info_pair.second);
    } else {
      if (fs::Exists(binary_path)) {
        scanned_binaries_.emplace(binary_key, ScannedGoBinary{.traceable = false});
      }
      VLOG(1) << absl::Substitute("Failed to read build info from binary $0. Message = $1", binary,
                                  build_info_s.status().msg());

      continue;
    }

    std::unique_ptr<DwarfReader> dwarf_reader = dwarf_reader_status.ConsumeValueOrDie();

    // TODO(ddelnano): The struct and function offsets will be populated by the
    // next set of changes.
    StructOffsetMap struct_offsets;
    FunctionArgMap function_offsets;
    std::unique_ptr<GoOffsetLocator> offset_locator = std::make_unique<GoOffsetLocator>(
        dwarf_reader.get(), struct_offsets, function_offsets, build_info, go_version);
    StatusOr<struct go_common_symaddrs_t> common_symaddrs_or =
        UpdateGoCommonSymAddrs(elf_reader.get(), offset_locator.get(), pid_vec);
    if (!common_symaddrs_or.ok()) {
      if (fs::Exists(binary_path)) {
        scanned_binaries_.emplace(binary_key, ScannedGoBinary{.traceable = false});
      }
      VLOG(1) << absl::Substitute(
          "Golang binary $0 does not have the mandatory symbols (e.g. TCPConn).", binary);
      continue;
    }

    ScannedGoBinary cached_entry;
    cached_entry.traceable = true;
    cached_entry.common = common_symaddrs_or.ValueOrDie();
    bool attach_failed = false;

    // GoTLS Probes.
    if (!cfg_disable_go_tls_tracing_) {
      VLOG(1) << absl::Substitute("Attempting to attach Go TLS uprobes to binary $0", binary);
      StatusOr<int> attach_status = AttachGoTLSUProbes(
          binary, elf_reader.get(), offset_locator.get(), pid_vec, &cached_entry.tls);
      if (!attach_status.ok()) {
        attach_failed = true;
        monitor_.AppendSourceStatusRecord("socket_tracer", attach_status.status(),
                                          "AttachGoTLSUProbes");
        LOG_FIRST_N(WARNING, 10) << absl::Substitute("Failed to attach GoTLS Uprobes to $0: $1",
                                                     binary, attach_status.ToString());
      } else {
        uprobe_count += attach_status.ValueOrDie();
      }
    }

    // Go HTTP2 Probes.
    if (!cfg_disable_go_tls_tracing_ && cfg_enable_http2_tracing_) {
      StatusOr<int> attach_status = AttachGoHTTP2UProbes(
          binary, elf_reader.get(), offset_locator.get(), pid_vec, &cached_entry.http2);
      if (!attach_status.ok()) {
        attach_failed = true;
        monitor_.AppendSourceStatusRecord("socket_tracer", attach_status.status(),
                                          "AttachGoHTTP2UProbes");
        LOG_FIRST_N(WARNING, 10) << absl::Substitute("Failed to attach HTTP2 Uprobes to $0: $1",
                                                     binary, attach_status.ToString());
      } else {
        uprobe_count += attach_status.ValueOrDie();
      }
    }

    if (!attach_failed) {
      scanned_binaries_.emplace(binary_key, std::move(cached_entry));
    }
  }

  return uprobe_count;
}

absl::flat_hash_set<md::UPID> UProbeManager::PIDsToRescanForUProbes() {
  // Count number of calls to this function.
  ++rescan_counter_;

  // Get the ASID, using an entry from proc_tracker.
  if (proc_tracker_.upids().empty()) {
    return {};
  }
  uint32_t asid = proc_tracker_.upids().begin()->asid();

  absl::flat_hash_set<upid_t> upids_with_mmap_snapshot;
  {
    const std::lock_guard<std::mutex> lock(upids_with_mmap_mutex_);
    upids_with_mmap_snapshot.swap(upids_with_mmap_);
  }

  absl::flat_hash_set<md::UPID> upids_to_rescan;
  for (const auto& pid : upids_with_mmap_snapshot) {
    md::UPID upid(asid, pid.pid, pid.start_time_ticks);

    if (proc_tracker_.upids().contains(upid) && !proc_tracker_.new_upids().contains(upid)) {
      // Filter out upids_to_rescan based on a backoff that is tracked per UPID.
      // Each UPID has a modulus, which defines the periodicity at which it can rescan.
      // This periodicity is used in a modulo operation, hence the term modulus.
      constexpr int kInitialModulus = 1;
      constexpr int kMaximumModulus = 1 << 12;
      const double kBackoffFactor = FLAGS_stirling_rescan_exp_backoff_factor;

      auto [iter, success] = backoff_map_.emplace(upid, kInitialModulus);
      int& modulus = iter->second;
      DCHECK_NE(modulus, 0) << success;

      // Each PID has a backoff period that exponentially grows since the last attempted rescan.
      // The simple version would be:
      //   if (rescan_counter_ % modulus  == 0)
      // But this could cause a bunch of pids to be added to the rescan list in the same iteration.
      // Jitter this by comparing to the modulus to the pid:
      //   if ((rescan_counter_ % modulus) == (upid.pid() % modulus))
      if ((rescan_counter_ % modulus) == static_cast<int>(upid.pid() % modulus)) {
        upids_to_rescan.insert(upid);

        // Increase backoff period according to an exponential back-off.
        modulus = std::min(static_cast<int>(modulus * kBackoffFactor), kMaximumModulus);
      }
    }
  }

  return upids_to_rescan;
}

bool KernelVersionAllowsGRPCCTracing() {
  constexpr KernelVersion kKernelVersion5_3 = {5, 3, 0};
  auto kernel_version_or = GetKernelVersion();
  if (kernel_version_or.ok()) {
    auto kernel_version = kernel_version_or.ValueOrDie();
    auto order = CompareKernelVersions(kernel_version, kKernelVersion5_3);
    return order == KernelVersionOrder::kSame || order == KernelVersionOrder::kNewer;
  }
  return false;
}

void UProbeManager::DeployUProbes(const absl::flat_hash_set<md::UPID>& pids) {
  const std::lock_guard<std::mutex> lock(deploy_uprobes_mutex_);

  proc_tracker_.Update(pids);

  // Before deploying new probes, clean-up map entries for old processes that are now dead.
  CleanupPIDMaps(proc_tracker_.deleted_upids());

  int uprobe_count = 0;

  uprobe_count += DeployOpenSSLUProbes(proc_tracker_.new_upids());

  if (FLAGS_stirling_enable_grpc_c_tracing && KernelVersionAllowsGRPCCTracing()) {
    uprobe_count += DeployGrpcCUProbes(proc_tracker_.new_upids());
  }

  if (FLAGS_stirling_rescan_for_dlopen) {
    auto pids_to_rescan_for_uprobes = PIDsToRescanForUProbes();
    uprobe_count += DeployOpenSSLUProbes(pids_to_rescan_for_uprobes);
    if (FLAGS_stirling_enable_grpc_c_tracing && KernelVersionAllowsGRPCCTracing()) {
      uprobe_count += DeployGrpcCUProbes(pids_to_rescan_for_uprobes);
    }
  }

  uprobe_count += DeployGoUProbes(proc_tracker_.new_upids());

  if (uprobe_count > 0) {
    LOG(INFO) << absl::Substitute("Number of uprobes deployed = $0", uprobe_count);
    px::ReleaseFreeMemory();
  }
}

}  // namespace stirling
}  // namespace px
