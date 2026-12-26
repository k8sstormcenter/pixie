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

#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <random>
#include <string>
#include <thread>

#include <absl/strings/escaping.h>
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include "src/common/exec/subprocess.h"
#include "src/common/system/kernel_version.h"
#include "src/common/system/proc_pid_path.h"
#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http/credentials.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http2/grpc.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http2/testing/greeter_server.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http2/testing/proto/greet.grpc.pb.h"
#include "src/stirling/source_connectors/socket_tracer/testing/container_images/py_grpc_hello_world_container.h"
#include "src/stirling/source_connectors/socket_tracer/testing/socket_trace_bpf_test_fixture.h"
#include "src/stirling/source_connectors/socket_tracer/uprobe_manager.h"
#include "src/stirling/testing/common.h"
#include "src/stirling/utils/linux_headers.h"

namespace px {
namespace stirling {

using ::px::stirling::testing::FindRecordIdxMatchesPID;
using ::px::system::ProcPidPath;
using ::px::types::ColumnWrapperRecordBatch;
using ::testing::AllOf;
using ::testing::AnyOf;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::StrEq;

StatusOr<md::UPID> ToUPID(uint32_t pid) {
  PX_ASSIGN_OR_RETURN(int64_t pid_start_time, system::GetPIDStartTimeTicks(ProcPidPath(pid)));
  return md::UPID{/* asid */ 0, pid, pid_start_time};
}

class GRPCServer {
 public:
  static constexpr std::string_view kServerPath =
      "src/stirling/source_connectors/socket_tracer/protocols/http2/testing/go_grpc_server/"
      "golang_$0_grpc_server";

  GRPCServer() = default;

  void LaunchServer(std::string go_version, bool use_https, bool use_creds, int conn_wrappers = 0) {
    std::string server_path = absl::Substitute(kServerPath, go_version);
    server_path = px::testing::BazelRunfilePath(server_path).string();
    CHECK(fs::Exists(server_path));

    const std::string https_flag = use_https ? "--https=true" : "--https=false";
    // Let server pick random port in order avoid conflicting.
    const std::string port_flag = "--port=0";

    const std::string creds_flag = use_creds ? "--creds=true" : "--creds=false";
    PX_CHECK_OK(s_.Start({server_path, https_flag, port_flag, creds_flag,
                          absl::StrCat("--conn_wrappers=", conn_wrappers)}));
    LOG(INFO) << "Server PID: " << s_.child_pid();

    std::string port_str;
    for (int i = 0; i < 30 && port_str.empty(); ++i) {
      sleep(1);
      PX_CHECK_OK(s_.Stdout(&port_str));
    }
    CHECK(absl::SimpleAtoi(port_str, &port_));
    CHECK_NE(0, port_);
  }

  int port() { return port_; }
  int pid() { return s_.child_pid(); }

  SubProcess s_;
  int port_ = -1;
};

class GRPCClient {
 public:
  static constexpr std::string_view kClientPath =
      "src/stirling/source_connectors/socket_tracer/protocols/http2/testing/go_grpc_client/"
      "golang_$0_grpc_client";

  void LaunchClient(std::string_view go_version, bool use_compression, bool use_https, int port) {
    std::string client_path = absl::Substitute(kClientPath, go_version);
    client_path = px::testing::BazelRunfilePath(client_path).string();

    CHECK(fs::Exists(client_path));

    const std::string https_flag = use_https ? "--https=true" : "--https=false";
    const std::string compression_flag =
        use_compression ? "--compression=true" : "--compression=false";
    PX_CHECK_OK(c_.Start({client_path, https_flag, compression_flag, "-once", "-name=PixieLabs",
                          absl::StrCat("-address=localhost:", port)}));
    LOG(INFO) << "Client PID: " << c_.child_pid();
    CHECK_EQ(0, c_.Wait());
  }

  SubProcess c_;
};

struct TestParams {
  std::string go_version;
  bool use_compression;
  bool use_https;
  bool use_creds = false;
  // Servers such as etcd wrap an accepted connection more than once before gRPC gets it.
  int conn_wrappers = 0;
};

using TestFixture = testing::SocketTraceBPFTestFixture</* TClientSideTracing */ false>;

class GRPCTraceTest : public TestFixture, public ::testing::WithParamInterface<TestParams> {
 protected:
  GRPCTraceTest() {}

  void TearDown() override {
    TestFixture::TearDown();
    server_.s_.Kill();
    CHECK_EQ(9, server_.s_.Wait()) << "Server should have been killed.";
  }

