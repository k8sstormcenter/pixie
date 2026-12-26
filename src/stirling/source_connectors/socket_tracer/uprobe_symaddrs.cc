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

#include "src/stirling/source_connectors/socket_tracer/uprobe_symaddrs.h"
#include <dlfcn.h>
#include <openssl/sha.h>
#include <rapidjson/error/en.h>
#include <rapidjson/istreamwrapper.h>
#include <rapidjson/reader.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <absl/strings/ascii.h>
#include <absl/strings/escaping.h>
#include <absl/strings/match.h>
#include <absl/strings/str_join.h>
#include <absl/strings/str_split.h>
#include <absl/strings/strip.h>
#include <absl/synchronization/mutex.h>

#include "src/common/base/base.h"
#include "src/common/fs/fs_wrapper.h"
#include "src/stirling/obj_tools/dwarf_reader.h"
#include "src/stirling/obj_tools/elf_reader.h"
#include "src/stirling/obj_tools/go_syms.h"
#include "src/stirling/utils/detect_application.h"

using ::px::stirling::obj_tools::DwarfReader;
using ::px::stirling::obj_tools::ElfReader;
using ::px::stirling::obj_tools::RawFptrManager;

DEFINE_bool(
    openssl_force_raw_fptrs, false,
    "Forces the openssl tracing to determine the openssl version without dlopen/dlsym. Used in the "
    "openssl_trace_bpf_test code for integration testing raw function pointers");

// TODO(ddelnano): Set this to disabled by default since using function pointers can cause
// segmentation faults. The default can be changed once this feature has been battle tested.
DEFINE_bool(openssl_raw_fptrs_enabled, false,
            "If true, allows the openssl tracing implementation to fall back to function pointers "
            "if dlopen/dlsym is unable to find symbols");

DEFINE_bool(disable_dwarf_parsing, false,
            "If true, disables parsing of DWARF information. This is useful for using lower memory "
            "uprobe instrumentation.");

DEFINE_string(
    stirling_go_symaddrs, gflags::StringFromEnv("PL_STIRLING_GO_SYMADDRS", ""),
    "Semicolon-separated manual Go symbol/version overrides for stripped binaries without "
    "standard .gopclntab (or @/path/to/file). Format per entry: "
    "bin=<name_or_path_suffix>[,sha256=<hex>],go=<semver>,write=<vaddr>+<size>,"
    "read=<vaddr>+<size>,tcp_itab=<vaddr>,tls_itab=<vaddr>"
    "[,syscall_itab=<vaddr>][,asmcgocall=<vaddr>+<size>][,sym=<name>@<vaddr>[+<size>]]");

