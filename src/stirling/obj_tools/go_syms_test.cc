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

#include "src/stirling/obj_tools/go_syms.h"
#include "src/stirling/testing/go_https_server_fixture.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#include <elfio/elfio.hpp>

#include "src/common/testing/temp_dir.h"
#include "src/common/testing/testing.h"

namespace px {
namespace stirling {
namespace obj_tools {

using ::px::stirling::testing::GoHTTPSServerFixture;

using ::testing::Field;
using ::testing::Matcher;
using ::testing::StrEq;
using ::testing::UnorderedElementsAre;

constexpr std::string_view kTestGoLittleEndiani386BinaryPath =
    "src/stirling/obj_tools/testdata/go/test_go1_13_i386_binary";

constexpr std::string_view kTestGo1_11BinaryPath =
    "src/stirling/obj_tools/testdata/go/test_go_1_11_binary";

constexpr std::string_view kTestGoLittleEndianBinaryPath =
    "src/stirling/obj_tools/testdata/go/test_go_1_17_binary";

constexpr std::string_view kTestGoWithModulesBinaryPath =
    "src/stirling/obj_tools/testdata/go/test_buildinfo_with_mods";

constexpr std::string_view kTestGoCgoTLSBinaryPath =
    "src/stirling/obj_tools/testdata/go/cgo_tls/cgo_tls_binary";
constexpr std::string_view kTestGoCgoTLSStrippedBinaryPath =
    "src/stirling/obj_tools/testdata/go/cgo_tls/cgo_tls_stripped_binary";

constexpr std::string_view kTestGoBinaryPath =
    "src/stirling/obj_tools/testdata/go/test_go_1_24_binary";
constexpr std::string_view kTestGo1_24BinaryPath =
    "src/stirling/obj_tools/testdata/go/test_go_1_24_binary";

// The "endian agnostic" case refers to where the Go version data is varint encoded
// directly within the buildinfo header. See the following reference for more details.
// https://github.com/golang/go/blob/1dbbafc70fd3e2c284469ab3e0936c1bb56129f6/src/debug/buildinfo/buildinfo.go#L184C16-L184C16
TEST(ReadGoBuildInfoTest, BuildinfoEndianAgnostic) {
  const std::string kPath = px::testing::BazelRunfilePath(kTestGoBinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(kPath));
  ASSERT_OK_AND_ASSIGN(auto pair, ReadGoBuildInfo(elf_reader.get()));
  auto version = pair.first;
  EXPECT_THAT(version, StrEq("1.24.6"));
}

TEST(ReadGoBuildInfoTest, BuildinfoLittleEndian) {
  const std::string kPath = px::testing::BazelRunfilePath(kTestGoLittleEndianBinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(kPath));
  ASSERT_OK_AND_ASSIGN(auto pair, ReadGoBuildInfo(elf_reader.get()));
  auto version = pair.first;
  EXPECT_THAT(version, StrEq("1.17.13"));
}

// These tests are modeled off of upstream's
// https://github.com/golang/go/blob/93fb2c90740aef00553c9ce6a7cd4578c2469675/src/runtime/debug/mod_test.go#L23
TEST(ReadGoBuildInfoTest, BuildinfoPackageBuiltOutsideModule) {
  const std::string kBinContent =
      "path\trsc.io/fortune\n"
      "mod\trsc.io/fortune\tv1.0.0";
  auto build_info_s = ReadModInfo(kBinContent);
  EXPECT_OK(build_info_s);

  auto build_info = build_info_s.ConsumeValueOrDie();
  EXPECT_EQ(build_info.path, "rsc.io/fortune");
  EXPECT_EQ(build_info.main.path, "rsc.io/fortune");
  EXPECT_EQ(build_info.main.version, "v1.0.0");
}

TEST(ReadGoBuildInfoTest, BuildinfoPackageBuiltStdlib) {
  const std::string kBinContent = "path\tcmd/test2json";
  auto build_info_s = ReadModInfo(kBinContent);
  EXPECT_OK(build_info_s);
  auto build_info = build_info_s.ConsumeValueOrDie();
  EXPECT_EQ(build_info.path, "cmd/test2json");
}

TEST(ReadGoBuildInfoTest, BuildinfoPackageBuiltInsideModule) {
  const std::string kBinContent =
      "go\t1.18\n"
      "path\texample.com/m\n"
      "mod\texample.com/m\t(devel)\n"
      "build\t-compiler=gc";
  auto build_info_s = ReadModInfo(kBinContent);
  EXPECT_OK(build_info_s);

  auto build_info = build_info_s.ConsumeValueOrDie();
  EXPECT_EQ(build_info.path, "example.com/m");
  EXPECT_EQ(build_info.main.path, "example.com/m");
  EXPECT_EQ(build_info.main.version, "(devel)");
  EXPECT_EQ(build_info.main.replace, nullptr);
  EXPECT_EQ(build_info.deps.size(), 0);
}

TEST(ReadGoBuildInfoTest, BuildinfoWithModules) {
  const std::string kPath = px::testing::BazelRunfilePath(kTestGoWithModulesBinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(kPath));
  ASSERT_OK_AND_ASSIGN(auto pair, ReadGoBuildInfo(elf_reader.get()));
  auto version = pair.first;
  EXPECT_THAT(version, StrEq("1.23.0"));

  auto& build_info = pair.second;
  // Validate main module path.
  EXPECT_THAT(build_info.path,
              StrEq("go.opentelemetry.io/auto/internal/tools/inspect/cmd/offsetgen"));

  // Validate main module metadata.
  EXPECT_THAT(build_info.main.path, StrEq("go.opentelemetry.io/auto/internal/tools"));
  EXPECT_THAT(build_info.main.version, StrEq("(devel)"));
  EXPECT_EQ(build_info.main.replace, nullptr);

  // Validate module dependencies.
  EXPECT_THAT(build_info.deps,
              UnorderedElementsAre(
                  Field(&Module::path, StrEq("github.com/Masterminds/semver/v3")),
                  Field(&Module::path, StrEq("github.com/cilium/ebpf")),
                  Field(&Module::path, StrEq("github.com/distribution/reference")),
                  Field(&Module::path, StrEq("github.com/docker/docker")),
                  Field(&Module::path, StrEq("github.com/docker/go-connections")),
                  Field(&Module::path, StrEq("github.com/docker/go-units")),
                  Field(&Module::path, StrEq("github.com/felixge/httpsnoop")),
                  Field(&Module::path, StrEq("github.com/go-logr/logr")),
                  Field(&Module::path, StrEq("github.com/go-logr/stdr")),
                  Field(&Module::path, StrEq("github.com/gogo/protobuf")),
                  Field(&Module::path, StrEq("github.com/moby/docker-image-spec")),
                  Field(&Module::path, StrEq("github.com/opencontainers/go-digest")),
                  Field(&Module::path, StrEq("github.com/opencontainers/image-spec")),
                  Field(&Module::path, StrEq("github.com/pkg/errors")),
                  Field(&Module::path, StrEq("go.opentelemetry.io/auto")),
                  Field(&Module::path, StrEq("go.opentelemetry.io/auto/sdk")),
                  Field(&Module::path, StrEq("go.opentelemetry.io/collector/pdata")),
                  Field(&Module::path,
                        StrEq("go.opentelemetry.io/contrib/instrumentation/net/http/otelhttp")),
                  Field(&Module::path, StrEq("go.opentelemetry.io/otel")),
                  Field(&Module::path, StrEq("go.opentelemetry.io/otel/metric")),
                  Field(&Module::path, StrEq("go.opentelemetry.io/otel/trace")),
                  Field(&Module::path, StrEq("go.uber.org/multierr")),
                  Field(&Module::path, StrEq("golang.org/x/arch")),
                  Field(&Module::path, StrEq("golang.org/x/net")),
                  Field(&Module::path, StrEq("golang.org/x/sync")),
                  Field(&Module::path, StrEq("golang.org/x/sys")),
                  Field(&Module::path, StrEq("golang.org/x/text")),
                  Field(&Module::path, StrEq("google.golang.org/genproto/googleapis/rpc")),
                  Field(&Module::path, StrEq("google.golang.org/grpc")),
                  Field(&Module::path, StrEq("google.golang.org/protobuf"))));

  // Validate replaced modules.
  EXPECT_THAT(build_info.deps,
              Contains(AllOf(Field(&Module::path, StrEq("go.opentelemetry.io/auto")),
                             Field(&Module::replace,
                                   Pointee(AllOf(Field(&Module::path, StrEq("../../")),
                                                 Field(&Module::version, StrEq("(devel)"))))))));

  EXPECT_THAT(build_info.deps,
              Contains(AllOf(Field(&Module::path, StrEq("go.opentelemetry.io/auto/sdk")),
                             Field(&Module::replace,
                                   Pointee(AllOf(Field(&Module::path, StrEq("../../sdk")),
                                                 Field(&Module::version, StrEq("(devel)"))))))));
}

TEST(ReadGoBuildInfoTest, BuildinfoLittleEndiani386) {
  const std::string kPath = px::testing::BazelRunfilePath(kTestGoLittleEndiani386BinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(kPath));
  ASSERT_OK_AND_ASSIGN(auto pair, ReadGoBuildInfo(elf_reader.get()));

  auto version = pair.first;
  EXPECT_THAT(version, StrEq("1.13.15"));

  auto& buildinfo = pair.second;
  EXPECT_THAT(buildinfo.path, StrEq("command-line-arguments"));
  EXPECT_THAT(buildinfo.main.path, StrEq("px.dev/pixie"));
  EXPECT_THAT(buildinfo.main.version, StrEq("(devel)"));
}

TEST(ReadGoBuildInfoTest, BuildVersionLittleEndiani386) {
  const std::string kPath = px::testing::BazelRunfilePath(kTestGoLittleEndiani386BinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(kPath));
  auto result = ReadBuildVersion(elf_reader.get());

  EXPECT_FALSE(result.ok());
  EXPECT_THAT(result.msg(), ::testing::HasSubstr("Refusing to preallocate that much memory"));
}

TEST(ReadGoBuildInfoTest, BuildVersionGo1_11) {
  const std::string kPath = px::testing::BazelRunfilePath(kTestGo1_11BinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(kPath));
  ASSERT_OK_AND_ASSIGN(auto pair, ReadBuildVersion(elf_reader.get()));

  auto version = pair.first;
  EXPECT_THAT(version, StrEq("1.11.13"));
}

TEST(IsGoExecutableTest, WorkingOnBasicGoBinary) {
  const std::string kPath = px::testing::BazelRunfilePath(kTestGoBinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(kPath));
  EXPECT_TRUE(IsGoExecutable(elf_reader.get()));
}

class ElfGolangItableTest
    : public ::testing::TestWithParam<std::tuple<
          std::string,
          Matcher<const std::vector<std::pair<std::string, std::vector<IntfImplTypeInfo>>>>>> {};

INSTANTIATE_TEST_SUITE_P(
    ElfGolangItableTestSuite, ElfGolangItableTest,
    ::testing::Values(
        std::make_tuple(
            kTestGo1_24BinaryPath,
            UnorderedElementsAre(
                Pair("fmt.State",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name, "*fmt.pp"))),
                Pair("internal/bisect.Writer",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name,
                                                "*internal/godebug.runtimeStderr"))),
                Pair("internal/reflectlite.Type",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name,
                                                "internal/reflectlite.rtype"))),
                Pair("error",
                     UnorderedElementsAre(
                         Field(&IntfImplTypeInfo::type_name, "main.IntStruct"),
                         Field(&IntfImplTypeInfo::type_name, "*errors.errorString"),
                         Field(&IntfImplTypeInfo::type_name, "syscall.Errno"),
                         Field(&IntfImplTypeInfo::type_name, "*io/fs.PathError"),
                         Field(&IntfImplTypeInfo::type_name, "*os.SyscallError"),
                         Field(&IntfImplTypeInfo::type_name, "runtime.errorString"),
                         Field(&IntfImplTypeInfo::type_name, "runtime.plainError"),
                         Field(&IntfImplTypeInfo::type_name, "internal/poll.errNetClosing"),
                         Field(&IntfImplTypeInfo::type_name,
                               "*internal/poll.DeadlineExceededError"),
                         Field(&IntfImplTypeInfo::type_name, "*internal/bisect.parseError"))),
                Pair("io.Writer",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name, "*os.File"))),
                Pair("reflect.Type",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name, "*reflect.rtype"))),
                Pair("math/rand.Source64", UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name,
                                                                      "*math/rand.runtimeSource"))),
                Pair("math/rand.Source", UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name,
                                                                    "*math/rand.lockedSource"),
                                                              Field(&IntfImplTypeInfo::type_name,
                                                                    "*math/rand.runtimeSource"))))),
        std::make_tuple(
            kTestGoBinaryPath,
            UnorderedElementsAre(
                Pair("error",
                     UnorderedElementsAre(
                         Field(&IntfImplTypeInfo::type_name, "main.IntStruct"),
                         Field(&IntfImplTypeInfo::type_name, "*errors.errorString"),
                         Field(&IntfImplTypeInfo::type_name, "*io/fs.PathError"),
                         Field(&IntfImplTypeInfo::type_name, "*os.SyscallError"),
                         Field(&IntfImplTypeInfo::type_name, "runtime.errorString"),
                         Field(&IntfImplTypeInfo::type_name, "runtime.plainError"),
                         Field(&IntfImplTypeInfo::type_name, "syscall.Errno"),
                         Field(&IntfImplTypeInfo::type_name, "internal/poll.errNetClosing"),
                         Field(&IntfImplTypeInfo::type_name,
                               "*internal/poll.DeadlineExceededError"),
                         Field(&IntfImplTypeInfo::type_name, "*internal/bisect.parseError"))),
                Pair("math/rand.Source", UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name,
                                                                    "*math/rand.lockedSource"),
                                                              Field(&IntfImplTypeInfo::type_name,
                                                                    "*math/rand.runtimeSource"))),
                Pair("math/rand.Source64", UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name,
                                                                      "*math/rand.runtimeSource"))),
                Pair("internal/bisect.Writer",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name,
                                                "*internal/godebug.runtimeStderr"))),
                Pair("io.Writer",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name, "*os.File"))),
                Pair("internal/reflectlite.Type",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name,
                                                "internal/reflectlite.rtype"))),
                Pair("reflect.Type",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name, "*reflect.rtype"))),
                Pair("fmt.State",
                     UnorderedElementsAre(Field(&IntfImplTypeInfo::type_name, "*fmt.pp")))))));