  GRPCServer server_;
  GRPCClient client_;
};

TEST_P(GRPCTraceTest, CaptureRPCTraceRecord) {
  auto params = GetParam();

  PX_SET_FOR_SCOPE(FLAGS_socket_tracer_enable_http2_gzip, params.use_compression);
  server_.LaunchServer(params.go_version, params.use_https, params.use_creds, params.conn_wrappers);

  // Deploy uprobes on the newly launched server.
  RefreshContext(/* blocking_deploy_uprobes */ true);

  StartTransferDataThread();

  client_.LaunchClient(params.go_version, params.use_compression, params.use_https, server_.port());

  StopTransferDataThread();

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kHTTPTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& rb, tablets);
  const std::vector<size_t> target_record_indices =
      FindRecordIdxMatchesPID(rb, kHTTPUPIDIdx, server_.pid());
  ASSERT_GE(target_record_indices.size(), 1);

  // We should get exactly one record.
  const size_t idx = target_record_indices.front();
  const std::string scheme_text = params.use_https ? R"(":scheme":"https")" : R"(":scheme":"http")";

  md::UPID upid(rb[kHTTPUPIDIdx]->Get<types::UInt128Value>(idx).val);
  ASSERT_OK_AND_ASSIGN(md::UPID expected_upid, ToUPID(server_.pid()));
  EXPECT_EQ(upid, expected_upid);

  EXPECT_THAT(
      std::string(rb[kHTTPReqHeadersIdx]->Get<types::StringValue>(idx)),
      AllOf(HasSubstr(absl::Substitute(R"(":authority":"localhost:$0")", server_.port())),
            HasSubstr(R"(":method":"POST")"), HasSubstr(scheme_text),
            HasSubstr(absl::StrCat(R"(":scheme":)", params.use_https ? R"("https")" : R"("http")")),
            HasSubstr(R"("content-type":"application/grpc")"), HasSubstr(R"("grpc-timeout")"),
            HasSubstr(R"("te":"trailers","user-agent")")));
  EXPECT_THAT(
      std::string(rb[kHTTPRespHeadersIdx]->Get<types::StringValue>(idx)),
      AllOf(HasSubstr(R"(":status":"200")"), HasSubstr(R"("content-type":"application/grpc")"),
            HasSubstr(R"("grpc-message":"")"), HasSubstr(R"("grpc-status":"0"})")));
  EXPECT_THAT(std::string(rb[kHTTPRemoteAddrIdx]->Get<types::StringValue>(idx)),
              AnyOf(HasSubstr("127.0.0.1"), HasSubstr("::1")));
  EXPECT_EQ(2, rb[kHTTPMajorVersionIdx]->Get<types::Int64Value>(idx).val);
  EXPECT_EQ(0, rb[kHTTPMinorVersionIdx]->Get<types::Int64Value>(idx).val);
  EXPECT_EQ(static_cast<uint64_t>(HTTPContentType::kGRPC),
            rb[kHTTPContentTypeIdx]->Get<types::Int64Value>(idx).val);

  EXPECT_EQ(rb[kHTTPReqBodyIdx]->Get<types::StringValue>(idx).string(),
            "1 {\n  10: 105\n  15: 105\n  12: 0x7362614c\n}");
  EXPECT_EQ(rb[kHTTPRespBodyIdx]->Get<types::StringValue>(idx).string(), R"(1: "Hello PixieLabs")");
}

INSTANTIATE_TEST_SUITE_P(SecurityModeTest, GRPCTraceTest,
                         ::testing::Values(
                             // Did not enumerate all combinations, as they are independent based on
                             // our knowledge, and to minimize test size to reduce flakiness.
                             TestParams{"1_23", true, true}, TestParams{"1_23", true, false},
                             TestParams{"1_24", true, true}, TestParams{"1_24", true, false},
                             TestParams{"boringcrypto", true, true},
                             TestParams{"1_24", true, true, true},
                             TestParams{"1_24", true, false, false, 2},
                             TestParams{"1_24", true, false, false, 4},
                             TestParams{"1_24", true, true, true, 2}));

class GRPCTraceHeaderCapTest : public TestFixture {
 protected:
  void TearDown() override {
    TestFixture::TearDown();
    server_.s_.Kill();
    CHECK_EQ(9, server_.s_.Wait()) << "Server should have been killed.";
  }

