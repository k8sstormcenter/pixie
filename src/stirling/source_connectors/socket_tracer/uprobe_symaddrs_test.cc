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

#include <dlfcn.h>
#include <openssl/sha.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/strings/escaping.h>

#include "src/common/testing/temp_dir.h"
#include "src/common/testing/testing.h"
#include "src/stirling/obj_tools/dwarf_reader.h"
#include "src/stirling/obj_tools/elf_reader.h"
#include "src/stirling/obj_tools/go_syms.h"
#include "src/stirling/source_connectors/socket_tracer/go_binary_cache.h"
#include "src/stirling/source_connectors/socket_tracer/uprobe_symaddrs.h"
#include "src/stirling/testing/go_https_server_fixture.h"

namespace px {
namespace stirling {

using ::px::stirling::testing::GoHTTPSServerFixture;

using obj_tools::DwarfReader;
using obj_tools::ElfReader;
using obj_tools::SymbolMatchType;

class UprobeSymaddrsTest : public ::testing::Test {
 protected:
  void SetUp() {
    std::filesystem::path p = px::testing::BazelRunfilePath(kGoGRPCServer);
    ASSERT_OK_AND_ASSIGN(dwarf_reader_, DwarfReader::CreateIndexingAll(p));
    offset_locator_ = std::make_unique<GoOffsetLocator>(GoOffsetLocator(
        dwarf_reader_.get(), struct_offsets_, function_args_, build_info_, go_version_));
    ASSERT_OK_AND_ASSIGN(elf_reader_, ElfReader::Create(p));
  }

  static inline constexpr std::string_view kGoGRPCServer =
      "src/stirling/testing/demo_apps/go_grpc_tls_pl/server/golang_1_24_grpc_tls_server_binary";

  std::unique_ptr<DwarfReader> dwarf_reader_;
  std::unique_ptr<GoOffsetLocator> offset_locator_;
  StructOffsetMap struct_offsets_;
  FunctionArgMap function_args_;
  obj_tools::BuildInfo build_info_;
  std::string go_version_ = "1.19.0";
  std::unique_ptr<ElfReader> elf_reader_;
};

TEST_F(UprobeSymaddrsTest, GoCommonSymAddrs) {
  ASSERT_OK_AND_ASSIGN(struct go_common_symaddrs_t symaddrs,
                       GoCommonSymAddrs(elf_reader_.get(), offset_locator_.get()));

  // Check a few interface types.
  EXPECT_NE(symaddrs.tls_Conn, -1);
  EXPECT_NE(symaddrs.tls_Conn, 0);

  // Check some member offsets.
  // The values may change when golang version is updated.
  // If the test breaks because of that, just update the numbers here.
  EXPECT_EQ(symaddrs.FD_Sysfd_offset, 16);
  EXPECT_EQ(symaddrs.tlsConn_conn_offset, 0);
  EXPECT_EQ(symaddrs.g_goid_offset, 160);
}

TEST_F(UprobeSymaddrsTest, GoHTTP2SymAddrs) {
  ASSERT_OK_AND_ASSIGN(struct go_http2_symaddrs_t symaddrs,
                       GoHTTP2SymAddrs(elf_reader_.get(), offset_locator_.get()));

  // Check a few interface types.
  EXPECT_NE(symaddrs.transport_bufWriter, -1);
  EXPECT_NE(symaddrs.transport_bufWriter, 0);

  // Check some member offsets.
  // The values may change when golang version is updated.
  // If the test breaks because of that, just update the numbers here.
  EXPECT_EQ(symaddrs.http2Framer_WriteDataPadded_f_loc,
            (location_t{.type = kLocationTypeRegisters, .offset = 0}));
  EXPECT_EQ(symaddrs.writeHeader_hf_ptr_loc,
            (location_t{.type = kLocationTypeRegisters, .offset = 24}));
}

TEST_F(UprobeSymaddrsTest, GoTLSSymAddrs) {
  ASSERT_OK_AND_ASSIGN(struct go_tls_symaddrs_t symaddrs, GoTLSSymAddrs(offset_locator_.get()));

  // Check some member offsets.
  // The values may change when golang version is updated.
  // If the test breaks because of that, just update the numbers here.
  EXPECT_EQ(symaddrs.Write_c_loc, (location_t{.type = kLocationTypeRegisters, .offset = 0}));
  EXPECT_EQ(symaddrs.Write_b_loc, (location_t{.type = kLocationTypeRegisters, .offset = 8}));
  EXPECT_EQ(symaddrs.Read_c_loc, (location_t{.type = kLocationTypeRegisters, .offset = 0}));
  EXPECT_EQ(symaddrs.Read_b_loc, (location_t{.type = kLocationTypeRegisters, .offset = 8}));
}

// Note that DwarfReader cannot be created if there is no dwarf info.
TEST(UprobeSymaddrsNodeTest, TLSWrapSymAddrsFromDwarfInfo) {
  std::filesystem::path p =
      px::testing::BazelRunfilePath("src/stirling/testing/demo_apps/node/node_debug/node_debug");
  ASSERT_OK_AND_ASSIGN(struct node_tlswrap_symaddrs_t symaddrs, NodeTLSWrapSymAddrs(p, {0, 0, 0}));
  EXPECT_EQ(symaddrs.TLSWrap_StreamListener_offset, 0x08);
  EXPECT_EQ(symaddrs.StreamListener_stream_offset, 0x08);
  EXPECT_EQ(symaddrs.StreamBase_StreamResource_offset, 0x00);
  EXPECT_EQ(symaddrs.LibuvStreamWrap_StreamBase_offset, 0x00);
  EXPECT_EQ(symaddrs.LibuvStreamWrap_stream_offset, 0x08);
  EXPECT_EQ(symaddrs.uv_stream_s_io_watcher_offset, 0x00);
  EXPECT_EQ(symaddrs.uv__io_s_fd_offset, 0x04);
}

StructOffsetMap empty_struct_map;
FunctionArgMap empty_fn_arg_map;
obj_tools::BuildInfo empty_build_info;

TEST(GoOffsetLocator, GetStructMemberOffsetNoDWARFMissingStruct) {
  auto offset_locator =
      GoOffsetLocator(nullptr, empty_struct_map, empty_fn_arg_map, empty_build_info, "");
  auto status = offset_locator.GetStructMemberOffset("runtime.g", "goid");
  EXPECT_FALSE(status.ok());
}

// NOLINTNEXTLINE: runtime/string
std::string go_version = "1.19.0";
// NOLINTNEXTLINE: runtime/string
std::string golang_x_net_version = "v1.0.0";

auto struct_map = StructOffsetMap{
    {
        "runtime.g",
        {"std", {{"goid", {{go_version, 152}}}}},
    },
    {
        "golang.org/x/net/http2.DataFrame",
        {"golang.org/x/net", {{"data", {{golang_x_net_version.substr(1), 16}}}}},
    },
};

TEST(GoOffsetLocator, GetStructMemberOffsetNoDWARFMissingMember) {
  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, empty_fn_arg_map, empty_build_info, go_version);
  EXPECT_FALSE(offset_locator.GetStructMemberOffset("runtime.g", "missing_member").ok());
}

TEST(GoOffsetLocator, GetStructMemberOffsetNoDWARFMissingVersion) {
  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, empty_fn_arg_map, empty_build_info, "1.18.0");
  EXPECT_FALSE(offset_locator.GetStructMemberOffset("runtime.g", "goid").ok());
}