TEST_P(ElfGolangItableTest, ExtractInterfaceTypes) {
  const std::string kPath = px::testing::BazelRunfilePath(std::get<0>(GetParam()));

  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(kPath));

  ASSERT_OK_AND_ASSIGN(const auto interfaces_map, ExtractGolangInterfaces(elf_reader.get()));
  std::vector<std::pair<std::string, std::vector<IntfImplTypeInfo>>> interfaces(
      interfaces_map.begin(), interfaces_map.end());

  // Check for `bazel coverage` so we can bypass the final checks.
  // Note that we still get accurate coverage metrics, because this only skips the final check.
  // Ideally, we'd get bazel to deterministically build test_go_binary,
  // but it's not easy to tell bazel to use a different config for just one target.

#ifdef PL_COVERAGE
  LOG(INFO) << "Whoa...`bazel coverage` is messaging with test_go_binary. Shame on you bazel. "
               "Ending this test early.";
  return;
#else
  EXPECT_THAT(interfaces, std::get<1>(GetParam()));
#endif
}

class StrippedGoBinaryTest : public ::testing::TestWithParam<std::string_view> {};

TEST_P(StrippedGoBinaryTest, IsGoExecutable) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader,
                       ElfReader::Create(GoHTTPSServerFixture::StrippedPath(GetParam())));
  EXPECT_TRUE(IsGoExecutable(elf_reader.get()));
}