namespace px {
namespace stirling {

namespace {
// A golang array consists of a pointer, a length and a capacity.
// These could come from DWARF information, but are hard-coded,
// since an array is a pretty stable type.
constexpr int kGoArrayPtrOffset = 0;
constexpr int kGoArrayLenOffset = 8;

constexpr const std::array<std::string_view, 2> kGoPackagePrefixes =
    MakeArray<std::string_view>("google.golang.org/grpc", "golang.org/x/net");

template <std::size_t N>
std::pair<std::string_view, bool> FindMatchingPkgPrefix(
    const std::string_view& str, const std::array<std::string_view, N>& prefixes) {
  for (std::size_t i = 0; i < N; ++i) {
    if (absl::StartsWith(str, prefixes[i])) {
      return {prefixes[i], true};
    }
  }
  return {kGoStdlibPackageName, false};
}

// State machine states for SAX-based JSON parsing of offsetgen file.
enum class ParseState {
  kExpectRootStart,        // Expecting '{'
  kExpectTopLevelKey,      // Expecting "structs" or "funcs" or '}'
  kExpectSectionStart,     // Expecting '{' after "structs"/"funcs"
  kExpectEntityKeyOrEnd,   // Expecting struct/func name or '}'
  kExpectEntityStart,      // Expecting '{' after entity name
  kExpectMemberKeyOrEnd,   // Expecting field/arg name or '}'
  kExpectMemberStart,      // Expecting '{' after member name
  kExpectVersionKeyOrEnd,  // Expecting version key or '}'
  kExpectVersionValue,     // Expecting value (int/null/object)
  kInLocationObject,       // Inside {"location":..., "offset":...}
  kExpectLocationValue,    // Expecting location type string
  kExpectOffsetValue,      // Expecting offset integer
};

enum class Section {
  kNone,
  kStructs,
  kFuncs,
};

StructOffsetMap g_struct_offsets;

FunctionArgMap g_function_arg_offsets;

// ParseLocationType turns the opentelemetry-go-instrumentation offsetgen encoded
// JSON location into Pixie's native obj_tools::LocationType.
obj_tools::LocationType ParseLocationType(const std::string& loc) {
  if (loc == "stack") {
    return obj_tools::LocationType::kStack;
  } else if (loc == "registers") {
    return obj_tools::LocationType::kRegister;
  }
  return obj_tools::LocationType::kUnknown;
}

// SAX-based handler for streaming JSON parsing of the offsetgen file.
// This processes the JSON in a single pass without building a DOM tree.
class GoOffsetgenHandler
    : public rapidjson::BaseReaderHandler<rapidjson::UTF8<>, GoOffsetgenHandler> {
 public:
  GoOffsetgenHandler(StructOffsetMap* struct_offsets, FunctionArgMap* func_offsets)
      : struct_offsets_(struct_offsets), func_offsets_(func_offsets) {}

  bool Null() {
    switch (state_) {
      case ParseState::kExpectVersionValue:
        if (current_section_ == Section::kStructs) {
          // For structs, null means offset = -1
          (*struct_offsets_)[current_entity_name_]
              .second[current_member_name_][current_version_key_] = -1;
        } else {
          // For funcs, null means unknown location with offset = -1
          auto loc = std::make_unique<obj_tools::VarLocation>();
          loc->loc_type = obj_tools::LocationType::kUnknown;
          loc->offset = -1;
          (*func_offsets_)[current_entity_name_]
              .second[current_member_name_][current_version_key_] = std::move(loc);
        }
        state_ = ParseState::kExpectVersionKeyOrEnd;
        return true;

      default:
        SetError("Unexpected null");
        return false;
    }
  }

  bool Bool(bool /*b*/) {
    SetError("Unexpected boolean value");
    return false;
  }

  bool Int(int i) { return HandleInteger(static_cast<int64_t>(i)); }
  bool Int64(int64_t i) { return HandleInteger(i); }
  bool Uint(unsigned u) { return HandleInteger(static_cast<int64_t>(u)); }
  bool Uint64(uint64_t u) { return HandleInteger(static_cast<int64_t>(u)); }

  bool Double(double /*d*/) {
    SetError("Unexpected double value");
    return false;
  }

  bool String(const char* str, rapidjson::SizeType length, bool /*copy*/) {
    switch (state_) {
      case ParseState::kExpectLocationValue:
        pending_location_ = std::string(str, length);
        state_ = ParseState::kInLocationObject;
        return true;

      default:
        SetError("Unexpected string");
        return false;
    }
  }

  bool StartObject() {
    switch (state_) {
      case ParseState::kExpectRootStart:
        state_ = ParseState::kExpectTopLevelKey;
        return true;

      case ParseState::kExpectSectionStart:
        state_ = ParseState::kExpectEntityKeyOrEnd;
        return true;

      case ParseState::kExpectEntityStart:
        state_ = ParseState::kExpectMemberKeyOrEnd;
        return true;

      case ParseState::kExpectMemberStart:
        state_ = ParseState::kExpectVersionKeyOrEnd;
        return true;

      case ParseState::kExpectVersionValue:
        if (current_section_ == Section::kFuncs) {
          // Starting a location object: {"location":..., "offset":...}
          state_ = ParseState::kInLocationObject;
          pending_location_.clear();
          pending_offset_ = -1;
          return true;
        }
        SetError("Unexpected object in structs section");
        return false;

      default:
        SetError("Unexpected StartObject");
        return false;
    }
  }

  bool Key(const char* str, rapidjson::SizeType length, bool /*copy*/) {
    std::string key(str, length);

    switch (state_) {
      case ParseState::kExpectTopLevelKey:
        if (key == "structs") {
          current_section_ = Section::kStructs;
          state_ = ParseState::kExpectSectionStart;
        } else if (key == "funcs") {
          current_section_ = Section::kFuncs;
          state_ = ParseState::kExpectSectionStart;
        }
        // Unknown top-level keys are silently skipped
        return true;

      case ParseState::kExpectEntityKeyOrEnd:
        current_entity_name_ = key;
        // Set package prefix
        if (current_section_ == Section::kStructs) {
          std::string_view pkg =
              FindMatchingPkgPrefix(current_entity_name_, kGoPackagePrefixes).first;
          (*struct_offsets_)[current_entity_name_].first = pkg;
        } else {
          std::string_view pkg =
              FindMatchingPkgPrefix(current_entity_name_, kGoPackagePrefixes).first;
          (*func_offsets_)[current_entity_name_].first = pkg;
        }
        state_ = ParseState::kExpectEntityStart;
        return true;

      case ParseState::kExpectMemberKeyOrEnd:
        current_member_name_ = key;
        state_ = ParseState::kExpectMemberStart;
        return true;

      case ParseState::kExpectVersionKeyOrEnd:
        current_version_key_ = key;
        state_ = ParseState::kExpectVersionValue;
        return true;

      case ParseState::kInLocationObject:
        if (key == "location") {
          state_ = ParseState::kExpectLocationValue;
        } else if (key == "offset") {
          state_ = ParseState::kExpectOffsetValue;
        }
        return true;

      default:
        SetError("Unexpected Key");
        return false;
    }
  }

  bool EndObject(rapidjson::SizeType /*memberCount*/) {
    switch (state_) {
      case ParseState::kExpectTopLevelKey:
        // End of root object - parsing complete
        return true;

      case ParseState::kExpectEntityKeyOrEnd:
        // End of "structs" or "funcs" section
        state_ = ParseState::kExpectTopLevelKey;
        current_section_ = Section::kNone;
        return true;

      case ParseState::kExpectMemberKeyOrEnd:
        // End of entity object (struct or func)
        state_ = ParseState::kExpectEntityKeyOrEnd;
        current_entity_name_.clear();
        return true;

      case ParseState::kExpectVersionKeyOrEnd:
        // End of member object (field or arg)
        state_ = ParseState::kExpectMemberKeyOrEnd;
        current_member_name_.clear();
        return true;

      case ParseState::kInLocationObject:
        // End of location object - store the parsed values
        if (current_section_ == Section::kFuncs) {
          auto loc = std::make_unique<obj_tools::VarLocation>();
          loc->loc_type = ParseLocationType(pending_location_);
          loc->offset = pending_offset_;
          (*func_offsets_)[current_entity_name_]
              .second[current_member_name_][current_version_key_] = std::move(loc);
        }
        state_ = ParseState::kExpectVersionKeyOrEnd;
        return true;

      default:
        SetError("Unexpected EndObject");
        return false;
    }
  }

  bool StartArray() {
    SetError("Unexpected array");
    return false;
  }

  bool EndArray(rapidjson::SizeType /*elementCount*/) {
    SetError("Unexpected end array");
    return false;
  }

  bool HasError() const { return has_error_; }
  const std::string& GetError() const { return error_msg_; }

 private:
  bool HandleInteger(int64_t val) {
    int32_t offset = static_cast<int32_t>(val);

    switch (state_) {
      case ParseState::kExpectVersionValue:
        if (current_section_ == Section::kStructs) {
          (*struct_offsets_)[current_entity_name_]
              .second[current_member_name_][current_version_key_] = offset;
          state_ = ParseState::kExpectVersionKeyOrEnd;
          return true;
        }
        SetError("Unexpected integer in funcs section (expected object or null)");
        return false;

      case ParseState::kExpectOffsetValue:
        pending_offset_ = offset;
        state_ = ParseState::kInLocationObject;
        return true;

      default:
        SetError("Unexpected integer");
        return false;
    }
  }

  void SetError(const std::string& msg) {
    has_error_ = true;
    error_msg_ = msg;
  }

  // References to output data structures
  StructOffsetMap* struct_offsets_;
  FunctionArgMap* func_offsets_;

  // State tracking
  ParseState state_ = ParseState::kExpectRootStart;
  Section current_section_ = Section::kNone;

  // Current context tracking (nesting levels)
  std::string current_entity_name_;  // struct or func name (Level 2)
  std::string current_member_name_;  // field or arg name (Level 3)
  std::string current_version_key_;  // version string (Level 4)

  // For parsing location objects in funcs
  std::string pending_location_;
  int32_t pending_offset_ = -1;

  // Error handling
  bool has_error_ = false;
  std::string error_msg_;
};

}  // namespace

//-----------------------------------------------------------------------------
// Symbol Population Functions
//-----------------------------------------------------------------------------

// The functions in this section populate structs that contain locations of necessary symbols,
// which are then passed through a BPF map to the uprobe.
// For example, locations of required struct members are communicated through this fasion.

// The following is a helper macro that is useful during debug.
// By changing VLOG to LOG, all assignments that use this macro are logged.
// Primarily used to record the symbol address and offset assignments.
#define LOG_ASSIGN(var, val)         \
  {                                  \
    var = val;                       \
    VLOG(1) << #var << " = " << var; \
  }

#define LOG_ASSIGN_STATUSOR(var, val) LOG_ASSIGN(var, val.ValueOr(-1))
#define LOG_ASSIGN_OPTIONAL(var, val) LOG_ASSIGN(var, val.value_or(-1))

namespace {

location_t GetArgOffset(const std::map<std::string, obj_tools::ArgInfo>& fn_args_map,
                        const std::string& arg) {
  // The information from DWARF assumes SP is 8 bytes larger than the SP
  // we get from BPF code, so add the correction factor here.
  constexpr int32_t kSPOffset = 8;

  location_t location;

  auto it = fn_args_map.find(arg);
  if (it == fn_args_map.end()) {
    location.type = kLocationTypeInvalid;
    location.offset = -1;
    return location;
  }

  switch (it->second.location.loc_type) {
    case obj_tools::LocationType::kStack:
      location.type = kLocationTypeStack;
      location.offset = it->second.location.offset + kSPOffset;
      return location;
    case obj_tools::LocationType::kRegister:
      location.type = kLocationTypeRegisters;
      location.offset = it->second.location.offset;
      return location;
    default:
      location.type = kLocationTypeInvalid;
      location.offset = -1;
  }

  return location;
}

StatusOr<std::string> InferHTTP2SymAddrVendorPrefix(ElfReader* elf_reader) {
  // We now want to infer the vendor prefix directory. Use the list of symbols below as samples to
  // help infer. The iteration will stop after the first inference.
  const std::vector<std::string_view> kSampleSymbols = {
      "google.golang.org/grpc/internal/transport.(*http2Client).operateHeaders",
      "golang.org/x/net/http2/hpack.HeaderField.String",
      "golang.org/x/net/http2.(*Framer).WriteHeaders"};

  std::string vendor_prefix;
  for (std::string_view s : kSampleSymbols) {
    PX_ASSIGN_OR(std::vector<ElfReader::SymbolInfo> symbol_matches,
                 elf_reader->ListFuncSymbols(s, obj_tools::SymbolMatchType::kSuffix), continue);
    if (symbol_matches.size() > 1) {
      VLOG(1) << absl::Substitute(
          "Found multiple symbol matches for $0. Cannot infer vendor prefix.", s);
      continue;
    }
    if (!symbol_matches.empty()) {
      const auto& name = symbol_matches.front().name;
      DCHECK_GE(name.size(), s.size());
      vendor_prefix = name.substr(0, name.size() - s.size());
      break;
    }
  }

  VLOG_IF(1, !vendor_prefix.empty())
      << absl::Substitute("Inferred vendor prefix: $0", vendor_prefix);
  return vendor_prefix;
}

std::optional<int64_t> ResolveSymbolWithEachGoPrefix(ElfReader* elf_reader,
                                                     std::string_view symbol) {
  // In go version 1.20, the symbols for compiler generated types were switched from having a prefix
  // of `go.` to `go:`. See the go 1.20 release notes: https://tip.golang.org/doc/go1.20
  static constexpr std::array go_prefixes{"go.", "go:"};
  for (const auto& prefix : go_prefixes) {
    auto optional_addr = elf_reader->SymbolAddress(absl::StrCat(prefix, symbol));
    if (optional_addr != std::nullopt) {
      return optional_addr;
    }
  }
  return std::nullopt;
}

Status PopulateCommonTypeAddrs(ElfReader* elf_reader, std::string_view vendor_prefix,
                               struct go_common_symaddrs_t* symaddrs) {
  // Note: we only return error if a *mandatory* symbol is missing. Only TCPConn is mandatory.
  // Without TCPConn, the uprobe cannot resolve the FD, and becomes pointless.

  LOG_ASSIGN_OPTIONAL(
      symaddrs->internal_syscallConn,
      ResolveSymbolWithEachGoPrefix(
          elf_reader,
          absl::StrCat("itab.*", vendor_prefix,
                       "google.golang.org/grpc/credentials/internal.syscallConn,net.Conn")));
  LOG_ASSIGN_OPTIONAL(symaddrs->tls_Conn,
                      ResolveSymbolWithEachGoPrefix(elf_reader, "itab.*crypto/tls.Conn,net.Conn"));
  LOG_ASSIGN_OPTIONAL(symaddrs->net_TCPConn,
                      ResolveSymbolWithEachGoPrefix(elf_reader, "itab.*net.TCPConn,net.Conn"));

  symaddrs->g_addr_offset =
      obj_tools::GoGAddrOffset(elf_reader).ValueOr(obj_tools::kGoDefaultGAddrOffset);