TEST(GoOffsetLocator, GetStructMemberOffsetNoDWARFSuccessfulLookupStdlib) {
  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, empty_fn_arg_map, empty_build_info, go_version);

  ASSERT_OK_AND_ASSIGN(uint64_t offset, offset_locator.GetStructMemberOffset("runtime.g", "goid"));
  EXPECT_EQ(offset, 152);
}

TEST(GoOffsetLocator, GetStructMemberOffsetNoDWARFSuccessfulLookupGolangXNet) {
  obj_tools::BuildInfo build_info;
  build_info.deps.push_back(
      obj_tools::Module{"golang.org/x/net", golang_x_net_version, "", nullptr});
  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, empty_fn_arg_map, build_info, go_version);

  ASSERT_OK_AND_ASSIGN(uint64_t offset, offset_locator.GetStructMemberOffset(
                                            "golang.org/x/net/http2.DataFrame", "data"));
  EXPECT_EQ(offset, 16);
}

TEST(GoOffsetLocator, GetStructMemberOffsetNoDWARFUsesReplacedModuleVersion) {
  auto replaced_struct_map = StructOffsetMap{
      {
          "golang.org/x/net/http2.DataFrame",
          {"golang.org/x/net", {{"data", {{"0.55.0", 24}, {"0.57.0", 32}}}}},
      },
  };
  obj_tools::BuildInfo build_info;
  build_info.deps.push_back(obj_tools::Module{"golang.org/x/net", "v0.57.0", "",
                                              std::make_unique<obj_tools::Module>(obj_tools::Module{
                                                  "golang.org/x/net", "v0.55.0", "", nullptr})});
  auto offset_locator =
      GoOffsetLocator(nullptr, replaced_struct_map, empty_fn_arg_map, build_info, go_version);

  ASSERT_OK_AND_ASSIGN(uint64_t offset, offset_locator.GetStructMemberOffset(
                                            "golang.org/x/net/http2.DataFrame", "data"));
  EXPECT_EQ(offset, 24);
}

TEST(GoOffsetLocator, GetFunctionArgInfoNoDWARFMissingFunction) {
  auto offset_locator =
      GoOffsetLocator(nullptr, empty_struct_map, empty_fn_arg_map, empty_build_info, go_version);
  auto status = offset_locator.GetFunctionArgInfo("missing_func");
  EXPECT_FALSE(status.ok());
}

FunctionArgMap GetFunctionArgMap() {
  auto var_location = obj_tools::VarLocation{obj_tools::LocationType::kRegister, 8};
  FunctionArgMap fn_arg_map;
  fn_arg_map["crypto/tls.(*Conn).Read"] = std::make_pair("std", FuncVersionMap{});
  fn_arg_map["crypto/tls.(*Conn).Read"].second["b"][go_version] =
      std::make_unique<obj_tools::VarLocation>(var_location);
  return fn_arg_map;
}

TEST(GoOffsetLocator, GetFunctionArgInfoNoDWARFMissingVersion) {
  FunctionArgMap fn_arg_map = GetFunctionArgMap();
  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, fn_arg_map, empty_build_info, "1.18.0");
  auto status = offset_locator.GetFunctionArgInfo("crypto/tls.(*Conn).Write");
  EXPECT_FALSE(status.ok());
}

TEST(GoOffsetLocator, GetStructMemberOffsetNoDWARFUnknownLocation) {
  auto var_location = obj_tools::VarLocation{obj_tools::LocationType::kUnknown, -1};
  auto fn_arg_map = GetFunctionArgMap();
  fn_arg_map["crypto/tls.(*Conn).Read"].second["b"][go_version] =
      std::make_unique<obj_tools::VarLocation>(var_location);

  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, fn_arg_map, empty_build_info, go_version);

  ASSERT_OK_AND_ASSIGN(auto args, offset_locator.GetFunctionArgInfo("crypto/tls.(*Conn).Read"));
  EXPECT_NE(args.find("b"), args.end());
  auto& arg_info = args["b"];
  EXPECT_EQ(arg_info.location.loc_type, obj_tools::LocationType::kUnknown);
  EXPECT_EQ(arg_info.location.offset, -1);
}

TEST(GoOffsetLocator, GetStructMemberOffsetNoDWARFNullLocation) {
  FunctionArgMap fn_arg_map = GetFunctionArgMap();
  fn_arg_map["crypto/tls.(*Conn).Read"].second["b"][go_version] = nullptr;

  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, fn_arg_map, empty_build_info, go_version);

  auto status = offset_locator.GetFunctionArgInfo("crypto/tls.(*Conn).Read");
  EXPECT_FALSE(status.ok());
}

TEST(GoOffsetLocator, GetFunctionArgInfoNoDWARFSuccessfulLookup) {
  FunctionArgMap fn_arg_map = GetFunctionArgMap();
  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, fn_arg_map, empty_build_info, go_version);

  ASSERT_OK_AND_ASSIGN(auto args, offset_locator.GetFunctionArgInfo("crypto/tls.(*Conn).Read"));
  EXPECT_NE(args.find("b"), args.end());
  auto& arg_info = args["b"];
  EXPECT_EQ(arg_info.location.loc_type, obj_tools::LocationType::kRegister);
  EXPECT_EQ(arg_info.location.offset, 8);
}