TEST_P(StrippedGoBinaryTest, ReadGoBuildInfo) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader,
                       ElfReader::Create(GoHTTPSServerFixture::StrippedPath(GetParam())));
  ASSERT_OK_AND_ASSIGN(auto pair, ReadGoBuildInfo(elf_reader.get()));
  std::string minor(GetParam());
  std::replace(minor.begin(), minor.end(), '_', '.');
  EXPECT_TRUE(absl::StartsWith(pair.first, absl::StrCat(minor, "."))) << pair.first;
}

TEST_P(StrippedGoBinaryTest, PopulateGoPclntabSymbols) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> unstripped,
                       ElfReader::Create(GoHTTPSServerFixture::Path(GetParam())));
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> stripped,
                       ElfReader::Create(GoHTTPSServerFixture::StrippedPath(GetParam())));
  ASSERT_OK(PopulateGoPclntabSymbols(stripped.get()));

  for (std::string_view name :
       {"crypto/tls.(*Conn).Write", "crypto/tls.(*Conn).Read", "go:itab.*crypto/tls.Conn,net.Conn",
        "go:itab.*net.TCPConn,net.Conn"}) {
    SCOPED_TRACE(name);
    auto expected = unstripped->SymbolAddress(name);
    ASSERT_TRUE(expected.has_value());
    EXPECT_EQ(stripped->SymbolAddress(name), expected);
  }

  ASSERT_OK_AND_ASSIGN(
      auto funcs, stripped->ListFuncSymbols("crypto/tls.(*Conn).Write", SymbolMatchType::kSuffix));
  ASSERT_EQ(funcs.size(), 1);
  auto write_addr = unstripped->SymbolAddress("crypto/tls.(*Conn).Write");
  ASSERT_TRUE(write_addr.has_value());
  EXPECT_EQ(funcs[0].address, static_cast<uint64_t>(write_addr.value()));
}