  GRPCServer server_;
};

TEST_F(GRPCTraceHeaderCapTest, LargeHeaderArrivesInFullAndOversizedTokenHasNoPrefixHash) {
  server_.LaunchServer("1_24", /*use_https=*/false, /*use_creds=*/false);
  RefreshContext(/* blocking_deploy_uprobes */ true);
  StartTransferDataThread();

  auto channel = ::grpc::CreateChannel(absl::StrCat("localhost:", server_.port()),
                                       ::grpc::InsecureChannelCredentials());
  auto stub = protocols::http2::testing::Greeter::NewStub(channel);

  // 1) >= 1 KiB non-credential header + >= 1 KiB ServiceAccount-sized Bearer JWT (<= 2048B).
  const std::string kLargeCustomVal(1200, 'v');
  const std::string jwt_payload = absl::StrCat(
      R"({"iss":"https://kubernetes.default.svc","sub":"system:serviceaccount:ns:pod-sa",)",
      R"("kubernetes.io":{"namespace":"ns","pod":{"name":"pod-1","uid":"uid-1"}},)", R"("pad":")",
      std::string(550, 'p'), R"("})");
  const std::string jwt_sig = absl::WebSafeBase64Escape(std::string(256, 's'));
  const std::string jwt_token =
      absl::StrCat(absl::WebSafeBase64Escape(R"({"alg":"RS256","kid":"k1"})"), ".",
                   absl::WebSafeBase64Escape(jwt_payload), ".", jwt_sig);
  ASSERT_GT(jwt_token.size(), 1024U);
  ASSERT_LE(7U + jwt_token.size(), 2048U);

  {
    ::grpc::ClientContext ctx;
    ctx.AddMetadata("x-large-header", kLargeCustomVal);
    ctx.AddMetadata("authorization", absl::StrCat("Bearer ", jwt_token));
    protocols::http2::testing::HelloRequest req;
    req.set_name("LargeHeader");
    protocols::http2::testing::HelloReply reply;
    ASSERT_TRUE(stub->SayHello(&ctx, req, &reply).ok());
  }

  // 2) > 2048B header values: non-credential gets explicit truncation marker,
  //    and credential header emits <cred:truncated> with NO prefix sha256 fingerprint.
  const std::string kOversizedCustomVal(2300, 'z');
  const std::string kOversizedSecret(2300, 'q');
  {
    ::grpc::ClientContext ctx;
    ctx.AddMetadata("x-oversized-header", kOversizedCustomVal);
    ctx.AddMetadata("authorization", absl::StrCat("Bearer ", kOversizedSecret));
    protocols::http2::testing::HelloRequest req;
    req.set_name("OversizedHeader");
    protocols::http2::testing::HelloReply reply;
    ASSERT_TRUE(stub->SayHello(&ctx, req, &reply).ok());
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  StopTransferDataThread();

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kHTTPTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& rb, tablets);
  const std::vector<size_t> indices = FindRecordIdxMatchesPID(rb, kHTTPUPIDIdx, server_.pid());
  ASSERT_GE(indices.size(), 2U);

  std::vector<std::string> req_headers_list;
  for (size_t idx : indices) {
    req_headers_list.push_back(std::string(rb[kHTTPReqHeadersIdx]->Get<types::StringValue>(idx)));
  }

  const std::string expected_full_auth =
      absl::StrCat("Bearer <cred:sha256=", protocols::http::CredentialFingerprint(jwt_token),
                   R"( jwt={\"alg\":\"RS256\",\"iss\":\"https://kubernetes.default.svc\",)"
                   R"(\"sub\":\"system:serviceaccount:ns:pod-sa\",)"
                   R"(\"kubernetes.io\":{\"namespace\":\"ns\",)"
                   R"(\"pod\":{\"name\":\"pod-1\",\"uid\":\"uid-1\"}}}>)");

  bool saw_large = false;
  bool saw_oversized = false;
  for (const std::string& hdrs : req_headers_list) {
    if (absl::StrContains(hdrs, "x-large-header")) {
      saw_large = true;
      EXPECT_THAT(hdrs, HasSubstr(absl::StrCat(R"("x-large-header":")", kLargeCustomVal, R"(")")));
      EXPECT_THAT(hdrs, HasSubstr(expected_full_auth));
      EXPECT_THAT(hdrs, Not(HasSubstr(jwt_sig)));
    }
    if (absl::StrContains(hdrs, "x-oversized-header")) {
      saw_oversized = true;
      EXPECT_THAT(hdrs, HasSubstr(absl::StrCat(R"("x-oversized-header":")",
                                               kOversizedCustomVal.substr(0, 2048),
                                               R"(... [TRUNCATED]")")));
      EXPECT_THAT(hdrs, HasSubstr(R"("authorization":"Bearer <cred:truncated>")"));
      EXPECT_THAT(hdrs, Not(HasSubstr("sha256=")));
      EXPECT_THAT(hdrs, Not(HasSubstr(kOversizedSecret.substr(0, 32))));
    }
  }
  EXPECT_TRUE(saw_large);
  EXPECT_TRUE(saw_oversized);
}