  // TCPConn is mandatory by the HTTP2 uprobes probe, so bail if it is not found (-1).
  // It should be the last layer of nested interface, and contains the FD.
  // The other conns can be invalid, and will simply be ignored.
  if (symaddrs->net_TCPConn == -1) {
    return error::NotFound("TCPConn not found");
  }

  return Status::OK();
}

Status PopulateCommonDebugSymbols(GoOffsetLocator* offset_locator, std::string_view vendor_prefix,
                                  struct go_common_symaddrs_t* symaddrs) {
#define VENDOR_SYMBOL(symbol) absl::StrCat(vendor_prefix, symbol)

  LOG_ASSIGN_STATUSOR(symaddrs->FD_Sysfd_offset,
                      offset_locator->GetStructMemberOffset("internal/poll.FD", "Sysfd"));
  LOG_ASSIGN_STATUSOR(symaddrs->tlsConn_conn_offset,
                      offset_locator->GetStructMemberOffset("crypto/tls.Conn", "conn"));
  LOG_ASSIGN_STATUSOR(
      symaddrs->syscallConn_conn_offset,
      offset_locator->GetStructMemberOffset(
          VENDOR_SYMBOL("google.golang.org/grpc/credentials/internal.syscallConn"), "conn"));
  LOG_ASSIGN_STATUSOR(symaddrs->g_goid_offset,
                      offset_locator->GetStructMemberOffset("runtime.g", "goid"));
#undef VENDOR_SYMBOL

  // List mandatory symaddrs here (symaddrs without which all probes become useless).
  // Returning an error will prevent the probes from deploying.
  if (symaddrs->FD_Sysfd_offset == -1) {
    return error::Internal("FD_Sysfd_offset not found");
  }
  return Status::OK();
}

Status PopulateHTTP2TypeAddrs(ElfReader* elf_reader, std::string_view vendor_prefix,
                              struct go_http2_symaddrs_t* symaddrs) {
  // Note: we only return error if a *mandatory* symbol is missing. Only TCPConn is mandatory.
  // Without TCPConn, the uprobe cannot resolve the FD, and becomes pointless.

  LOG_ASSIGN_OPTIONAL(
      symaddrs->http_http2bufferedWriter,
      ResolveSymbolWithEachGoPrefix(elf_reader, "itab.*net/http.http2bufferedWriter,io.Writer"));
  LOG_ASSIGN_OPTIONAL(
      symaddrs->transport_bufWriter,
      ResolveSymbolWithEachGoPrefix(
          elf_reader,
          absl::StrCat("itab.*", vendor_prefix,
                       "google.golang.org/grpc/internal/transport.bufWriter,io.Writer")));

  return Status::OK();
}

Status PopulateHTTP2DebugSymbols(GoOffsetLocator* offset_locator, std::string_view vendor_prefix,
                                 struct go_http2_symaddrs_t* symaddrs) {
  // Note: we only return error if a *mandatory* symbol is missing. Currently none are mandatory,
  // because these multiple probes for multiple HTTP2/GRPC libraries. Even if a symbol for one
  // is missing it doesn't mean the other library's probes should not be deployed.

#define VENDOR_SYMBOL(symbol) absl::StrCat(vendor_prefix, symbol)