static inline constexpr std::string_view kGoOffsetgenFile =
    "src/stirling/source_connectors/socket_tracer/testdata/go_offsetgen.json";

TEST(ParseGoOffsetgenFileTest, ParseGoStructsObject) {
  ParseGoOffsetgenFile(std::string(kGoOffsetgenFile));
  auto& struct_offsets = GetGoStructOffsets();
  EXPECT_GT(struct_offsets.size(), 0);

  // Assert offsets for std package
  EXPECT_EQ(struct_offsets["runtime.g"].first, "std");
  EXPECT_EQ(struct_offsets["runtime.g"].second["goid"]["1.19.0"], 152);
  EXPECT_EQ(struct_offsets["runtime.g"].second["goid"]["1.24.1"], 160);

  EXPECT_EQ(struct_offsets["runtime.hmap"].first, "std");
  EXPECT_EQ(struct_offsets["runtime.hmap"].second["buckets"]["1.19.0"], 16);
  // Check that null offsets are handled correctly.
  EXPECT_EQ(struct_offsets["runtime.hmap"].second["buckets"]["1.24.1"], -1);

  // Check non std packages are handled correctly.
  EXPECT_EQ(struct_offsets["google.golang.org/grpc/internal/transport.http2Client"].first,
            "google.golang.org/grpc");
  EXPECT_EQ(struct_offsets["google.golang.org/grpc/internal/transport.http2Client"]
                .second["conn"]["1.0.0"],
            -1);
  EXPECT_EQ(struct_offsets["google.golang.org/grpc/internal/transport.http2Client"]
                .second["conn"]["1.57.2"],
            136);
}

TEST(ParseGoOffsetgenFileTest, ParseGoFuncsObject) {
  ParseGoOffsetgenFile(std::string(kGoOffsetgenFile));
  auto& function_args = GetGoFunctionArgOffsets();
  EXPECT_GT(function_args.size(), 0);

  EXPECT_EQ(function_args["crypto/tls.(*Conn).Read"].first, "std");

  EXPECT_EQ(function_args["google.golang.org/grpc/internal/transport.(*http2Client).operateHeaders"]
                .first,
            "google.golang.org/grpc");
  auto null_loc = std::move(
      function_args["google.golang.org/grpc/internal/transport.(*http2Client).operateHeaders"]
          .second["frame"]["1.0.0"]);
  EXPECT_TRUE(null_loc != nullptr);
  EXPECT_EQ(null_loc->loc_type, obj_tools::LocationType::kUnknown);
  EXPECT_EQ(null_loc->offset, -1);

  auto loc = std::move(
      function_args["google.golang.org/grpc/internal/transport.(*http2Client).operateHeaders"]
          .second["frame"]["1.40.0"]);
  EXPECT_TRUE(loc != nullptr);
  EXPECT_EQ(loc->loc_type, obj_tools::LocationType::kRegister);
  EXPECT_EQ(loc->offset, 8);
}

TEST(ResolveOffsetVersion, ExactMatch) {
  EXPECT_EQ(ResolveOffsetVersion({"1.24.0", "1.24.3"}, "1.24.3", true), "1.24.3");
}

TEST(ResolveOffsetVersion, LatestOlderPatchOfSameMinor) {
  EXPECT_EQ(ResolveOffsetVersion({"1.23.9", "1.24.0", "1.24.3"}, "1.24.6", true), "1.24.3");
  EXPECT_EQ(ResolveOffsetVersion({"1.24.0", "1.24.3"}, "1.24.1", true), "1.24.0");
}

TEST(ResolveOffsetVersion, NewerPatchOfSameMinorWhenNoOlderOne) {
  EXPECT_EQ(ResolveOffsetVersion({"1.24.3", "1.25.1"}, "1.24.0", true), "1.24.3");
}

TEST(ResolveOffsetVersion, NoFallbackAcrossMinorForStd) {
  EXPECT_EQ(ResolveOffsetVersion({"1.23.9", "1.24.3"}, "1.25.1", true), std::nullopt);
}

TEST(ResolveOffsetVersion, LatestOlderVersionForModules) {
  EXPECT_EQ(ResolveOffsetVersion({"0.38.0", "0.40.0"}, "0.47.0", false), "0.40.0");
  EXPECT_EQ(ResolveOffsetVersion({"0.38.0", "0.40.0"}, "0.39.1", false), "0.38.0");
  EXPECT_EQ(ResolveOffsetVersion({"0.38.0", "0.40.0"}, "0.1.0", false), std::nullopt);
}

TEST(ResolveOffsetVersion, IgnoresUnparsableVersions) {
  EXPECT_EQ(ResolveOffsetVersion({"bogus", "1.24.3"}, "1.24.6", true), "1.24.3");
  EXPECT_EQ(ResolveOffsetVersion({"1.24.3"}, "bogus", true), std::nullopt);
}

TEST(GoOffsetLocator, StructOffsetFallsBackToSameMinor) {
  std::string version = "1.19.7";
  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, empty_fn_arg_map, empty_build_info, version);
  ASSERT_OK_AND_ASSIGN(uint64_t offset, offset_locator.GetStructMemberOffset("runtime.g", "goid"));
  EXPECT_EQ(offset, 152);
}

TEST(GoOffsetLocator, FunctionArgFallsBackToSameMinor) {
  FunctionArgMap fn_arg_map = GetFunctionArgMap();
  std::string version = "1.19.7";
  auto offset_locator = GoOffsetLocator(nullptr, struct_map, fn_arg_map, empty_build_info, version);
  ASSERT_OK_AND_ASSIGN(auto args, offset_locator.GetFunctionArgInfo("crypto/tls.(*Conn).Read"));
  ASSERT_NE(args.find("b"), args.end());
  EXPECT_EQ(args["b"].location.offset, 8);
}