// The gzip writer hands its output over in small pieces, so gRPC writes many of them per data
// frame.
TEST_F(GRPCTraceHeaderCapTest, LargeCompressedResponseArrivesInFull) {
  PX_SET_FOR_SCOPE(FLAGS_socket_tracer_enable_http2_gzip, true);
  server_.LaunchServer("1_24", /*use_https=*/false, /*use_creds=*/false);
  RefreshContext(/* blocking_deploy_uprobes */ true);
  StartTransferDataThread();

  auto channel = ::grpc::CreateChannel(absl::StrCat("localhost:", server_.port()),
                                       ::grpc::InsecureChannelCredentials());
  auto stub = protocols::http2::testing::Greeter::NewStub(channel);

  // Random letters so the gzip body spans more byte-slices than the old cap: about 1.6 KiB of
  // gzip, some seven of the slices grpc-go hands to one writeData call, above the old cap of 4 but
  // small enough that one perf-buffer read holds the whole burst. Without the cap raised to 72 the
  // capture stops at slice 4, so the gzip stream has a gap and decodes to nothing on every call.
  // With the fix a call decodes in full unless a perf-buffer read drops a piece.
  //
  // The 2-CPU qemu drops pieces when the buffer is behind, and back-to-back calls on one connection
  // all land in the same behind buffer, so retrying alone does not decorrelate. Make several calls
  // AND space them so the buffer drains between bursts, which makes each call an independent draw;
  // then require that at least one decodes. Without the fix none ever can, with the fix a spaced,
  // small-body call almost always does.
  std::minstd_rand rng(1);
  std::string name;
  for (int i = 0; i < 1600; ++i) {
    name.push_back('a' + rng() % 26);
  }

  constexpr int kCalls = 6;
  constexpr auto kSpaceBetweenCalls = std::chrono::milliseconds(150);
  for (int i = 0; i < kCalls; ++i) {
    if (i > 0) {
      std::this_thread::sleep_for(kSpaceBetweenCalls);
    }
    ::grpc::ClientContext ctx;
    ctx.set_compression_algorithm(GRPC_COMPRESS_GZIP);
    protocols::http2::testing::HelloRequest req;
    req.set_name(name);
    protocols::http2::testing::HelloReply reply;
    ASSERT_TRUE(stub->SayHello(&ctx, req, &reply).ok());
    ASSERT_EQ(reply.message(), absl::StrCat("Hello ", name));
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  StopTransferDataThread();

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kHTTPTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& rb, tablets);
  const std::vector<size_t> indices = FindRecordIdxMatchesPID(rb, kHTTPUPIDIdx, server_.pid());
  ASSERT_GE(indices.size(), 1U);

  // Every response was marked gzip, and at least one body must decode to the start of the long
  // message. A gzip stream with a gap yields no text at all, so a decoded substring is proof the
  // whole slice run was captured, not truncated at the old cap of four.
  bool saw_gzip_hdr = false;
  bool saw_decoded_body = false;
  const std::string expected_body = absl::StrCat(R"(1: "Hello )", name.substr(0, 32));
  for (size_t idx : indices) {
    if (absl::StrContains(std::string(rb[kHTTPRespHeadersIdx]->Get<types::StringValue>(idx)),
                          R"("grpc-encoding":"gzip")")) {
      saw_gzip_hdr = true;
    }
    if (absl::StrContains(std::string(rb[kHTTPRespBodyIdx]->Get<types::StringValue>(idx)),
                          expected_body)) {
      saw_decoded_body = true;
    }
  }
  EXPECT_TRUE(saw_gzip_hdr);
  EXPECT_TRUE(saw_decoded_body);
}

class PyGRPCTraceTest : public testing::SocketTraceBPFTestFixture</* TClientSideTracing */ false> {
 protected:
  PyGRPCTraceTest() {
    // This takes effect before initializing socket tracer, so Python gRPC is actually enabled.
    FLAGS_stirling_enable_grpc_c_tracing = true;

    // This enables uprobe attachment after stirling has started running.
    FLAGS_stirling_rescan_for_dlopen = true;
  }