TEST_P(StrippedGoBinaryTest, PopulateGoPclntabSymbolsKeepsSymtab) {
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> unstripped,
                       ElfReader::Create(GoHTTPSServerFixture::Path(GetParam())));
  auto expected = unstripped->SymbolAddress("runtime.buildVersion");
  ASSERT_TRUE(expected.has_value());
  ASSERT_OK(PopulateGoPclntabSymbols(unstripped.get()));
  EXPECT_EQ(unstripped->SymbolAddress("runtime.buildVersion"), expected);
}

INSTANTIATE_TEST_SUITE_P(GoVersions, StrippedGoBinaryTest,
                         ::testing::ValuesIn(GoHTTPSServerFixture::kVersions));

TEST(PopulateGoPclntabSymbolsTest, SymtabBinaryWithPreGo1_16Pclntab) {
  const std::string path = px::testing::BazelRunfilePath(kTestGo1_11BinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(path));
  EXPECT_OK(PopulateGoPclntabSymbols(elf_reader.get()));
}

StatusOr<int32_t> GAddrOffsetFromTLSSymbol(const std::string& path) {
  ELFIO::elfio elf;
  if (!elf.load(path)) {
    return error::Internal("Failed to load $0", path);
  }
  PX_ASSIGN_OR_RETURN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(path));
  std::optional<int64_t> tlsg = elf_reader->SymbolAddress("runtime.tlsg");
  if (!tlsg.has_value()) {
    return error::NotFound("runtime.tlsg not found in $0", path);
  }
  for (int i = 0; i < elf.segments.size(); ++i) {
    const ELFIO::segment* segment = elf.segments[i];
    if (segment->get_type() != ELFIO::PT_TLS) {
      continue;
    }
    const uint64_t memsz = segment->get_memory_size() +
                           ((-segment->get_virtual_address() - segment->get_memory_size()) &
                            (segment->get_align() - 1));
    return static_cast<int32_t>(tlsg.value() - static_cast<int64_t>(memsz));
  }
  return error::NotFound("No PT_TLS segment in $0", path);
}