TEST(GoOffsetLocator, FunctionArgSkipsArgsWithoutVersion) {
  FunctionArgMap fn_arg_map = GetFunctionArgMap();
  fn_arg_map["crypto/tls.(*Conn).Read"].second["fh"]["1.26.7"] =
      std::make_unique<obj_tools::VarLocation>(
          obj_tools::VarLocation{obj_tools::LocationType::kRegister, 8});
  std::string version = "1.19.7";
  auto offset_locator = GoOffsetLocator(nullptr, struct_map, fn_arg_map, empty_build_info, version);
  ASSERT_OK_AND_ASSIGN(auto args, offset_locator.GetFunctionArgInfo("crypto/tls.(*Conn).Read"));
  EXPECT_EQ(args.size(), 1);
  EXPECT_NE(args.find("b"), args.end());
}

TEST(GoOffsetLocator, StdVendoredStructUsesGoVersion) {
  auto std_vendored_struct_map = StructOffsetMap{
      {
          "vendor/golang.org/x/net/http2/hpack.HeaderField",
          {"std", {{"Value", {{go_version, 16}}}}},
      },
  };
  auto offset_locator = GoOffsetLocator(nullptr, std_vendored_struct_map, empty_fn_arg_map,
                                        empty_build_info, go_version);
  offset_locator.set_vendor_prefix("vendor/");
  ASSERT_OK_AND_ASSIGN(uint64_t offset,
                       offset_locator.GetStructMemberOffset(
                           "vendor/golang.org/x/net/http2/hpack.HeaderField", "Value"));
  EXPECT_EQ(offset, 16);
}

TEST(GoOffsetLocator, StdVendoredFunctionUsesGoVersion) {
  FunctionArgMap fn_arg_map;
  fn_arg_map["vendor/golang.org/x/net/http2/hpack.(*Encoder).WriteField"] =
      std::make_pair("std", FuncVersionMap{});
  fn_arg_map["vendor/golang.org/x/net/http2/hpack.(*Encoder).WriteField"].second["f"][go_version] =
      std::make_unique<obj_tools::VarLocation>(
          obj_tools::VarLocation{obj_tools::LocationType::kRegister, 8});
  auto offset_locator =
      GoOffsetLocator(nullptr, struct_map, fn_arg_map, empty_build_info, go_version);
  offset_locator.set_vendor_prefix("vendor/");
  ASSERT_OK_AND_ASSIGN(auto args, offset_locator.GetFunctionArgInfo(
                                      "vendor/golang.org/x/net/http2/hpack.(*Encoder).WriteField"));
  ASSERT_NE(args.find("f"), args.end());
  EXPECT_EQ(args["f"].location.offset, 8);
}

constexpr std::string_view kOffsetgenOffsetsFile = "src/stirling/offsetgen_offsets.json";

const std::vector<std::pair<std::string_view, std::string_view>> kStdStructMembers = {
    {"runtime.g", "goid"},
    {"internal/poll.FD", "Sysfd"},
    {"crypto/tls.Conn", "conn"},
    {"net/http.http2serverConn", "conn"},
    {"net/http.http2serverConn", "hpackEncoder"},
    {"net/http.http2HeadersFrame", "http2FrameHeader"},
    {"net/http.http2FrameHeader", "Type"},
    {"net/http.http2FrameHeader", "Flags"},
    {"net/http.http2FrameHeader", "StreamID"},
    {"net/http.http2DataFrame", "data"},
    {"net/http.http2writeResHeaders", "streamID"},
    {"net/http.http2writeResHeaders", "endStream"},
    {"net/http.http2MetaHeadersFrame", "http2HeadersFrame"},
    {"net/http.http2MetaHeadersFrame", "Fields"},
    {"net/http.http2Framer", "w"},
    {"net/http.http2bufferedWriter", "w"},
    {"net/http.http2bufferedWriter", "conn"},
};

const std::vector<std::string_view> kStdFuncs = {
    "crypto/tls.(*Conn).Write",
    "crypto/tls.(*Conn).Read",
    "net/http.(*http2Framer).WriteDataPadded",
    "net/http.(*http2Framer).checkFrameOrder",
    "net/http.(*http2writeResHeaders).writeFrame",
    "net/http.(*http2serverConn).processHeaders",
};

class GoFixtureTest : public ::testing::TestWithParam<std::string_view> {
 protected:
  void SetUp() override {
    ParseGoOffsetgenFile(px::testing::BazelRunfilePath(kOffsetgenOffsetsFile), &struct_offsets_,
                         &function_args_);
    ASSERT_GT(struct_offsets_.size(), 0);

    unstripped_path_ = GoHTTPSServerFixture::Path(GetParam());
    stripped_path_ = GoHTTPSServerFixture::StrippedPath(GetParam());
    ASSERT_OK_AND_ASSIGN(unstripped_elf_, ElfReader::Create(unstripped_path_));
    ASSERT_OK_AND_ASSIGN(stripped_elf_, ElfReader::Create(stripped_path_));
  }

  StructOffsetMap struct_offsets_;
  FunctionArgMap function_args_;
  std::string unstripped_path_;
  std::string stripped_path_;
  std::unique_ptr<ElfReader> unstripped_elf_;
  std::unique_ptr<ElfReader> stripped_elf_;
};

TEST_P(GoFixtureTest, AnalyzeStrippedBinaryWithoutDwarf) {
  ASSERT_OK_AND_ASSIGN(GoBinaryInfo info, AnalyzeGoBinary(stripped_path_, stripped_elf_.get()));
  EXPECT_TRUE(info.dwarf_reader == nullptr);
  std::string minor(GetParam());
  std::replace(minor.begin(), minor.end(), '_', '.');
  EXPECT_TRUE(absl::StartsWith(info.go_version, absl::StrCat(minor, "."))) << info.go_version;
  EXPECT_NE(stripped_elf_->SymbolAddress("go:itab.*net.TCPConn,net.Conn"), std::nullopt);
  ASSERT_OK_AND_ASSIGN(auto funcs, stripped_elf_->ListFuncSymbols("crypto/tls.(*Conn).Write",
                                                                  SymbolMatchType::kSuffix));
  EXPECT_EQ(funcs.size(), 1);
}

TEST_P(GoFixtureTest, AnalyzeUnstrippedBinaryWithDwarf) {
  ASSERT_OK_AND_ASSIGN(GoBinaryInfo info, AnalyzeGoBinary(unstripped_path_, unstripped_elf_.get()));
  EXPECT_TRUE(info.dwarf_reader != nullptr);
}