  // clang-format off
  LOG_ASSIGN_STATUSOR(symaddrs->HeaderField_Name_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2/hpack.HeaderField"),
                            "Name"));
  LOG_ASSIGN_STATUSOR(symaddrs->HeaderField_Value_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2/hpack.HeaderField"),
                            "Value"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2Server_conn_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.http2Server"),
                            "conn"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2Client_conn_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.http2Client"),
                            "conn"));
  LOG_ASSIGN_STATUSOR(symaddrs->loopyWriter_framer_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.loopyWriter"),
                            "framer"));
  LOG_ASSIGN_STATUSOR(symaddrs->Framer_w_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2.Framer"),
                            "w"));
  LOG_ASSIGN_STATUSOR(symaddrs->MetaHeadersFrame_HeadersFrame_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2.MetaHeadersFrame"),
                            "HeadersFrame"));
  LOG_ASSIGN_STATUSOR(symaddrs->MetaHeadersFrame_Fields_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2.MetaHeadersFrame"),
                            "Fields"));
  LOG_ASSIGN_STATUSOR(symaddrs->HeadersFrame_FrameHeader_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2.HeadersFrame"),
                            "FrameHeader"));
  LOG_ASSIGN_STATUSOR(symaddrs->FrameHeader_Type_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2.FrameHeader"),
                            "Type"));
  LOG_ASSIGN_STATUSOR(symaddrs->FrameHeader_Flags_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2.FrameHeader"),
                            "Flags"));
  LOG_ASSIGN_STATUSOR(symaddrs->FrameHeader_StreamID_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2.FrameHeader"),
                            "StreamID"));
  LOG_ASSIGN_STATUSOR(symaddrs->DataFrame_data_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("golang.org/x/net/http2.DataFrame"),
                            "data"));
  LOG_ASSIGN_STATUSOR(symaddrs->bufWriter_conn_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.bufWriter"),
                            "conn"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2serverConn_conn_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2serverConn",
                            "conn"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2serverConn_hpackEncoder_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2serverConn",
                            "hpackEncoder"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2HeadersFrame_http2FrameHeader_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2HeadersFrame",
                            "http2FrameHeader"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2FrameHeader_Type_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2FrameHeader",
                            "Type"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2FrameHeader_Flags_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2FrameHeader",
                            "Flags"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2FrameHeader_StreamID_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2FrameHeader",
                            "StreamID"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2DataFrame_data_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2DataFrame",
                            "data"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2writeResHeaders_streamID_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2writeResHeaders",
                            "streamID"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2writeResHeaders_endStream_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2writeResHeaders",
                            "endStream"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2MetaHeadersFrame_http2HeadersFrame_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2MetaHeadersFrame",
                            "http2HeadersFrame"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2MetaHeadersFrame_Fields_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2MetaHeadersFrame",
                            "Fields"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2Framer_w_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2Framer",
                            "w"));
  LOG_ASSIGN_STATUSOR(symaddrs->http2bufferedWriter_w_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2bufferedWriter",
                            "w"));

  LOG_ASSIGN_STATUSOR(symaddrs->http2bufferedWriter_conn_offset,
                    offset_locator->GetStructMemberOffset(
                            "net/http.http2bufferedWriter",
                            "conn"));
  LOG_ASSIGN_STATUSOR(symaddrs->parsedDataFrame_FrameHeader_offset,
                    offset_locator->GetStructMemberOffset(
                        VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.parsedDataFrame"),
                        "FrameHeader"));
  LOG_ASSIGN_STATUSOR(symaddrs->parsedDataFrame_data_offset,
                    offset_locator->GetStructMemberOffset(
                        VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.parsedDataFrame"),
                        "data"));
  LOG_ASSIGN_STATUSOR(symaddrs->mem_buffer_data_offset,
                    offset_locator->GetStructMemberOffset(
                            VENDOR_SYMBOL("google.golang.org/grpc/mem.buffer"),
                            "data"));
  // clang-format on

  const std::map<std::string, obj_tools::ArgInfo> kEmptyMap;

  // Arguments of net/http.(*http2Framer).WriteDataPadded.
  {
    std::string_view fn = "net/http.(*http2Framer).startWriteDataPadded";
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    if (args_map.empty()) {
      fn = "net/http.(*http2Framer).WriteDataPadded";
      args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    }
    LOG_ASSIGN(symaddrs->http2Framer_WriteDataPadded_f_loc, GetArgOffset(args_map, "f"));
    LOG_ASSIGN(symaddrs->http2Framer_WriteDataPadded_streamID_loc,
               GetArgOffset(args_map, "streamID"));
    LOG_ASSIGN(symaddrs->http2Framer_WriteDataPadded_endStream_loc,
               GetArgOffset(args_map, "endStream"));

    LOG_ASSIGN(symaddrs->http2Framer_WriteDataPadded_data_ptr_loc, GetArgOffset(args_map, "data"));
    symaddrs->http2Framer_WriteDataPadded_data_ptr_loc.offset += kGoArrayPtrOffset;

    LOG_ASSIGN(symaddrs->http2Framer_WriteDataPadded_data_len_loc, GetArgOffset(args_map, "data"));
    symaddrs->http2Framer_WriteDataPadded_data_len_loc.offset += kGoArrayLenOffset;
  }

  // Arguments of golang.org/x/net/http2.(*Framer).WriteDataPadded.
  {
    std::string fn = VENDOR_SYMBOL("golang.org/x/net/http2.(*Framer).startWriteDataPadded");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    if (args_map.empty()) {
      fn = VENDOR_SYMBOL("golang.org/x/net/http2.(*Framer).WriteDataPadded");
      args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    }
    LOG_ASSIGN(symaddrs->http2_WriteDataPadded_f_loc, GetArgOffset(args_map, "f"));
    LOG_ASSIGN(symaddrs->http2_WriteDataPadded_streamID_loc, GetArgOffset(args_map, "streamID"));
    LOG_ASSIGN(symaddrs->http2_WriteDataPadded_endStream_loc, GetArgOffset(args_map, "endStream"));

    LOG_ASSIGN(symaddrs->http2_WriteDataPadded_data_ptr_loc, GetArgOffset(args_map, "data"));
    symaddrs->http2_WriteDataPadded_data_ptr_loc.offset += kGoArrayPtrOffset;

    LOG_ASSIGN(symaddrs->http2_WriteDataPadded_data_len_loc, GetArgOffset(args_map, "data"));
    symaddrs->http2_WriteDataPadded_data_len_loc.offset += kGoArrayLenOffset;
  }

  // Arguments of net/http.(*http2Framer).checkFrameOrder.
  {
    std::string_view fn = "net/http.(*http2Framer).checkFrameOrder";
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->http2Framer_checkFrameOrder_fr_loc, GetArgOffset(args_map, "fr"));
    LOG_ASSIGN(symaddrs->http2Framer_checkFrameOrder_f_loc, GetArgOffset(args_map, "f"));
  }

  // Arguments of golang.org/x/net/http2.(*Framer).checkFrameOrder.
  {
    std::string fn = VENDOR_SYMBOL("golang.org/x/net/http2.(*Framer).checkFrameOrder");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->http2_checkFrameOrder_fr_loc, GetArgOffset(args_map, "fr"));
    LOG_ASSIGN(symaddrs->http2_checkFrameOrder_f_loc, GetArgOffset(args_map, "f"));
  }

  {
    std::string_view fn = "net/http.(*http2Framer).ReadFrameForHeader";
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->http2Framer_ReadFrameForHeader_fr_loc, GetArgOffset(args_map, "fr"));
    LOG_ASSIGN(symaddrs->http2Framer_ReadFrameForHeader_retval0_loc, GetArgOffset(args_map, "~r0"));
  }

  {
    std::string fn = VENDOR_SYMBOL("golang.org/x/net/http2.(*Framer).ReadFrameForHeader");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->http2_ReadFrameForHeader_fr_loc, GetArgOffset(args_map, "fr"));
    LOG_ASSIGN(symaddrs->http2_ReadFrameForHeader_retval0_loc, GetArgOffset(args_map, "~r0"));
  }

  // Arguments of net/http.(*http2writeResHeaders).writeFrame.
  {
    std::string_view fn = "net/http.(*http2writeResHeaders).writeFrame";
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->writeFrame_w_loc, GetArgOffset(args_map, "w"));
    LOG_ASSIGN(symaddrs->writeFrame_ctx_loc, GetArgOffset(args_map, "ctx"));
  }

  // Arguments of golang.org/x/net/http2/hpack.(*Encoder).WriteField.
  {
    std::string fn = VENDOR_SYMBOL("golang.org/x/net/http2/hpack.(*Encoder).WriteField");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->WriteField_e_loc, GetArgOffset(args_map, "e"));
    LOG_ASSIGN(symaddrs->WriteField_f_name_loc, GetArgOffset(args_map, "f"));
    symaddrs->WriteField_f_name_loc.offset += 0;

    LOG_ASSIGN(symaddrs->WriteField_f_value_loc, GetArgOffset(args_map, "f"));
    symaddrs->WriteField_f_value_loc.offset += 16;
  }

  // Arguments of net/http.(*http2serverConn).processHeaders.
  {
    std::string_view fn = "net/http.(*http2serverConn).processHeaders";
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->processHeaders_sc_loc, GetArgOffset(args_map, "sc"));
    LOG_ASSIGN(symaddrs->processHeaders_f_loc, GetArgOffset(args_map, "f"));
  }

  // Arguments of google.golang.org/grpc/internal/transport.(*http2Server).operateHeaders.
  {
    std::string fn =
        VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.(*http2Server).operateHeaders");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->http2Server_operateHeaders_t_loc, GetArgOffset(args_map, "t"));
    LOG_ASSIGN(symaddrs->http2Server_operateHeaders_frame_loc, GetArgOffset(args_map, "frame"));
  }

  // Arguments of google.golang.org/grpc/internal/transport.(*http2Client).operateHeaders.
  {
    std::string fn =
        VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.(*http2Client).operateHeaders");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->http2Client_operateHeaders_t_loc, GetArgOffset(args_map, "t"));
    LOG_ASSIGN(symaddrs->http2Client_operateHeaders_frame_loc, GetArgOffset(args_map, "frame"));
  }

  // Arguments of google.golang.org/grpc/internal/transport.(*loopyWriter).writeHeader.
  {
    std::string fn =
        VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.(*loopyWriter).writeHeader");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->writeHeader_l_loc, GetArgOffset(args_map, "l"));
    LOG_ASSIGN(symaddrs->writeHeader_streamID_loc, GetArgOffset(args_map, "streamID"));
    LOG_ASSIGN(symaddrs->writeHeader_endStream_loc, GetArgOffset(args_map, "endStream"));

    LOG_ASSIGN(symaddrs->writeHeader_hf_ptr_loc, GetArgOffset(args_map, "hf"));
    symaddrs->writeHeader_hf_ptr_loc.offset += kGoArrayPtrOffset;

    LOG_ASSIGN(symaddrs->writeHeader_hf_len_loc, GetArgOffset(args_map, "hf"));
    symaddrs->writeHeader_hf_len_loc.offset += kGoArrayLenOffset;
  }

  {
    std::string fn = VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.(*framer).writeData");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->framer_writeData_f_loc, GetArgOffset(args_map, "f"));
    LOG_ASSIGN(symaddrs->framer_writeData_streamID_loc, GetArgOffset(args_map, "streamID"));
    LOG_ASSIGN(symaddrs->framer_writeData_endStream_loc, GetArgOffset(args_map, "endStream"));

    LOG_ASSIGN(symaddrs->framer_writeData_data_ptr_loc, GetArgOffset(args_map, "data"));
    symaddrs->framer_writeData_data_ptr_loc.offset += kGoArrayPtrOffset;

    LOG_ASSIGN(symaddrs->framer_writeData_data_len_loc, GetArgOffset(args_map, "data"));
    symaddrs->framer_writeData_data_len_loc.offset += kGoArrayLenOffset;
  }

  {
    std::string fn =
        VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.(*http2Server).handleData");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->http2Server_handleData_t_loc, GetArgOffset(args_map, "t"));
    LOG_ASSIGN(symaddrs->http2Server_handleData_f_loc, GetArgOffset(args_map, "f"));
  }

  {
    std::string fn =
        VENDOR_SYMBOL("google.golang.org/grpc/internal/transport.(*http2Client).handleData");
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->http2Client_handleData_t_loc, GetArgOffset(args_map, "t"));
    LOG_ASSIGN(symaddrs->http2Client_handleData_f_loc, GetArgOffset(args_map, "f"));
  }

#undef VENDOR_SYMBOL

  return Status::OK();
}

}  // namespace

Status PopulateGoTLSDebugSymbols(GoOffsetLocator* offset_locator,
                                 struct go_tls_symaddrs_t* symaddrs) {
  PX_ASSIGN_OR_RETURN(SemVer go_version, GetSemVer(offset_locator->go_version(), false));
  std::string retval0_arg = "~r1";
  std::string retval1_arg = "~r2";

  const SemVer kZeroIndexReturnValVersion{.major = 1, .minor = 18, .patch = 0};
  // Return value naming in dwarf changed since Go1.18.
  if (!(go_version < kZeroIndexReturnValVersion)) {
    retval0_arg = "~r0";
    retval1_arg = "~r1";
  }

  const std::map<std::string, obj_tools::ArgInfo> kEmptyMap;

  // Arguments of crypto/tls.(*Conn).Write.
  {
    std::string_view fn = "crypto/tls.(*Conn).Write";
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->Write_c_loc, GetArgOffset(args_map, "c"));
    LOG_ASSIGN(symaddrs->Write_b_loc, GetArgOffset(args_map, "b"));
    LOG_ASSIGN(symaddrs->Write_retval0_loc, GetArgOffset(args_map, retval0_arg));
    LOG_ASSIGN(symaddrs->Write_retval1_loc, GetArgOffset(args_map, retval1_arg));
  }

  // Arguments of crypto/tls.(*Conn).Read.
  {
    std::string fn = "crypto/tls.(*Conn).Read";
    auto args_map = offset_locator->GetFunctionArgInfo(fn).ValueOr(kEmptyMap);
    LOG_ASSIGN(symaddrs->Read_c_loc, GetArgOffset(args_map, "c"));
    LOG_ASSIGN(symaddrs->Read_b_loc, GetArgOffset(args_map, "b"));
    LOG_ASSIGN(symaddrs->Read_retval0_loc, GetArgOffset(args_map, retval0_arg));
    LOG_ASSIGN(symaddrs->Read_retval1_loc, GetArgOffset(args_map, retval1_arg));
  }

  // List mandatory symaddrs here (symaddrs without which all probes become useless).
  // Returning an error will prevent the probes from deploying.
  if (symaddrs->Write_b_loc.type == kLocationTypeInvalid ||
      symaddrs->Read_b_loc.type == kLocationTypeInvalid) {
    return error::Internal("Go TLS Read/Write arguments not found.");
  }

  return Status::OK();
}