TEST(GoGAddrOffsetTest, InternallyLinkedBinary) {
  const std::string path = px::testing::BazelRunfilePath(kTestGoBinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(path));
  ASSERT_OK_AND_ASSIGN(int32_t offset, GoGAddrOffset(elf_reader.get()));
  EXPECT_EQ(offset, -8);
}

TEST(GoGAddrOffsetTest, ExternallyLinkedCgoBinary) {
  const std::string path = px::testing::BazelRunfilePath(kTestGoCgoTLSBinaryPath);
  ASSERT_OK_AND_ASSIGN(int32_t expected, GAddrOffsetFromTLSSymbol(path));
  EXPECT_NE(expected, -8);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(path));
  ASSERT_OK_AND_ASSIGN(int32_t offset, GoGAddrOffset(elf_reader.get()));
  EXPECT_EQ(offset, expected);
}

TEST(GoGAddrOffsetTest, StrippedExternallyLinkedCgoBinary) {
  ASSERT_OK_AND_ASSIGN(
      int32_t expected,
      GAddrOffsetFromTLSSymbol(px::testing::BazelRunfilePath(kTestGoCgoTLSBinaryPath)));
  const std::string path = px::testing::BazelRunfilePath(kTestGoCgoTLSStrippedBinaryPath);
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(path));
  ASSERT_OK(PopulateGoPclntabSymbols(elf_reader.get()));
  ASSERT_OK_AND_ASSIGN(int32_t offset, GoGAddrOffset(elf_reader.get()));
  EXPECT_EQ(offset, expected);
}

TEST(IsGoExecutableTest, StrippedCBinaryIsNotGo) {
  const std::string path =
      px::testing::BazelRunfilePath("src/stirling/obj_tools/testdata/cc/stripped_test_exe");
  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(path));
  EXPECT_FALSE(IsGoExecutable(elf_reader.get()));
}

