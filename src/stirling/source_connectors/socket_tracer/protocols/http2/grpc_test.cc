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

#include "src/stirling/source_connectors/socket_tracer/protocols/http2/grpc.h"

#include <zlib.h>

#include <random>
#include <string>
#include <utility>

#include "src/common/base/base.h"
#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http2/testing/proto/greet.pb.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/http2/testing/proto/multi_fields.pb.h"

namespace px {
namespace stirling {
namespace grpc {

using ::google::protobuf::TextFormat;
using ::px::stirling::protocols::http2::testing::HelloReply;
using ::px::stirling::protocols::http2::testing::HelloRequest;
using ::px::stirling::protocols::http2::testing::MultiFieldsMessage;
using ::testing::HasSubstr;
using ::testing::StrEq;

std::string PackGRPCMsg(std::string_view serialized_pb) {
  std::string s;
  // Uncompressed.
  s.push_back('\x00');

  uint32_t size_be = htonl(serialized_pb.size());
  std::string_view size_bytes(reinterpret_cast<char*>(&size_be), sizeof(uint32_t));
  s.append(size_bytes);
  s.append(serialized_pb);
  return s;
}

TEST(ParseProtobufTest, VariousCornerCasesInInput) {
  EXPECT_THAT(ParsePB(""), StrEq("<Failed to parse protobuf>"));
  EXPECT_THAT(ParsePB("a"), StrEq("<Failed to parse protobuf>"));
  EXPECT_THAT(ParsePB("aa"), StrEq("<Failed to parse protobuf>"));
  EXPECT_THAT(ParsePB("aaa"), StrEq("<Failed to parse protobuf>"));
  EXPECT_THAT(ParsePB("aaaa"), StrEq("<Failed to parse protobuf>"));
  EXPECT_THAT(ParsePB("aaaaa"), StrEq(""));
  {
    std::string text;
    std::string_view s = CreateStringView<char>("\x00\x00\x00\x00\x00");
    EXPECT_THAT(ParsePB(s), StrEq(""));
    EXPECT_THAT(ParsePB(s), StrEq(""));
  }
  {
    std::string text;
    std::string_view data = "test";
    std::string_view header = CreateStringView<char>("\x00\x00\x00\x00\x04");
    std::string invalid_serialized_pb = absl::StrCat(header, data);
    EXPECT_THAT(ParsePB(invalid_serialized_pb), StrEq("<Failed to parse protobuf>"));
    EXPECT_THAT(ParsePB(invalid_serialized_pb), StrEq("<Failed to parse protobuf>"));
  }
}

TEST(ParsePB, Basic) {
  HelloRequest req;
  req.set_name("pixielabs");
  std::string s = PackGRPCMsg(req.SerializeAsString());
  EXPECT_EQ(ParsePB(s), "1 {\n  14: 105\n  15: 105\n  12: 0x7362616c\n}");
}

TEST(ParsePB, MultipleGRPCLengthPrefixedMessages) {
  std::string_view data = CreateStringView<char>(
      "\x00\x00\x00\x00\x0D\x0A\x0B\x48\x65\x6C\x6C\x6F\x20\x77\x6F\x72\x6C\x64"
      "\x00\x00\x00\x00\x0D\x0A\x0B\x48\x65\x6C\x6C\x6F\x20\x77\x6F\x72\x6C\x64"
      "\x00\x00\x00\x00\x0D\x0A\x0B\x48\x65\x6C\x6C\x6F\x20\x77\x6F\x72\x6C\x64");
  EXPECT_THAT(ParsePB(data), StrEq(R"(1: "Hello world")"
                                   "\n"
                                   R"(1: "Hello world")"
                                   "\n"
                                   R"(1: "Hello world")"));
}

TEST(ParsePB, LongStringTruncation) {
  std::string_view data = CreateStringView<char>(
      "\x00\x00\x00\x00\x49\x0A\x47This is a long string. It is so long that is expected to get "
      "truncated.");
  EXPECT_THAT(ParsePB(data, /*is_gzipped*/ false, /*str_field_truncation_len*/ 32),
              StrEq(R"(1: "This is a long string. It is so ...<truncated>...")"));
}

// Tests that ParsePB() can parse partial serialized message, and produces partial text format.
TEST(ParsePb, ParsingPartialMessage) {
  const std::string program_protobuf = R"proto(
                                       b: true
                                       i32: 100
                                       i64: 200
                                       f: 1.2345
                                       bs: "1234"
                                       str: "string"
                                       )proto";
  MultiFieldsMessage multi_fields_msg;