std::optional<std::string> ResolveOffsetVersion(const std::vector<std::string>& available,
                                                std::string_view requested, bool same_minor_only) {
  for (const auto& v : available) {
    if (v == requested) {
      return v;
    }
  }
  StatusOr<SemVer> req = GetSemVer(std::string(requested), /*strict*/ false);
  if (!req.ok()) {
    return std::nullopt;
  }
  std::optional<std::pair<SemVer, std::string>> older;
  std::optional<std::pair<SemVer, std::string>> newer;
  for (const auto& v : available) {
    StatusOr<SemVer> parsed = GetSemVer(v, /*strict*/ false);
    if (!parsed.ok()) {
      continue;
    }
    const bool same_minor = parsed.ValueOrDie().major == req.ValueOrDie().major &&
                            parsed.ValueOrDie().minor == req.ValueOrDie().minor;
    if (same_minor_only && !same_minor) {
      continue;
    }
    if (parsed.ValueOrDie() <= req.ValueOrDie()) {
      if (!older.has_value() || older->first < parsed.ValueOrDie()) {
        older = std::make_pair(parsed.ValueOrDie(), v);
      }
    } else if (same_minor) {
      if (!newer.has_value() || parsed.ValueOrDie() < newer->first) {
        newer = std::make_pair(parsed.ValueOrDie(), v);
      }
    }
  }
  if (older.has_value()) {
    return older->second;
  }
  if (newer.has_value()) {
    return newer->second;
  }
  return std::nullopt;
}

namespace {

bool ParseUint64(std::string_view s, uint64_t* out) {
  std::string_view trimmed = absl::StripAsciiWhitespace(s);
  if (trimmed.empty() || trimmed.front() == '-') {
    return false;
  }
  std::string buf(trimmed);
  char* end = nullptr;
  errno = 0;
  // NOLINTNEXTLINE(runtime/int): std::strtoull returns unsigned long long.
  unsigned long long val = std::strtoull(buf.c_str(), &end, 0);
  if (errno != 0 || end != buf.c_str() + buf.size()) {
    return false;
  }
  *out = static_cast<uint64_t>(val);
  return true;
}

bool ParseAddrAndSize(std::string_view spec, bool require_size, uint64_t default_size,
                      uint64_t* addr, uint64_t* size) {
  size_t plus = spec.find('+');
  if (plus == std::string_view::npos) {
    if (require_size) {
      return false;
    }
    *size = default_size;
    return ParseUint64(spec, addr);
  }
  return ParseUint64(spec.substr(0, plus), addr) && ParseUint64(spec.substr(plus + 1), size);
}

std::optional<std::string> ReadManualGoSymaddrsFile(const std::string& path) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    LOG(WARNING) << absl::Substitute("Failed to open PL_STIRLING_GO_SYMADDRS file: $0", path);
    return std::nullopt;
  }
  std::vector<std::string> lines;
  std::string line;
  while (std::getline(ifs, line)) {
    std::string_view trimmed = absl::StripAsciiWhitespace(line);
    if (trimmed.empty() || trimmed.front() == '#') {
      continue;
    }
    lines.emplace_back(trimmed);
  }
  return absl::StrJoin(lines, ";");
}

std::optional<std::string> ComputeFileSHA256Hex(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::nullopt;
  }
  SHA256_CTX ctx;
  if (SHA256_Init(&ctx) != 1) {
    return std::nullopt;
  }
  std::array<char, 65536> buf;
  while (ifs.read(buf.data(), buf.size()) || ifs.gcount() > 0) {
    SHA256_Update(&ctx, buf.data(), static_cast<size_t>(ifs.gcount()));
  }
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest;
  if (SHA256_Final(digest.data(), &ctx) != 1) {
    return std::nullopt;
  }
  return absl::BytesToHexString(
      std::string_view(reinterpret_cast<const char*>(digest.data()), digest.size()));
}

std::vector<ManualGoBinaryOverride> ParseManualGoSymaddrs(std::string_view raw_spec) {
  std::vector<ManualGoBinaryOverride> result;
  std::string loaded_spec;
  if (absl::StartsWith(raw_spec, "@")) {
    auto file_spec = ReadManualGoSymaddrsFile(std::string(raw_spec.substr(1)));
    if (!file_spec.has_value()) {
      return result;
    }
    loaded_spec = std::move(*file_spec);
    raw_spec = loaded_spec;
  }

  for (std::string_view entry_str : absl::StrSplit(raw_spec, ';', absl::SkipEmpty())) {
    std::string_view trimmed_entry = absl::StripAsciiWhitespace(entry_str);
    if (trimmed_entry.empty()) {
      continue;
    }
    ManualGoBinaryOverride entry;
    bool valid = true;
    for (std::string_view token : absl::StrSplit(trimmed_entry, ',', absl::SkipEmpty())) {
      std::string_view trimmed_token = absl::StripAsciiWhitespace(token);
      if (trimmed_token.empty()) {
        continue;
      }
      size_t eq = trimmed_token.find('=');
      if (eq == std::string_view::npos) {
        LOG(WARNING) << absl::Substitute("Ignoring malformed PL_STIRLING_GO_SYMADDRS token: $0",
                                         trimmed_token);
        valid = false;
        break;
      }
      std::string_view key = absl::StripAsciiWhitespace(trimmed_token.substr(0, eq));
      std::string_view val = absl::StripAsciiWhitespace(trimmed_token.substr(eq + 1));

      if (key == "bin") {
        entry.bin_match = std::string(val);
      } else if (key == "sha256") {
        entry.sha256 = absl::AsciiStrToLower(val);
      } else if (key == "go") {
        entry.go_version = std::string(absl::StripPrefix(val, "go"));
      } else if (key == "write" || key == "read" || key == "asmcgocall") {
        uint64_t vaddr = 0;
        uint64_t size = 0;
        if (!ParseAddrAndSize(val, /*require_size=*/true, 0, &vaddr, &size)) {
          LOG(WARNING) << absl::Substitute("Invalid address+size for $0 in override: $1", key, val);
          valid = false;
          break;
        }
        std::string sym_name = "runtime.asmcgocall";
        if (key == "write") {
          sym_name = "crypto/tls.(*Conn).Write";
        } else if (key == "read") {
          sym_name = "crypto/tls.(*Conn).Read";
        }
        entry.symbols.push_back(ElfReader::SymbolInfo{sym_name, ELFIO::STT_FUNC, vaddr, size});
      } else if (key == "tcp_itab" || key == "tls_itab" || key == "syscall_itab") {
        uint64_t vaddr = 0;
        if (!ParseUint64(val, &vaddr)) {
          LOG(WARNING) << absl::Substitute("Invalid address for $0 in override: $1", key, val);
          valid = false;
          break;
        }
        std::string sym_name = "go:itab.*net.TCPConn,net.Conn";
        if (key == "tls_itab") {
          sym_name = "go:itab.*crypto/tls.Conn,net.Conn";
        } else if (key == "syscall_itab") {
          sym_name = "go:itab.*google.golang.org/grpc/credentials/internal.syscallConn,net.Conn";
        }
        entry.symbols.push_back(ElfReader::SymbolInfo{sym_name, ELFIO::STT_OBJECT, vaddr, 8});
      } else if (key == "sym") {
        size_t at = val.find('@');
        if (at == std::string_view::npos) {
          LOG(WARNING) << absl::Substitute("Invalid sym entry in PL_STIRLING_GO_SYMADDRS: $0", val);
          valid = false;
          break;
        }
        std::string sym_name(absl::StripAsciiWhitespace(val.substr(0, at)));
        const bool is_itab =
            absl::StartsWith(sym_name, "go:itab.") || absl::StartsWith(sym_name, "go.itab.");
        const int sym_type = is_itab ? ELFIO::STT_OBJECT : ELFIO::STT_FUNC;
        const uint64_t default_size = is_itab ? 8 : 0;
        uint64_t vaddr = 0;
        uint64_t size = 0;
        if (sym_name.empty() || !ParseAddrAndSize(val.substr(at + 1), /*require_size=*/false,
                                                  default_size, &vaddr, &size)) {
          LOG(WARNING) << absl::Substitute("Invalid sym entry in PL_STIRLING_GO_SYMADDRS: $0", val);
          valid = false;
          break;
        }
        entry.symbols.push_back(ElfReader::SymbolInfo{sym_name, sym_type, vaddr, size});
      } else {
        LOG(WARNING) << absl::Substitute("Unknown PL_STIRLING_GO_SYMADDRS key: $0", key);
      }
    }

    if (!valid || entry.bin_match.empty() || entry.symbols.empty()) {
      continue;
    }
    result.push_back(std::move(entry));
  }
  return result;
}