  void WaitForGrpcCProbes(uint32_t pid) {
    auto versions =
        bpf_tools::WrappedBCCMap<uint32_t, uint64_t>::Create(&source_->BCC(), "grpc_c_versions");
    for (int i = 0; i < 1200; ++i) {
      if (versions->GetValue(pid).ok()) {
        std::this_thread::sleep_for(kTransferDataPeriod);
        LOG(INFO) << absl::Substitute("gRPC C probes for pid $0 after $1 ms", pid, 50 * i);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    FAIL() << "No gRPC C probes for pid " << pid;
  }
};

// Test that socket tracker can trace Python gRPC server's message.
TEST_F(PyGRPCTraceTest, VerifyTraceRecords) {
  ASSERT_OK_AND_ASSIGN(const system::KernelVersion kernel_version, system::GetKernelVersion());
  const system::KernelVersion kKernelVersion5_3 = {5, 3, 0};
  if (system::CompareKernelVersions(kernel_version, kKernelVersion5_3) ==
      system::KernelVersionOrder::kOlder) {
    LOG(WARNING) << absl::Substitute(
        "Skipping because host kernel version $0 is older than $1, "
        "old kernel versions do not support bounded loops, which is required by grpc_c_trace.c",
        kernel_version.ToString(), kKernelVersion5_3.ToString());
    return;
  }

  StartTransferDataThread();

  testing::PyGRPCHelloWorld client;
  testing::PyGRPCHelloWorld server;

  // First start the server so the process can be detected by socket tracer.
  PX_CHECK_OK(server.Run(std::chrono::seconds{60}, /*options*/ {},
                         /*args*/ {"python", "helloworld/greeter_server.py"}));
  WaitForGrpcCProbes(server.process_pid());
  PX_CHECK_OK(
      client.Run(std::chrono::seconds{60},
                 /*options*/ {absl::Substitute("--network=container:$0", server.container_name())},
                 /*args*/ {"python", "helloworld/greeter_client.py"}));
  // The client sends only 1 request and then exits. So we can wait for it to finish.
  client.Wait();

  StopTransferDataThread();

  std::vector<TaggedRecordBatch> tablets = ConsumeRecords(SocketTraceConnector::kHTTPTableNum);
  ASSERT_NOT_EMPTY_AND_GET_RECORDS(const types::ColumnWrapperRecordBatch& rb, tablets);

  const std::vector<size_t> target_record_indices =
      FindRecordIdxMatchesPID(rb, kHTTPUPIDIdx, server.process_pid());
  ASSERT_EQ(target_record_indices.size(), 1);
  const size_t idx = target_record_indices.front();

  md::UPID upid(rb[kHTTPUPIDIdx]->Get<types::UInt128Value>(idx).val);
  ASSERT_OK_AND_ASSIGN(md::UPID expected_upid, ToUPID(server.process_pid()));
  EXPECT_EQ(upid, expected_upid);

  EXPECT_THAT(
      rb[kHTTPReqHeadersIdx]->Get<types::StringValue>(idx).string(),
      AllOf(HasSubstr(R"(":authority":"localhost:50051")"), HasSubstr(R"(":method":"POST")"),
            HasSubstr(R"(":scheme":"http")"), HasSubstr(R"("content-type":"application/grpc")"),
            HasSubstr(R"("te":"trailers")")));
  EXPECT_THAT(rb[kHTTPReqBodyIdx]->Get<types::StringValue>(idx).string(), HasSubstr(R"(1: "you")"));
  EXPECT_THAT(rb[kHTTPRespBodyIdx]->Get<types::StringValue>(idx).string(),
              HasSubstr(R"(1: "Hello, you!")"));

  EXPECT_THAT(
      std::string(rb[kHTTPRespHeadersIdx]->Get<types::StringValue>(idx)),
      AllOf(HasSubstr(R"(":status":"200")"), HasSubstr(R"("content-type":"application/grpc")"),
            HasSubstr(R"("grpc-message":"")"), HasSubstr(R"("grpc-status":"0"})")));
  EXPECT_THAT(std::string(rb[kHTTPRemoteAddrIdx]->Get<types::StringValue>(idx)),
              AnyOf(HasSubstr("127.0.0.1"), HasSubstr("::1")));
  EXPECT_EQ(2, rb[kHTTPMajorVersionIdx]->Get<types::Int64Value>(idx).val);
  EXPECT_EQ(0, rb[kHTTPMinorVersionIdx]->Get<types::Int64Value>(idx).val);
  EXPECT_EQ(static_cast<uint64_t>(HTTPContentType::kGRPC),
            rb[kHTTPContentTypeIdx]->Get<types::Int64Value>(idx).val);
}

}  // namespace stirling
}  // namespace px