TEST_P(GoFixtureTest, AnalyzeWithDwarfParsingDisabled) {
  PX_SET_FOR_SCOPE(FLAGS_disable_dwarf_parsing, true);
  ASSERT_OK_AND_ASSIGN(GoBinaryInfo info, AnalyzeGoBinary(unstripped_path_, unstripped_elf_.get()));
  EXPECT_TRUE(info.dwarf_reader == nullptr);
}

TEST_P(GoFixtureTest, CheckFrameOrderHeaderArgIsNotUsedAsFrame) {
  ASSERT_OK_AND_ASSIGN(GoBinaryInfo info, AnalyzeGoBinary(stripped_path_, stripped_elf_.get()));
  auto& args = function_args_["net/http.(*http2Framer).checkFrameOrder"].second;
  args.erase("f");
  args["fh"][info.go_version] = std::make_unique<obj_tools::VarLocation>(
      obj_tools::VarLocation{obj_tools::LocationType::kRegister, 8});
  GoOffsetLocator from_table(nullptr, struct_offsets_, function_args_, info.build_info,
                             info.go_version);

  ASSERT_OK_AND_ASSIGN(auto h2, GoHTTP2SymAddrs(stripped_elf_.get(), &from_table));
  EXPECT_EQ(h2.http2Framer_checkFrameOrder_f_loc.type, kLocationTypeInvalid);
}

TEST_P(GoFixtureTest, ReadFrameForHeaderLocationsComeFromOffsetTable) {
  ASSERT_OK_AND_ASSIGN(GoBinaryInfo info, AnalyzeGoBinary(stripped_path_, stripped_elf_.get()));
  for (std::string_view fn : {"net/http.(*http2Framer).ReadFrameForHeader",
                              "golang.org/x/net/http2.(*Framer).ReadFrameForHeader"}) {
    auto& [pkg, args] = function_args_[std::string(fn)];
    pkg = absl::StartsWith(fn, "net/http") ? "std" : "golang.org/x/net";
    args["fr"][info.go_version] = std::make_unique<obj_tools::VarLocation>(
        obj_tools::VarLocation{obj_tools::LocationType::kRegister, 0});
    args["~r0"][info.go_version] = std::make_unique<obj_tools::VarLocation>(
        obj_tools::VarLocation{obj_tools::LocationType::kRegister, 8});
  }
  obj_tools::BuildInfo build_info;
  build_info.deps.push_back(
      obj_tools::Module{"golang.org/x/net", absl::StrCat("v", info.go_version), "", nullptr});
  GoOffsetLocator from_table(nullptr, struct_offsets_, function_args_, build_info, info.go_version);

  ASSERT_OK_AND_ASSIGN(auto h2, GoHTTP2SymAddrs(stripped_elf_.get(), &from_table));
  EXPECT_EQ(h2.http2Framer_ReadFrameForHeader_fr_loc.type, kLocationTypeRegisters);
  EXPECT_EQ(h2.http2Framer_ReadFrameForHeader_fr_loc.offset, 0);
  EXPECT_EQ(h2.http2Framer_ReadFrameForHeader_retval0_loc.type, kLocationTypeRegisters);
  EXPECT_EQ(h2.http2Framer_ReadFrameForHeader_retval0_loc.offset, 8);
  EXPECT_EQ(h2.http2_ReadFrameForHeader_fr_loc.type, kLocationTypeRegisters);
  EXPECT_EQ(h2.http2_ReadFrameForHeader_retval0_loc.offset, 8);
}

TEST_P(GoFixtureTest, OffsetTableMatchesDwarf) {
  ASSERT_OK_AND_ASSIGN(GoBinaryInfo dwarf_info,
                       AnalyzeGoBinary(unstripped_path_, unstripped_elf_.get()));
  ASSERT_TRUE(dwarf_info.dwarf_reader != nullptr);
  const std::string version = dwarf_info.go_version;
  GoOffsetLocator from_dwarf(dwarf_info.dwarf_reader.get(), struct_offsets_, function_args_,
                             dwarf_info.build_info, version);
  GoOffsetLocator from_table(nullptr, struct_offsets_, function_args_, dwarf_info.build_info,
                             version);

  for (const auto& [st, member] : kStdStructMembers) {
    SCOPED_TRACE(absl::StrCat(st, ".", member));
    auto expected = from_dwarf.GetStructMemberOffset(st, member);
    if (!expected.ok()) {
      auto actual = from_table.GetStructMemberOffset(st, member);
      EXPECT_TRUE(!actual.ok() || static_cast<int32_t>(actual.ValueOrDie()) == -1)
          << absl::Substitute("offsetgen: structs[\"$0\"][\"$1\"][\"$2\"] = null", st, member,
                              version);
      continue;
    }
    const std::string msg = absl::Substitute("offsetgen: structs[\"$0\"][\"$1\"][\"$2\"] = $3", st,
                                             member, version, expected.ValueOrDie());
    auto actual = from_table.GetStructMemberOffset(st, member);
    EXPECT_OK(actual) << msg;
    if (actual.ok()) {
      EXPECT_EQ(actual.ValueOrDie(), expected.ValueOrDie()) << msg;
    }
  }

  for (std::string_view fn : kStdFuncs) {
    SCOPED_TRACE(fn);
    ASSERT_OK_AND_ASSIGN(auto expected, from_dwarf.GetFunctionArgInfo(fn));
    auto actual_or = from_table.GetFunctionArgInfo(fn);
    if (!actual_or.ok()) {
      std::string msg;
      for (const auto& [arg, info] : expected) {
        absl::StrAppend(
            &msg,
            absl::Substitute("offsetgen: funcs[\"$0\"][\"$1\"][\"$2\"] = $3/$4\n", fn, arg, version,
                             magic_enum::enum_name(info.location.loc_type), info.location.offset));
      }
      ADD_FAILURE() << actual_or.msg() << "\n" << msg;
      continue;
    }
    auto actual = actual_or.ConsumeValueOrDie();
    EXPECT_FALSE(actual.empty());
    for (const auto& [arg, info] : actual) {
      auto it = expected.find(arg);
      ASSERT_NE(it, expected.end()) << "offsetgen arg not in debug info: " << arg;
      EXPECT_EQ(info.location.loc_type, it->second.location.loc_type) << arg;
      EXPECT_EQ(info.location.offset, it->second.location.offset)
          << absl::Substitute("offsetgen: funcs[\"$0\"][\"$1\"][\"$2\"] = $3", fn, arg, version,
                              it->second.location.offset);
    }
  }
}