std::vector<ManualGoBinaryOverride> GetManualGoBinaryOverrides() {
  static absl::Mutex mu;
  static std::string last_flag_value;
  static std::vector<ManualGoBinaryOverride> cached_entries;

  const std::string current_flag_value = FLAGS_stirling_go_symaddrs;
  absl::MutexLock lock(&mu);
  if (current_flag_value != last_flag_value) {
    last_flag_value = current_flag_value;
    if (current_flag_value.empty()) {
      cached_entries.clear();
    } else {
      cached_entries = ParseManualGoSymaddrs(current_flag_value);
    }
  }
  return cached_entries;
}

}  // namespace

std::optional<ManualGoBinaryOverride> FindManualGoBinaryOverride(const std::string& binary_path) {
  const std::vector<ManualGoBinaryOverride> entries = GetManualGoBinaryOverrides();
  if (entries.empty()) {
    return std::nullopt;
  }

  const std::string filename = std::filesystem::path(binary_path).filename().string();
  std::optional<std::string> binary_sha256;
  bool computed_sha256 = false;
  std::optional<ManualGoBinaryOverride> fallback_match;

  for (const auto& entry : entries) {
    if (filename != entry.bin_match && !absl::EndsWith(binary_path, entry.bin_match)) {
      continue;
    }
    if (!entry.sha256.empty()) {
      if (!computed_sha256) {
        binary_sha256 = ComputeFileSHA256Hex(binary_path);
        computed_sha256 = true;
      }
      if (binary_sha256.has_value() && *binary_sha256 == entry.sha256) {
        return entry;
      }
      continue;
    }
    if (!fallback_match.has_value()) {
      fallback_match = entry;
    }
  }
  return fallback_match;
}

bool PopulateManualGoSymbols(const std::string& binary, ElfReader* elf_reader,
                             std::string* go_version_out) {
  std::optional<ManualGoBinaryOverride> override_entry = FindManualGoBinaryOverride(binary);
  if (!override_entry.has_value()) {
    return false;
  }
  elf_reader->SetFallbackSymbols(override_entry->symbols);
  if (go_version_out != nullptr) {
    *go_version_out = override_entry->go_version;
  }
  return true;
}

StatusOr<GoBinaryInfo> AnalyzeGoBinary(const std::string& binary, ElfReader* elf_reader) {
  std::string manual_go_version;
  if (PopulateManualGoSymbols(binary, elf_reader, &manual_go_version)) {
    GoBinaryInfo info;
    if (!manual_go_version.empty()) {
      info.go_version = std::move(manual_go_version);
    } else {
      auto build_info_or = obj_tools::ReadGoBuildInfo(elf_reader);
      if (build_info_or.ok()) {
        auto& build_info_pair = build_info_or.ValueOrDie();
        info.go_version = std::move(build_info_pair.first);
        info.build_info = std::move(build_info_pair.second);
      } else {
        VLOG(1) << absl::Substitute("Failed to read build info from binary $0. Message = $1",
                                    binary, build_info_or.msg());
      }
    }
    VLOG(1) << absl::Substitute("Using manual Go symbol overrides for binary $0 (go=$1)", binary,
                                info.go_version);
    return info;
  }

  if (!obj_tools::IsGoExecutable(elf_reader)) {
    return error::NotFound("Binary $0 is not a Go executable", binary);
  }
  GoBinaryInfo info;
  auto build_info_or = obj_tools::ReadGoBuildInfo(elf_reader);
  if (build_info_or.ok()) {
    auto& build_info_pair = build_info_or.ValueOrDie();
    info.go_version = std::move(build_info_pair.first);
    info.build_info = std::move(build_info_pair.second);
  } else {
    VLOG(1) << absl::Substitute("Failed to read build info from binary $0. Message = $1", binary,
                                build_info_or.msg());
  }

  PX_RETURN_IF_ERROR(obj_tools::PopulateGoPclntabSymbols(elf_reader));

  const bool has_debug_info = elf_reader->SectionWithName(".debug_info").ok() ||
                              elf_reader->SectionWithName(".zdebug_info").ok();
  if (!FLAGS_disable_dwarf_parsing && has_debug_info) {
    auto dwarf_reader_or = DwarfReader::CreateIndexingAll(binary);
    if (dwarf_reader_or.ok()) {
      info.dwarf_reader = dwarf_reader_or.ConsumeValueOrDie();
    } else {
      VLOG(1) << absl::Substitute(
          "No usable debug symbols in binary $0, using offsetgen offsets. Message = $1", binary,
          dwarf_reader_or.msg());
    }
  }
  return info;
}

StructOffsetMap& GetGoStructOffsets() { return g_struct_offsets; }

FunctionArgMap& GetGoFunctionArgOffsets() { return g_function_arg_offsets; }

void ParseGoOffsetgenFile(const std::string& offsetgen_file) {
  ParseGoOffsetgenFile(offsetgen_file, &GetGoStructOffsets(), &GetGoFunctionArgOffsets());
}

void ParseGoOffsetgenFile(const std::string& offsetgen_file, StructOffsetMap* struct_offsets,
                          FunctionArgMap* function_args) {
  std::ifstream file(offsetgen_file, std::ios::binary);
  std::string warning = "Uprobes will exclusively use DWARF to determine offsets.";

  if (!file) {
    LOG(WARNING) << absl::Substitute("Unable to open offsetgen file=$0 error=$1. $2",
                                     offsetgen_file, strerror(errno), warning);
    return;
  }

  rapidjson::IStreamWrapper isw(file);
  GoOffsetgenHandler handler(struct_offsets, function_args);
  rapidjson::Reader reader;

  rapidjson::ParseResult result = reader.Parse(isw, handler);

  if (!result) {
    if (handler.HasError()) {
      LOG(ERROR) << absl::Substitute("JSON semantic error: $0", handler.GetError());
    } else {
      LOG(ERROR) << absl::Substitute("JSON parse error at offset=$0: $1", result.Offset(),
                                     rapidjson::GetParseError_En(result.Code()));
    }
    return;
  }

  if (handler.HasError()) {
    LOG(ERROR) << absl::Substitute("Handler error: $0", handler.GetError());
  }
}

StatusOr<struct go_common_symaddrs_t> GoCommonSymAddrs(ElfReader* elf_reader,
                                                       GoOffsetLocator* offset_locator) {
  struct go_common_symaddrs_t symaddrs;

  PX_ASSIGN_OR_RETURN(std::string vendor_prefix, InferHTTP2SymAddrVendorPrefix(elf_reader));
  offset_locator->set_vendor_prefix(vendor_prefix);

  PX_RETURN_IF_ERROR(PopulateCommonTypeAddrs(elf_reader, vendor_prefix, &symaddrs));
  PX_RETURN_IF_ERROR(PopulateCommonDebugSymbols(offset_locator, vendor_prefix, &symaddrs));

  return symaddrs;
}

StatusOr<struct go_http2_symaddrs_t> GoHTTP2SymAddrs(ElfReader* elf_reader,
                                                     GoOffsetLocator* offset_locator) {
  struct go_http2_symaddrs_t symaddrs;

  PX_ASSIGN_OR_RETURN(std::string vendor_prefix, InferHTTP2SymAddrVendorPrefix(elf_reader));
  offset_locator->set_vendor_prefix(vendor_prefix);

  PX_RETURN_IF_ERROR(PopulateHTTP2TypeAddrs(elf_reader, vendor_prefix, &symaddrs));
  PX_RETURN_IF_ERROR(PopulateHTTP2DebugSymbols(offset_locator, vendor_prefix, &symaddrs));

  return symaddrs;
}

StatusOr<struct go_tls_symaddrs_t> GoTLSSymAddrs(GoOffsetLocator* offset_locator) {
  struct go_tls_symaddrs_t symaddrs;

  PX_RETURN_IF_ERROR(PopulateGoTLSDebugSymbols(offset_locator, &symaddrs));

  return symaddrs;
}