  ASSERT_TRUE(TextFormat::ParseFromString(program_protobuf, &multi_fields_msg));
  std::string data = multi_fields_msg.SerializeAsString();

  ASSERT_GT(data.size(), 10);
  // Truncate data to 100 bytes.
  data.resize(10);

  // gRPC payload has 5 bytes header: <compression 1 byte> + <size 4 bytes>.
  std::string_view grpc_payload_header = CreateStringView<char>("\x00\x00\x00\x00\x0A");
  std::string message = absl::StrCat(grpc_payload_header, data);

  EXPECT_THAT(ParsePB(message), StrEq(R"(1: 1
2: 100
3: 200
4: 0x00000419)"));
}

// Tests that result of parsing when the gunzip fails and other failures.
TEST(ParsePbTest, ParsingInvalidGZippedData) {
  std::string_view data = CreateStringView<char>("\x01\x00\x00\x00\x01\x0A");
  EXPECT_THAT(ParsePB(data, /*is_gzipped*/ false), StrEq("<Non-gzip decompression not supported>"));
  EXPECT_THAT(ParsePB(data, /*is_gzipped*/ true), StrEq("<GZip decompression is disabled>"));
  FLAGS_socket_tracer_enable_http2_gzip = true;
  EXPECT_THAT(ParsePB(data, /*is_gzipped*/ true), StrEq("<Failed to gunzip data>"));
  FLAGS_socket_tracer_enable_http2_gzip = false;
}

std::string GZip(const std::string& in) {
  z_stream zs = {};
  CHECK_EQ(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, MAX_WBITS + 16, /*memLevel*/ 8,
                        Z_DEFAULT_STRATEGY),
           Z_OK);
  std::string out(deflateBound(&zs, in.size()), '\0');
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
  zs.avail_in = in.size();
  zs.next_out = reinterpret_cast<Bytef*>(out.data());
  zs.avail_out = out.size();
  CHECK_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
  out.resize(zs.total_out);
  deflateEnd(&zs);
  return out;
}

class GZippedReplyTest : public ::testing::Test {
 protected:
  void SetUp() override {
    FLAGS_socket_tracer_enable_http2_gzip = true;
    std::minstd_rand rng(1);
    message_ = "Hello ";
    for (int i = 0; i < 3000; ++i) {
      message_.push_back('a' + rng() % 26);
    }
    HelloReply reply;
    reply.set_message(message_);
    grpc_msg_ = PackGRPCMsg(GZip(reply.SerializeAsString()));
    grpc_msg_[0] = '\x01';
    ASSERT_GT(grpc_msg_.size(), 1024U);
  }

  void TearDown() override { FLAGS_socket_tracer_enable_http2_gzip = false; }