TEST_P(GoFixtureTest, StrippedSymAddrsMatchUnstripped) {
  ASSERT_OK_AND_ASSIGN(GoBinaryInfo dwarf_info,
                       AnalyzeGoBinary(unstripped_path_, unstripped_elf_.get()));
  ASSERT_OK_AND_ASSIGN(GoBinaryInfo stripped_info,
                       AnalyzeGoBinary(stripped_path_, stripped_elf_.get()));
  ASSERT_EQ(stripped_info.go_version, dwarf_info.go_version);

  GoOffsetLocator from_dwarf(dwarf_info.dwarf_reader.get(), struct_offsets_, function_args_,
                             dwarf_info.build_info, dwarf_info.go_version);
  GoOffsetLocator from_table(nullptr, struct_offsets_, function_args_, stripped_info.build_info,
                             stripped_info.go_version);

  ASSERT_OK_AND_ASSIGN(auto expected_common, GoCommonSymAddrs(unstripped_elf_.get(), &from_dwarf));
  ASSERT_OK_AND_ASSIGN(auto actual_common, GoCommonSymAddrs(stripped_elf_.get(), &from_table));
  EXPECT_NE(expected_common.tls_Conn, -1);
  EXPECT_EQ(actual_common.tls_Conn, expected_common.tls_Conn);
  EXPECT_EQ(actual_common.net_TCPConn, expected_common.net_TCPConn);
  EXPECT_EQ(actual_common.FD_Sysfd_offset, expected_common.FD_Sysfd_offset);
  EXPECT_EQ(actual_common.tlsConn_conn_offset, expected_common.tlsConn_conn_offset);
  EXPECT_EQ(actual_common.g_goid_offset, expected_common.g_goid_offset);
  EXPECT_EQ(actual_common.g_addr_offset, expected_common.g_addr_offset);

  ASSERT_OK_AND_ASSIGN(auto expected_tls, GoTLSSymAddrs(&from_dwarf));
  ASSERT_OK_AND_ASSIGN(auto actual_tls, GoTLSSymAddrs(&from_table));
  EXPECT_EQ(actual_tls.Write_c_loc, expected_tls.Write_c_loc);
  EXPECT_EQ(actual_tls.Write_b_loc, expected_tls.Write_b_loc);
  EXPECT_EQ(actual_tls.Write_retval0_loc, expected_tls.Write_retval0_loc);
  EXPECT_EQ(actual_tls.Write_retval1_loc, expected_tls.Write_retval1_loc);
  EXPECT_EQ(actual_tls.Read_c_loc, expected_tls.Read_c_loc);
  EXPECT_EQ(actual_tls.Read_b_loc, expected_tls.Read_b_loc);
  EXPECT_EQ(actual_tls.Read_retval0_loc, expected_tls.Read_retval0_loc);
  EXPECT_EQ(actual_tls.Read_retval1_loc, expected_tls.Read_retval1_loc);

  ASSERT_OK_AND_ASSIGN(auto expected_h2, GoHTTP2SymAddrs(unstripped_elf_.get(), &from_dwarf));
  ASSERT_OK_AND_ASSIGN(auto actual_h2, GoHTTP2SymAddrs(stripped_elf_.get(), &from_table));
  EXPECT_EQ(actual_h2.http_http2bufferedWriter, expected_h2.http_http2bufferedWriter);
  EXPECT_EQ(actual_h2.http2Framer_WriteDataPadded_f_loc,
            expected_h2.http2Framer_WriteDataPadded_f_loc);
  EXPECT_EQ(actual_h2.http2Framer_WriteDataPadded_data_len_loc,
            expected_h2.http2Framer_WriteDataPadded_data_len_loc);
  EXPECT_EQ(actual_h2.http2Framer_checkFrameOrder_f_loc,
            expected_h2.http2Framer_checkFrameOrder_f_loc);
  EXPECT_EQ(actual_h2.writeFrame_w_loc, expected_h2.writeFrame_w_loc);
  EXPECT_EQ(actual_h2.processHeaders_f_loc, expected_h2.processHeaders_f_loc);
  EXPECT_EQ(actual_h2.http2serverConn_conn_offset, expected_h2.http2serverConn_conn_offset);
  EXPECT_EQ(actual_h2.http2serverConn_hpackEncoder_offset,
            expected_h2.http2serverConn_hpackEncoder_offset);
  EXPECT_EQ(actual_h2.http2Framer_w_offset, expected_h2.http2Framer_w_offset);
  EXPECT_EQ(actual_h2.http2MetaHeadersFrame_Fields_offset,
            expected_h2.http2MetaHeadersFrame_Fields_offset);
  EXPECT_EQ(actual_h2.http2writeResHeaders_endStream_offset,
            expected_h2.http2writeResHeaders_endStream_offset);
  EXPECT_EQ(actual_h2.http2bufferedWriter_w_offset, expected_h2.http2bufferedWriter_w_offset);
  EXPECT_EQ(actual_h2.http2bufferedWriter_conn_offset, expected_h2.http2bufferedWriter_conn_offset);
}

INSTANTIATE_TEST_SUITE_P(GoVersions, GoFixtureTest,
                         ::testing::ValuesIn(GoHTTPSServerFixture::kVersions));

class GoGRPCDataFrameSymAddrsTest : public UprobeSymaddrsTest {
 protected:
  void SetUp() override {
    UprobeSymaddrsTest::SetUp();
    ParseGoOffsetgenFile(px::testing::BazelRunfilePath(kOffsetgenOffsetsFile), &struct_offsets_,
                         &function_args_);
    ASSERT_GT(struct_offsets_.size(), 0);
  }

  StatusOr<struct go_http2_symaddrs_t> SymAddrsFromOffsetTable(std::string_view grpc_version) {
    obj_tools::BuildInfo build_info;
    build_info.deps.push_back(
        obj_tools::Module{"google.golang.org/grpc", absl::StrCat("v", grpc_version), "", nullptr});
    build_info.deps.push_back(obj_tools::Module{"golang.org/x/net", "v0.58.0", "", nullptr});
    GoOffsetLocator from_table(nullptr, struct_offsets_, function_args_, build_info, go_version_);
    return GoHTTP2SymAddrs(elf_reader_.get(), &from_table);
  }
};