namespace {

// Returns a function pointer from a dlopen handle.
template <class T>
StatusOr<T*> DLSymbolToFptr(void* handle, const std::string& symbol_name) {
  // The templated form compares nicely to c-style function pointer typedefs.
  // Example usage:
  // auto myFunction = DLSymbolToFptr<int (FooQux &, const Baz *)>( h, "somesymbol");
  T* fptr = reinterpret_cast<T*>(dlsym(handle, symbol_name.c_str()));

  const char* dlsym_error = dlerror();
  if (dlsym_error) {
    return error::Internal("Failed to find symbol: $0, $1", symbol_name, dlsym_error);
  }

  return fptr;
}

StatusOr<uint64_t> GetOpenSSLVersionNumUsingDLOpen(const std::filesystem::path& lib_openssl_path) {
  if (!fs::Exists(lib_openssl_path)) {
    return error::Internal("Path to OpenSSL so is not valid: $0", lib_openssl_path.string());
  }

  void* h = dlopen(lib_openssl_path.c_str(), RTLD_LAZY);

  if (h == nullptr) {
    return error::Internal("Failed to dlopen OpenSSL so file: $0, $1", lib_openssl_path.string(),
                           dlerror());
  }
  DEFER(dlclose(h));

  const std::string version_num_symbol = "OpenSSL_version_num";

  // NOLINTNEXTLINE(runtime/int): 'unsigned long' is from upstream, match that here (vs. uint64_t)
  PX_ASSIGN_OR_RETURN(auto version_num_f, DLSymbolToFptr<unsigned long()>(h, version_num_symbol));

  const uint64_t version_num = version_num_f();
  return version_num;
}

StatusOr<uint64_t> GetOpenSSLVersionNumUsingFptr(RawFptrManager* fptr_manager) {
  const std::string symbol = "OpenSSL_version_num";
  // NOLINTNEXTLINE(runtime/int): 'unsigned long' is from upstream, match that here (vs. uint64_t)
  PX_ASSIGN_OR_RETURN(auto version_num_f, fptr_manager->RawSymbolToFptr<unsigned long()>(symbol));
  return version_num_f();
}

// Returns the "fix" version number for OpenSSL.
StatusOr<uint32_t> OpenSSLFixSubversionNum(RawFptrManager* fptrManager,
                                           const std::filesystem::path& lib_openssl_path,
                                           uint32_t pid) {
  // Current use case:
  // switch for the correct number of bytes offset for the socket fd.
  //
  // Basic version number format: "major.minor.fix".
  // In more detail:
  // MNNFFPPS: major minor fix patch status
  // From https://www.openssl.org/docs/man1.1.1/man3/OPENSSL_VERSION_NUMBER.html.
  union open_ssl_version_num_t {
    struct __attribute__((packed)) {
      uint32_t status : 4;
      uint32_t patch : 8;
      uint32_t fix : 8;
      uint32_t minor : 8;
      uint32_t major : 8;
      uint32_t unused : 64 - (4 + 4 * 8);
    };  // NOLINT(readability/braces) False claim that ';' is unnecessary.
    uint64_t packed;
  };
  open_ssl_version_num_t version_num;

  StatusOr<uint64_t> openssl_version_packed = GetOpenSSLVersionNumUsingDLOpen(lib_openssl_path);
  if (FLAGS_openssl_force_raw_fptrs ||
      (FLAGS_openssl_raw_fptrs_enabled && !openssl_version_packed.ok())) {
    LOG(WARNING) << absl::Substitute(
        "Unable to find openssl symbol 'OpenSSL_version_num' using dlopen/dlsym. Attempting to "
        "find address manually for pid $0",
        pid);
    openssl_version_packed = GetOpenSSLVersionNumUsingFptr(fptrManager);

    if (!openssl_version_packed.ok())
      LOG(WARNING) << absl::StrFormat(
          "Unable to find openssl symbol 'OpenSSL_version_num' with raw function pointer: %s",
          openssl_version_packed.ToString());
  }
  PX_ASSIGN_OR_RETURN(version_num.packed, openssl_version_packed);

  const uint32_t major = version_num.major;
  const uint32_t minor = version_num.minor;
  const uint32_t fix = version_num.fix;

  VLOG(1) << absl::StrFormat("Found OpenSSL version: 0x%016lx (%d.%d.%d:%x.%x), %s",
                             version_num.packed, major, minor, fix, version_num.patch,
                             version_num.status, lib_openssl_path.string());

  constexpr uint32_t min_fix_version = 0;
  constexpr uint32_t max_fix_version = 1;

  if (major != 1) {
    return error::Internal("Unsupported OpenSSL major version: $0.$1.$2", major, minor, fix);
  }
  if (minor != 1) {
    return error::Internal("Unsupported OpenSSL minor version: $0.$1.$2", major, minor, fix);
  }
  if (fix != std::clamp(fix, min_fix_version, max_fix_version)) {
    return error::Internal("Unsupported OpenSSL fix version: $0.$1.$2", major, minor, fix);
  }
  return fix;
}

}  // namespace

// Used for determining if a given tracing target is using
// borginssl or not. At this time it's difficult to generalize this
// to other use cases until more boringssl integrations are made. This
// interface will likely change as we learn more about other ssl library
// integrations.
bool IsBoringSSL(const std::filesystem::path& openssl_lib) {
  if (absl::StrContains(openssl_lib.string(), kLibNettyTcnativePrefix)) {
    return true;
  }

  return false;
}

StatusOr<struct openssl_symaddrs_t> OpenSSLSymAddrs(RawFptrManager* fptrManager,
                                                    const std::filesystem::path& openssl_lib,
                                                    uint32_t pid) {
  // Some useful links, for different OpenSSL versions:
  // 1.1.0a:
  // https://github.com/openssl/openssl/blob/ac2c44c6289f9716de4c4beeb284a818eacde517/<filename>
  // 1.1.0l:
  // https://github.com/openssl/openssl/blob/7ea5bd2b52d0e81eaef3d109b3b12545306f201c/<filename>
  // 1.1.1a:
  // https://github.com/openssl/openssl/blob/d1c28d791a7391a8dc101713cd8646df96491d03/<filename>
  // 1.1.1e:
  // https://github.com/openssl/openssl/blob/a61eba4814fb748ad67e90e81c005ffb09b67d3d/<filename>

  // Offset of rbio in struct ssl_st.
  // Struct is defined in ssl/ssl_local.h, ssl/ssl_locl.h, ssl/ssl_lcl.h, depending on the version.
  // Verified to be valid for following versions:
  //  - 1.1.0a to 1.1.0k
  //  - 1.1.1a to 1.1.1e
  constexpr int32_t kSSL_RBIO_offset = 0x10;

  // BoringSSL was originally derived from OpenSSL 1.0.2. For now we
  // are only supporting the offsets of its current release, which tracks
  // OpenSSL 1.1.0 at this time (Sept 2022). See it's PORTING.md doc for
  // more details.
  // https://github.com/google/boringssl/blob/0cc51a793eef6b5295b9e0de8aafb1d87a39e210/PORTING.md
  //
  // TODO(yzhao): Determine the offsets for BoringSSL's openssl 1.0.x compatibility.
  // See https://github.com/pixie-io/pixie/issues/588 for more details.
  //
  // These were calculated from compiling libnetty_tcnative locally
  // with symbols and attaching gdb to walk the data structures.
  // https://pixie-community.slack.com/files/U027UA1MRPA/F03FA23U8FQ/untitled.txt
  constexpr int32_t kBoringSSL_RBIO_offset = 0x18;
  constexpr int32_t kBoringSSL_1_1_1_RBIO_num_offset = 0x18;

  // Offset of num in struct bio_st.
  // Struct is defined in crypto/bio/bio_lcl.h, crypto/bio/bio_local.h depending on the version.
  //  - In 1.1.1a to 1.1.1e, the offset appears to be 0x30
  //  - In 1.1.0, the value appears to be 0x28.
  constexpr int32_t kOpenSSL_1_1_0_RBIO_num_offset = 0x28;
  constexpr int32_t kOpenSSL_1_1_1_RBIO_num_offset = 0x30;

  struct openssl_symaddrs_t symaddrs;
  symaddrs.SSL_rbio_offset = kSSL_RBIO_offset;

  PX_ASSIGN_OR_RETURN(uint32_t openssl_fix_sub_version,
                      OpenSSLFixSubversionNum(fptrManager, openssl_lib, pid));

  if (!IsBoringSSL(openssl_lib)) {
    switch (openssl_fix_sub_version) {
      case 0:
        symaddrs.RBIO_num_offset = kOpenSSL_1_1_0_RBIO_num_offset;
        break;
      case 1:
        symaddrs.RBIO_num_offset = kOpenSSL_1_1_1_RBIO_num_offset;
        break;
      default:
        // Supported versions are checked in function OpenSSLFixSubversionNum(),
        // should not fall through to here, ever.
        DCHECK(false);
        return error::Internal("Unsupported openssl_fix_sub_version: $0", openssl_fix_sub_version);
    }
  } else {
    switch (openssl_fix_sub_version) {
      case 1:
        symaddrs.RBIO_num_offset = kBoringSSL_1_1_1_RBIO_num_offset;
        symaddrs.SSL_rbio_offset = kBoringSSL_RBIO_offset;
        break;
      default:
        // Supported versions are checked in function OpenSSLFixSubversionNum(),
        // should not fall through to here, ever.
        DCHECK(false);
        return error::Internal("Unsupported openssl_fix_sub_version: $0", openssl_fix_sub_version);
    }
  }

  // Using GDB to confirm member offsets on OpenSSL 1.1.1:
  // (gdb) p s
  // $18 = (SSL *) 0x55ea646953c0
  // (gdb) p &s.rbio
  // $22 = (BIO **) 0x55ea646953d0
  // (gdb) p s.rbio
  // $23 = (BIO *) 0x55ea64698b10
  // (gdb) p &s.rbio.num
  // $24 = (int *) 0x55ea64698b40
  // (gdb) p s.rbio.num
  // $25 = 3
  // (gdb) p &s.wbio
  // $26 = (BIO **) 0x55ea646953d8
  // (gdb) p s.wbio
  // $27 = (BIO *) 0x55ea64698b10
  // (gdb) p &s.wbio.num
  // $28 = (int *) 0x55ea64698b40
  // (gdb) p s.wbio.num
  return symaddrs;
}