  std::string message_;
  std::string grpc_msg_;
};

TEST_F(GZippedReplyTest, CompleteMessage) {
  EXPECT_THAT(ParsePB(grpc_msg_, /*is_gzipped*/ true),
              StrEq(absl::StrCat("1: \"", message_, "\"")));
}

// The body limit cuts long messages. What was kept has to be decoded, as for uncompressed ones.
TEST_F(GZippedReplyTest, StartOfTruncatedMessage) {
  const std::string text = ParsePB(std::string_view(grpc_msg_).substr(0, 512), /*is_gzipped*/ true,
                                   /*str_field_truncation_len*/ 64);
  EXPECT_THAT(text, HasSubstr(absl::StrCat("1: \"", message_.substr(0, 64))));
}

TEST_F(GZippedReplyTest, TruncatedInGZipHeader) {
  EXPECT_THAT(ParsePB(std::string_view(grpc_msg_).substr(0, 5 + 6), /*is_gzipped*/ true),
              StrEq("<Failed to gunzip data>"));
}

// All announced bytes are present, but the gzip stream is not intact.
TEST_F(GZippedReplyTest, CorruptMessage) {
  grpc_msg_.back() ^= 0x01;
  EXPECT_THAT(ParsePB(grpc_msg_, /*is_gzipped*/ true), StrEq("<Failed to gunzip data>"));
}

// Tests that request & response bodies are unchanged if the grpc-encoding has a value that is not
// gzip.
TEST(ParseReqRespBodyTest, BodyUnchangedForUnsupportedCompressionAlgo) {
  protocols::http2::Stream http2_stream;
  http2_stream.send.mutable_data()->assign("sent message");
  http2_stream.send.mutable_headers()->insert(std::make_pair("grpc-encoding", "7zip"));
  http2_stream.recv.mutable_data()->assign("recv message");
  ParseReqRespBody(&http2_stream);
  EXPECT_THAT(http2_stream.send.data(), StrEq("sent message"));
  EXPECT_THAT(http2_stream.recv.data(), StrEq("recv message"));
}

std::string MakeK8sPBEnvelope(std::string_view api_version, std::string_view kind,
                              std::string_view raw) {
  std::string type_meta;
  type_meta.push_back('\x0a');
  type_meta.push_back(static_cast<char>(api_version.size()));
  type_meta.append(api_version);
  type_meta.push_back('\x12');
  type_meta.push_back(static_cast<char>(kind.size()));
  type_meta.append(kind);

  std::string env("k8s\0", 4);
  env.push_back('\x0a');
  env.push_back(static_cast<char>(type_meta.size()));
  env.append(type_meta);
  env.push_back('\x12');
  env.push_back(static_cast<char>(raw.size()));
  env.append(raw);
  return env;
}

TEST(ParseK8sPBTest, DecodesLeasePutRequestAndResponse) {
  // Minimal nested Lease metadata: field 1 (ObjectMeta) -> field 1 (name), field 3 (namespace).
  std::string meta;
  const std::string name = "cert-manager-cainjector-leader-election";
  const std::string ns = "kube-system";
  meta.push_back('\x0a');
  meta.push_back(static_cast<char>(name.size()));
  meta.append(name);
  meta.push_back('\x1a');
  meta.push_back(static_cast<char>(ns.size()));
  meta.append(ns);

  std::string raw;
  raw.push_back('\x0a');
  raw.push_back(static_cast<char>(meta.size()));
  raw.append(meta);

  const std::string body = MakeK8sPBEnvelope("coordination.k8s.io/v1", "Lease", raw);
  protocols::http2::Stream http2_stream;
  http2_stream.send.mutable_headers()->insert(
      std::make_pair("content-type", "application/vnd.kubernetes.protobuf"));
  http2_stream.send.mutable_data()->assign(body);
  http2_stream.recv.mutable_headers()->insert(
      std::make_pair("content-type", "application/vnd.kubernetes.protobuf"));
  http2_stream.recv.mutable_data()->assign(body);

  ParseReqRespBody(&http2_stream);

  for (const std::string& decoded : {http2_stream.send.data(), http2_stream.recv.data()}) {
    EXPECT_THAT(decoded, HasSubstr(R"(apiVersion: "coordination.k8s.io/v1")"));
    EXPECT_THAT(decoded, HasSubstr(R"(kind: "Lease")"));
    EXPECT_THAT(decoded, HasSubstr("cert-manager-cainjector-leader-election"));
    EXPECT_THAT(decoded, HasSubstr("kube-system"));
    EXPECT_EQ(decoded.find('\0'), std::string::npos);
  }
}

TEST(ParseK8sPBTest, RedactsSecretAndSecretList) {
  const std::string secret_body = MakeK8sPBEnvelope("v1", "Secret", "\x0a\x0asupersecret");
  EXPECT_THAT(ParseK8sPB(secret_body), StrEq("<redacted: k8s Secret protobuf>"));
  const std::string list_body = MakeK8sPBEnvelope("v1", "SecretList", "\x0a\x0asupersecret");
  EXPECT_THAT(ParseK8sPB(list_body), StrEq("<redacted: k8s Secret protobuf>"));
}

TEST(ParseK8sPBTest, HandlesTruncatedEnvelopeWithoutNulBytes) {
  const std::string raw = "\x0a\x20truncated-payload-bytes";
  std::string body = MakeK8sPBEnvelope("coordination.k8s.io/v1", "Lease", raw);
  body.resize(body.size() - 8);
  const std::string decoded = ParseK8sPB(body);
  EXPECT_THAT(decoded, HasSubstr(R"(apiVersion: "coordination.k8s.io/v1")"));
  EXPECT_THAT(decoded, HasSubstr(R"(kind: "Lease")"));
  EXPECT_EQ(decoded.find('\0'), std::string::npos);
}

}  // namespace grpc
}  // namespace stirling
}  // namespace px