TEST_F(GoGRPCDataFrameSymAddrsTest, DataFrameLocationsComeFromOffsetTable) {
  for (std::string_view version : {"1.77.0", "1.78.0", "1.83.2", "1.86.0-dev"}) {
    SCOPED_TRACE(version);
    ASSERT_OK_AND_ASSIGN(auto h2, SymAddrsFromOffsetTable(version));
    EXPECT_EQ(h2.framer_writeData_f_loc, (location_t{.type = kLocationTypeRegisters, .offset = 0}));
    EXPECT_EQ(h2.framer_writeData_streamID_loc,
              (location_t{.type = kLocationTypeRegisters, .offset = 8}));
    EXPECT_EQ(h2.framer_writeData_endStream_loc,
              (location_t{.type = kLocationTypeRegisters, .offset = 16}));
    EXPECT_EQ(h2.framer_writeData_data_ptr_loc,
              (location_t{.type = kLocationTypeRegisters, .offset = 24}));
    EXPECT_EQ(h2.framer_writeData_data_len_loc,
              (location_t{.type = kLocationTypeRegisters, .offset = 32}));
    EXPECT_EQ(h2.http2Server_handleData_t_loc,
              (location_t{.type = kLocationTypeRegisters, .offset = 0}));
    EXPECT_EQ(h2.http2Server_handleData_f_loc,
              (location_t{.type = kLocationTypeRegisters, .offset = 8}));
    EXPECT_EQ(h2.http2Client_handleData_t_loc,
              (location_t{.type = kLocationTypeRegisters, .offset = 0}));
    EXPECT_EQ(h2.http2Client_handleData_f_loc,
              (location_t{.type = kLocationTypeRegisters, .offset = 8}));
    EXPECT_EQ(h2.parsedDataFrame_FrameHeader_offset, 0);
    EXPECT_EQ(h2.parsedDataFrame_data_offset, 16);
    EXPECT_EQ(h2.mem_buffer_data_offset, 8);
  }
}

TEST_F(GoGRPCDataFrameSymAddrsTest, NoDataFrameLocationsForVersionsUsingTheHTTP2Framer) {
  for (std::string_view version : {"1.76.0", "1.77.0-dev", "1.78.0-dev"}) {
    SCOPED_TRACE(version);
    ASSERT_OK_AND_ASSIGN(auto h2, SymAddrsFromOffsetTable(version));
    EXPECT_EQ(h2.framer_writeData_f_loc.type, kLocationTypeInvalid);
    EXPECT_EQ(h2.http2Server_handleData_f_loc.type, kLocationTypeInvalid);
    EXPECT_EQ(h2.http2Client_handleData_f_loc.type, kLocationTypeInvalid);
    EXPECT_EQ(h2.parsedDataFrame_data_offset, -1);
  }
}

TEST(AnalyzeGoBinaryTest, NonGoBinaryIsAnError) {
  const std::string path =
      px::testing::BazelRunfilePath("src/stirling/obj_tools/testdata/cc/stripped_test_exe");
  ASSERT_OK_AND_ASSIGN(auto elf_reader, ElfReader::Create(path));
  EXPECT_NOT_OK(AnalyzeGoBinary(path, elf_reader.get()));
}

namespace {

std::filesystem::path CreateStrippedObfuscatedCopy(const std::filesystem::path& src,
                                                   const std::filesystem::path& dst_dir,
                                                   std::string_view filename) {
  const std::filesystem::path dst = dst_dir / filename;
  std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing);

  auto src_elf = ElfReader::Create(src.string()).ConsumeValueOrDie();
  std::fstream fs(dst, std::ios::in | std::ios::out | std::ios::binary);

  // Corrupt .gopclntab magic.
  auto pclntab_or = src_elf->SectionWithName(".gopclntab");
  if (pclntab_or.ok()) {
    const uint32_t bad_magic = 0x12345678U;
    fs.seekp(pclntab_or.ValueOrDie()->get_offset());
    fs.write(reinterpret_cast<const char*>(&bad_magic), sizeof(bad_magic));
  }

  // Zero .go.buildinfo header.
  auto buildinfo_or = src_elf->SectionWithName(".go.buildinfo");
  if (buildinfo_or.ok()) {
    std::array<char, 32> zeros = {};
    fs.seekp(buildinfo_or.ValueOrDie()->get_offset());
    fs.write(zeros.data(), zeros.size());
  }

  // Change .symtab section header sh_type to SHT_NULL so ElfReader::HasSymtab() returns false.
  auto symtab_or = src_elf->SectionWithName(".symtab");
  if (symtab_or.ok()) {
    const auto symtab_idx = symtab_or.ValueOrDie()->get_index();
    uint64_t e_shoff = 0;
    uint16_t e_shentsize = 0;
    fs.seekg(40);
    fs.read(reinterpret_cast<char*>(&e_shoff), sizeof(e_shoff));
    fs.seekg(58);
    fs.read(reinterpret_cast<char*>(&e_shentsize), sizeof(e_shentsize));
    const uint32_t sht_null = ELFIO::SHT_NULL;
    fs.seekp(static_cast<std::streamoff>(e_shoff + symtab_idx * e_shentsize + 4));
    fs.write(reinterpret_cast<const char*>(&sht_null), sizeof(sht_null));
  }

  fs.close();
  return dst;
}

std::string FileSHA256Hex(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  SHA256_CTX ctx;
  SHA256_Init(&ctx);
  std::array<char, 65536> buf;
  while (ifs.read(buf.data(), buf.size()) || ifs.gcount() > 0) {
    SHA256_Update(&ctx, buf.data(), static_cast<size_t>(ifs.gcount()));
  }
  std::array<unsigned char, SHA256_DIGEST_LENGTH> digest;
  SHA256_Final(digest.data(), &ctx);
  return absl::BytesToHexString(
      std::string_view(reinterpret_cast<const char*>(digest.data()), digest.size()));
}

}  // namespace