// Instructions of get symbol offsets for nodejs.
//   git clone nodejs repo.
//   git checkout v<version>  # Checkout the tagged release
//   ./configure --debug && make -j8  # build the debug version
//   sudo out/Debug/node src/stirling/.../containers/ssl/https_server.js
//   Launch stirling_wrapper, log the output of NodeTLSWrapSymAddrsFromDwarf() from inside
//   UProbeManager::UpdateNodeTLSWrapSymAddrs().
constexpr struct node_tlswrap_symaddrs_t kNodeSymaddrsV12_3_1 = {
    .TLSWrap_StreamListener_offset = 0x0130,
    .StreamListener_stream_offset = 0x08,
    .StreamBase_StreamResource_offset = 0x00,
    .LibuvStreamWrap_StreamBase_offset = 0x50,
    .LibuvStreamWrap_stream_offset = 0x90,
    .uv_stream_s_io_watcher_offset = 0x88,
    .uv__io_s_fd_offset = 0x30,
};

constexpr struct node_tlswrap_symaddrs_t kNodeSymaddrsV12_16_2 = {
    .TLSWrap_StreamListener_offset = 0x138,
    .StreamListener_stream_offset = 0x08,
    .StreamBase_StreamResource_offset = 0x00,
    .LibuvStreamWrap_StreamBase_offset = 0x58,
    .LibuvStreamWrap_stream_offset = 0x98,
    .uv_stream_s_io_watcher_offset = 0x88,
    .uv__io_s_fd_offset = 0x30,
};

constexpr struct node_tlswrap_symaddrs_t kNodeSymaddrsV13_0_0 = {
    .TLSWrap_StreamListener_offset = 0x130,
    .StreamListener_stream_offset = 0x8,
    .StreamBase_StreamResource_offset = 0x00,
    .LibuvStreamWrap_StreamBase_offset = 0x50,
    .LibuvStreamWrap_stream_offset = 0x90,
    .uv_stream_s_io_watcher_offset = 0x88,
    .uv__io_s_fd_offset = 0x30,
};

constexpr struct node_tlswrap_symaddrs_t kNodeSymaddrsV13_2_0 = {
    .TLSWrap_StreamListener_offset = 0x138,
    .StreamListener_stream_offset = 0x08,
    .StreamBase_StreamResource_offset = 0x00,
    .LibuvStreamWrap_StreamBase_offset = 0x58,
    .LibuvStreamWrap_stream_offset = 0x98,
    .uv_stream_s_io_watcher_offset = 0x88,
    .uv__io_s_fd_offset = 0x30,
};

constexpr struct node_tlswrap_symaddrs_t kNodeSymaddrsV13_10_1 = {
    .TLSWrap_StreamListener_offset = 0x140,
    .StreamListener_stream_offset = 0x8,
    .StreamBase_StreamResource_offset = 0x00,
    .LibuvStreamWrap_StreamBase_offset = 0x60,
    .LibuvStreamWrap_stream_offset = 0xa0,
    .uv_stream_s_io_watcher_offset = 0x88,
    .uv__io_s_fd_offset = 0x30,
};

constexpr struct node_tlswrap_symaddrs_t kNodeSymaddrsV14_5_0 = {
    .TLSWrap_StreamListener_offset = 0x138,
    .StreamListener_stream_offset = 0x08,
    .StreamBase_StreamResource_offset = 0x00,
    .LibuvStreamWrap_StreamBase_offset = 0x58,
    .LibuvStreamWrap_stream_offset = 0x98,
    .uv_stream_s_io_watcher_offset = 0x88,
    .uv__io_s_fd_offset = 0x30,
};

// This works for version from 15.0 to 16.9 as tested. Versions newer than 16.9 should still be
// compatible, but requires testing.
constexpr struct node_tlswrap_symaddrs_t kNodeSymaddrsV15_0_0 = {
    .TLSWrap_StreamListener_offset = 0x78,
    .StreamListener_stream_offset = 0x08,
    .StreamBase_StreamResource_offset = 0x00,
    .LibuvStreamWrap_StreamBase_offset = 0x58,
    .LibuvStreamWrap_stream_offset = 0x98,
    .uv_stream_s_io_watcher_offset = 0x88,
    .uv__io_s_fd_offset = 0x30,
};

StatusOr<struct node_tlswrap_symaddrs_t> NodeTLSWrapSymAddrsFromVersion(const SemVer& ver) {
  LOG(INFO) << "Getting symbol offsets for version: " << ver.ToString();
  static const std::map<SemVer, struct node_tlswrap_symaddrs_t> kNodeVersionSymaddrs = {
      {SemVer{12, 3, 1}, kNodeSymaddrsV12_3_1},   {SemVer{12, 16, 2}, kNodeSymaddrsV12_16_2},
      {SemVer{13, 0, 0}, kNodeSymaddrsV13_0_0},   {SemVer{13, 2, 0}, kNodeSymaddrsV13_2_0},
      {SemVer{13, 10, 1}, kNodeSymaddrsV13_10_1}, {SemVer{14, 5, 0}, kNodeSymaddrsV14_5_0},
      {SemVer{15, 0, 0}, kNodeSymaddrsV15_0_0},
  };
  auto iter = Floor(kNodeVersionSymaddrs, ver);
  if (iter == kNodeVersionSymaddrs.end()) {
    return error::NotFound("Found no symbol offsets for version '$0'", ver.ToString());
  }
  return iter->second;
}

StatusOr<struct node_tlswrap_symaddrs_t> NodeTLSWrapSymAddrsFromDwarf(DwarfReader* dwarf_reader) {
  struct node_tlswrap_symaddrs_t symaddrs = {};

  PX_ASSIGN_OR_RETURN(symaddrs.TLSWrap_StreamListener_offset,
                      dwarf_reader->GetClassParentOffset("TLSWrap", "StreamListener"));

  PX_ASSIGN_OR_RETURN(symaddrs.StreamListener_stream_offset,
                      dwarf_reader->GetClassMemberOffset("StreamListener", "stream_"));

  PX_ASSIGN_OR_RETURN(symaddrs.StreamBase_StreamResource_offset,
                      dwarf_reader->GetClassParentOffset("StreamBase", "StreamResource"));

  PX_ASSIGN_OR_RETURN(symaddrs.LibuvStreamWrap_StreamBase_offset,
                      dwarf_reader->GetClassParentOffset("LibuvStreamWrap", "StreamBase"));

  PX_ASSIGN_OR_RETURN(symaddrs.LibuvStreamWrap_stream_offset,
                      dwarf_reader->GetClassMemberOffset("LibuvStreamWrap", "stream_"));

  PX_ASSIGN_OR_RETURN(symaddrs.uv_stream_s_io_watcher_offset,
                      dwarf_reader->GetStructMemberOffset("uv_stream_s", "io_watcher"));

  PX_ASSIGN_OR_RETURN(symaddrs.uv__io_s_fd_offset,
                      dwarf_reader->GetStructMemberOffset("uv__io_s", "fd"));

  return symaddrs;
}

StatusOr<struct node_tlswrap_symaddrs_t> NodeTLSWrapSymAddrs(const std::filesystem::path& node_exe,
                                                             const SemVer& ver) {
  // Indexing is disabled, because nodejs has 700+MB debug info file, and it takes >100 seconds to
  // index them.
  //
  // TODO(yzhao): We can implement "selective caching". The input needs to be a collection of symbol
  // patterns, which means only indexing the matched symbols.
  auto dwarf_reader_or = DwarfReader::CreateWithoutIndexing(node_exe);

  // Creation might fail if source language cannot be detected, which means that there is no dwarf
  // info.
  if (dwarf_reader_or.ok()) {
    auto symaddrs_or = NodeTLSWrapSymAddrsFromDwarf(dwarf_reader_or.ValueOrDie().get());
    if (symaddrs_or.ok()) {
      return symaddrs_or.ConsumeValueOrDie();
    }
  }

  // Try to lookup hard-coded symbol offsets with version.
  auto symaddrs_or = NodeTLSWrapSymAddrsFromVersion(ver);
  if (symaddrs_or.ok()) {
    return symaddrs_or.ConsumeValueOrDie();
  }

  return error::NotFound("Nodejs version cannot be older than 12.3.1, got '$0'", ver.ToString());
}

}  // namespace stirling
}  // namespace px