void AppendUVarInt(uint64_t val, std::string* out) {
  while (val >= 0x80) {
    out->push_back(static_cast<char>((val & 0x7f) | 0x80));
    val >>= 7;
  }
  out->push_back(static_cast<char>(val));
}

TEST(ReadGoBuildInfoTest, BuildinfoSectionLargerThan64KiB) {
  std::string mod_body =
      "path\tgithub.com/open-telemetry/opentelemetry-collector-releases/contrib\n"
      "mod\tgithub.com/open-telemetry/opentelemetry-collector-releases/contrib\tv0.114.0\n";
  for (int i = 0; i < 900; ++i) {
    absl::StrAppend(&mod_body, "dep\tgithub.com/example/component-", i,
                    "\tv0.114.0\th1:0123456789abcdef0123456789abcdef01234567890=\n");
  }
  absl::StrAppend(&mod_body, "dep\tgolang.org/x/net\tv0.33.0\th1:net=\n");
  absl::StrAppend(&mod_body, "dep\tgoogle.golang.org/grpc\tv1.68.0\n");
  absl::StrAppend(&mod_body, "=>\t../local/grpc\t(devel)\n");

  const std::string kSentinelStart(16, 'S');
  const std::string kSentinelEnd = absl::StrCat("\n", std::string(15, 'E'));
  const std::string framed_mod = absl::StrCat(kSentinelStart, mod_body, kSentinelEnd);
  ASSERT_GT(framed_mod.size(), 64U * 1024U);

  std::string section_bytes;
  section_bytes.append("\xff\x20\x47\x6f\x20\x62\x75\x69\x6c\x64\x69\x6e\x66\x3a", 14);
  section_bytes.push_back(8);    // ptr_size
  section_bytes.push_back(0x2);  // inline varint format (Go 1.18+)
  section_bytes.append(16, '\0');

  const std::string kGoVer = "go1.24.2";
  AppendUVarInt(kGoVer.size(), &section_bytes);
  section_bytes.append(kGoVer);
  AppendUVarInt(framed_mod.size(), &section_bytes);
  section_bytes.append(framed_mod);

  ELFIO::elfio writer;
  writer.create(ELFIO::ELFCLASS64, ELFIO::ELFDATA2LSB);
  writer.set_os_abi(ELFIO::ELFOSABI_LINUX);
  writer.set_type(ELFIO::ET_EXEC);
  writer.set_machine(ELFIO::EM_X86_64);

  ELFIO::section* buildinfo_sec = writer.sections.add(".go.buildinfo");
  buildinfo_sec->set_type(ELFIO::SHT_PROGBITS);
  buildinfo_sec->set_flags(ELFIO::SHF_ALLOC | ELFIO::SHF_WRITE);
  buildinfo_sec->set_addr_align(16);
  buildinfo_sec->set_data(section_bytes.data(), section_bytes.size());

  ELFIO::segment* load_seg = writer.segments.add();
  load_seg->set_type(ELFIO::PT_LOAD);
  load_seg->set_flags(ELFIO::PF_R | ELFIO::PF_W);
  load_seg->set_align(0x1000);
  load_seg->add_section_index(buildinfo_sec->get_index(), buildinfo_sec->get_addr_align());

  ::px::testing::TempDir temp_dir;
  const std::filesystem::path elf_path = temp_dir.path() / "large_buildinfo_go_bin";
  ASSERT_TRUE(writer.save(elf_path.string()));

  ASSERT_OK_AND_ASSIGN(std::unique_ptr<ElfReader> elf_reader, ElfReader::Create(elf_path.string()));
  ASSERT_OK_AND_ASSIGN(auto pair, ReadGoBuildInfo(elf_reader.get()));
  EXPECT_EQ(pair.first, "1.24.2");
  EXPECT_EQ(pair.second.deps.size(), 902U);
  EXPECT_THAT(pair.second.deps,
              Contains(AllOf(Field(&Module::path, StrEq("golang.org/x/net")),
                             Field(&Module::version, StrEq("v0.33.0")))));
  EXPECT_THAT(pair.second.deps,
              Contains(AllOf(Field(&Module::path, StrEq("google.golang.org/grpc")),
                             Field(&Module::replace,
                                   Pointee(AllOf(Field(&Module::path, StrEq("../local/grpc")),
                                                 Field(&Module::version, StrEq("(devel)"))))))));
}

}  // namespace obj_tools
}  // namespace stirling
}  // namespace px