TEST(ManualGoSymAddrsTest, AnalyzeObfuscatedStrippedGoBinary) {
  if (GetGoStructOffsets().empty()) {
    ParseGoOffsetgenFile(px::testing::BazelRunfilePath(kOffsetgenOffsetsFile));
  }
  ASSERT_GT(GetGoStructOffsets().size(), 0U);

  const std::string src_path = px::testing::BazelRunfilePath(
      "src/stirling/testing/demo_apps/go_grpc_tls_pl/server/golang_1_24_grpc_tls_server_binary");
  ASSERT_OK_AND_ASSIGN(auto src_elf, ElfReader::Create(src_path));
  ASSERT_OK_AND_ASSIGN(auto build_info_pair, obj_tools::ReadGoBuildInfo(src_elf.get()));
  const std::string go_version = build_info_pair.first;

  ASSERT_OK_AND_ASSIGN(auto write_sym, src_elf->SearchTheOnlySymbol("crypto/tls.(*Conn).Write"));
  ASSERT_OK_AND_ASSIGN(auto read_sym, src_elf->SearchTheOnlySymbol("crypto/tls.(*Conn).Read"));
  auto tcp_itab = src_elf->SymbolAddress("go:itab.*net.TCPConn,net.Conn");
  auto tls_itab = src_elf->SymbolAddress("go:itab.*crypto/tls.Conn,net.Conn");
  ASSERT_TRUE(tcp_itab.has_value());
  ASSERT_TRUE(tls_itab.has_value());

  ::px::testing::TempDir dir;
  const std::filesystem::path stripped_path =
      CreateStrippedObfuscatedCopy(src_path, dir.path(), "my-tls-gateway");

  // Without manual override, analyzing the stripped obfuscated binary must fail.
  {
    PX_SET_FOR_SCOPE(FLAGS_stirling_go_symaddrs, "");
    ASSERT_OK_AND_ASSIGN(auto elf_reader, ElfReader::Create(stripped_path.string()));
    EXPECT_FALSE(elf_reader->HasSymtab());
    GoUProbeSymAddrs symaddrs =
        AnalyzeGoUProbeBinary(stripped_path.string(), elf_reader.get(), /*tls=*/true,
                              /*http2=*/false);
    EXPECT_NOT_OK(symaddrs.status);
  }

  // With manual override, analysis succeeds using fallback symbols and offsetgen offsets.
  const std::string spec = absl::StrFormat(
      "bin=my-tls-gateway,go=go%s,write=0x%x+%u,read=0x%x+%u,tcp_itab=0x%x,tls_itab=0x%x",
      go_version, write_sym.address, write_sym.size, read_sym.address, read_sym.size, *tcp_itab,
      *tls_itab);
  {
    PX_SET_FOR_SCOPE(FLAGS_stirling_go_symaddrs, spec);
    ASSERT_OK_AND_ASSIGN(auto elf_reader, ElfReader::Create(stripped_path.string()));
    GoUProbeSymAddrs symaddrs =
        AnalyzeGoUProbeBinary(stripped_path.string(), elf_reader.get(), /*tls=*/true,
                              /*http2=*/false);
    ASSERT_OK(symaddrs.status);
    EXPECT_TRUE(elf_reader->UsesFallbackSymbols());
    EXPECT_EQ(symaddrs.common.net_TCPConn, *tcp_itab);
    EXPECT_EQ(symaddrs.common.tls_Conn, *tls_itab);
    EXPECT_GT(symaddrs.common.FD_Sysfd_offset, 0);
    EXPECT_GT(symaddrs.common.g_goid_offset, 0);
    ASSERT_TRUE(symaddrs.tls.has_value());
    EXPECT_NE(symaddrs.tls->Write_c_loc.type, kLocationTypeInvalid);
    EXPECT_NE(symaddrs.tls->Write_b_loc.type, kLocationTypeInvalid);
    EXPECT_NE(symaddrs.tls->Read_c_loc.type, kLocationTypeInvalid);
    EXPECT_NE(symaddrs.tls->Read_b_loc.type, kLocationTypeInvalid);

    ASSERT_OK_AND_ASSIGN(auto write_fallback,
                         elf_reader->SearchTheOnlySymbol("crypto/tls.(*Conn).Write"));
    ASSERT_OK_AND_ASSIGN(auto read_fallback,
                         elf_reader->SearchTheOnlySymbol("crypto/tls.(*Conn).Read"));
    ASSERT_OK_AND_ASSIGN(auto write_rets, elf_reader->FuncRetInstAddrs(write_fallback));
    ASSERT_OK_AND_ASSIGN(auto read_rets, elf_reader->FuncRetInstAddrs(read_fallback));
    EXPECT_FALSE(write_rets.empty());
    EXPECT_FALSE(read_rets.empty());
  }
}

TEST(ManualGoSymAddrsTest, ParsesFilePrefixAndPrefersSHA256Match) {
  ::px::testing::TempDir dir;
  const std::filesystem::path bin_path = dir.path() / "my-tls-gateway";
  std::ofstream(bin_path) << "sample-binary-content";
  const std::string sha = FileSHA256Hex(bin_path);

  const std::filesystem::path cfg_path = dir.path() / "symaddrs.conf";
  std::ofstream(cfg_path) << "# Comment line\n"
                          << "\n"
                          << "bin=my-tls-gateway,sha256=deadbeef,go=1.23.0,write=0x100+0x10\n"
                          << "bin=my-tls-gateway,sha256=" << sha
                          << ",go=1.24.1,write=0x200+0x20,sym=go:itab.*foo.Bar,net.Conn@0x300\n";

  PX_SET_FOR_SCOPE(FLAGS_stirling_go_symaddrs, absl::StrCat("@", cfg_path.string()));
  auto match = FindManualGoBinaryOverride(bin_path.string());
  ASSERT_TRUE(match.has_value());
  EXPECT_EQ(match->go_version, "1.24.1");
  ASSERT_EQ(match->symbols.size(), 2U);
  EXPECT_EQ(match->symbols[0].name, "crypto/tls.(*Conn).Write");
  EXPECT_EQ(match->symbols[0].address, 0x200U);
  EXPECT_EQ(match->symbols[0].size, 0x20U);
  EXPECT_EQ(match->symbols[1].name, "go:itab.*foo.Bar,net.Conn");
  EXPECT_EQ(match->symbols[1].type, ELFIO::STT_OBJECT);
  EXPECT_EQ(match->symbols[1].address, 0x300U);
  EXPECT_EQ(match->symbols[1].size, 8U);
}

}  // namespace stirling
}  // namespace px
