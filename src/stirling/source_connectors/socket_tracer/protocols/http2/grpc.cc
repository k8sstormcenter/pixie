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

#include <algorithm>
#include <utility>

#include <google/protobuf/empty.pb.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/text_format.h>
#include <google/protobuf/wire_format_lite.h>

#include <absl/strings/escaping.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>

#include "src/common/base/base.h"
#include "src/common/zlib/zlib_wrapper.h"
#include "src/stirling/utils/binary_decoder.h"

DEFINE_bool(socket_tracer_enable_http2_gzip, false,
            "If true, decompress gzipped request and response bodies of HTTP2 messages.");

namespace px {
namespace stirling {
namespace grpc {

using ::google::protobuf::Empty;
using ::google::protobuf::Message;
using ::google::protobuf::TextFormat;
using ::google::protobuf::internal::WireFormatLite;
using ::google::protobuf::io::CodedInputStream;
using ::px::stirling::protocols::http2::HalfStream;
using ::px::stirling::protocols::http2::Stream;

namespace {

constexpr std::string_view kK8sPBMagic("k8s\0", 4);
constexpr size_t kMaxGunzippedBytes = 1024 * 1024;
constexpr char kRedactedK8sSecret[] = "<redacted: k8s Secret protobuf>";

bool ReadLengthDelimitedSafe(CodedInputStream* in, std::string* out) {
  uint32_t len = 0;
  if (!in->ReadVarint32(&len)) {
    return false;
  }
  const size_t avail = static_cast<size_t>(in->BytesUntilLimit());
  const size_t to_read = std::min(static_cast<size_t>(len), avail);
  out->resize(to_read);
  if (to_read == 0) {
    return true;
  }
  return in->ReadRaw(out->data(), static_cast<int>(to_read));
}

void ParseK8sTypeMeta(std::string_view bytes, std::string* api_version, std::string* kind) {
  CodedInputStream in(reinterpret_cast<const uint8_t*>(bytes.data()),
                      static_cast<int>(bytes.size()));
  while (true) {
    uint32_t tag = in.ReadTag();
    if (tag == 0) {
      break;
    }
    const int field_num = WireFormatLite::GetTagFieldNumber(tag);
    const WireFormatLite::WireType wire_type = WireFormatLite::GetTagWireType(tag);
    if (wire_type == WireFormatLite::WIRETYPE_LENGTH_DELIMITED) {
      std::string val;
      if (!ReadLengthDelimitedSafe(&in, &val)) {
        break;
      }
      if (field_num == 1) {
        *api_version = std::move(val);
      } else if (field_num == 2) {
        *kind = std::move(val);
      }
    } else if (!WireFormatLite::SkipField(&in, tag)) {
      break;
    }
  }
}

void ParseK8sUnknownEnvelope(std::string_view bytes, std::string* api_version, std::string* kind,
                             std::string* raw, std::string* content_encoding,
                             std::string* content_type) {
  CodedInputStream in(reinterpret_cast<const uint8_t*>(bytes.data()),
                      static_cast<int>(bytes.size()));
  while (true) {
    uint32_t tag = in.ReadTag();
    if (tag == 0) {
      break;
    }
    const int field_num = WireFormatLite::GetTagFieldNumber(tag);
    const WireFormatLite::WireType wire_type = WireFormatLite::GetTagWireType(tag);
    if (wire_type == WireFormatLite::WIRETYPE_LENGTH_DELIMITED) {
      std::string val;
      if (!ReadLengthDelimitedSafe(&in, &val)) {
        break;
      }
      switch (field_num) {
        case 1:
          ParseK8sTypeMeta(val, api_version, kind);
          break;
        case 2:
          *raw = std::move(val);
          break;
        case 3:
          *content_encoding = std::move(val);
          break;
        case 4:
          *content_type = std::move(val);
          break;
        default:
          break;
      }
    } else if (!WireFormatLite::SkipField(&in, tag)) {
      break;
    }
  }
}

// Text format protobuf are not valid JSON. One obvious issue is that TextFormat uses unquoted
// field numbers as key: {1: "some string"}, which is not allowed in JSON.
Status PBWireToText(std::string_view message, TextFormat::Printer* pb_printer, std::string* text) {
  Empty empty_pb;
  const bool parse_succeeded = empty_pb.ParsePartialFromArray(message.data(), message.size());
  // Proceed to print text format protobuf even if the parse failed. This allows producing partial
  // message.
  const bool print_succeeded = pb_printer->PrintToString(empty_pb, text);
  if (!parse_succeeded) {
    return error::InvalidArgument("Failed to parse the serialized protobuf message");
  }
  if (!print_succeeded) {
    return error::InvalidArgument("Failed to print protobuf message to text format");
  }
  return Status::OK();
}

// Parses the gRPC payload into text format protobuf. In addition to parsing protobuf messages, this
// function extracts compression and length field, and also handles multiple concatenated payloads
// as well.
Status GRPCPBWireToText(std::string_view message, bool is_gzipped, std::string* text,
                        std::optional<int> str_field_truncation_len) {
  // 1 byte compression flag, and 4 bytes length field.
  constexpr size_t kGRPCMessageHeaderSizeBytes = 1 + sizeof(int32_t);
  if (message.size() < kGRPCMessageHeaderSizeBytes) {
    return error::InvalidArgument(
        "The gRPC message does not have enough data. "
        "Might be resulted from early termination of invalid RPC calls. "
        "E.g.: calling unimplemented method");
  }

  BinaryDecoder decoder(message);

  TextFormat::Printer pb_printer;
  pb_printer.SetTruncateStringFieldLongerThan(str_field_truncation_len.value_or(0));

  Status status;

  while (!decoder.eof()) {
    PX_ASSIGN_OR_RETURN(uint8_t compressed_flag, decoder.ExtractBEInt<uint8_t>());
    // gRPC spec states that it's OK to *not* compress even if grpc-encoding header has specified
    // compression algorithm, which is indicated by is_gzipped.
    bool is_compressed = compressed_flag == 1;
    if (is_compressed && !is_gzipped) {
      text->append("<Non-gzip decompression not supported>");
      continue;
    }

    PX_ASSIGN_OR_RETURN(uint32_t len, decoder.ExtractBEInt<uint32_t>());
    // Only extract remaining data if the data is truncated. Protobuf parsing produces a partial
    // result if the data is incomplete, so potential truncation could be tolerated.
    PX_ASSIGN_OR_RETURN(std::string_view data, decoder.ExtractString<char>(std::min(
                                                   static_cast<size_t>(len), decoder.BufSize())));

    if (is_compressed && is_gzipped && !FLAGS_socket_tracer_enable_http2_gzip) {
      text->append("<GZip decompression is disabled>");
      continue;
    }

    std::string gunzipped_data;
    if (is_compressed && is_gzipped) {
      // The body limit may have cut off the end of the message.
      auto data_or = px::zlib::InflateBounded(data, kMaxGunzippedBytes,
                                              /*accept_truncated_input*/ data.size() < len);
      if (data_or.ok()) {
        gunzipped_data = data_or.ConsumeValueOrDie();
      } else {
        text->append("<Failed to gunzip data>");
        continue;
      }
    }
    std::string pb_str;
    // Include the most recent status.
    status = PBWireToText(is_compressed ? gunzipped_data : data, &pb_printer, &pb_str);

    text->append(pb_str);
  }
  return status;
}

}  // namespace

// TODO(yzhao): Support reflection to get message types instead of empty message.
// TODO(yzhao): This wrapper is too thin, remove.
std::string ParsePB(std::string_view str, bool is_gzipped,
                    std::optional<int> str_field_truncation_len) {
  std::string text;
  Status s = GRPCPBWireToText(str, is_gzipped, &text, str_field_truncation_len);
  absl::StripTrailingAsciiWhitespace(&text);
  if (!s.ok() && text.empty()) {
    return "<Failed to parse protobuf>";
  }
  return text;
}

bool IsK8sPBContentType(std::string_view content_type) {
  return absl::StrContainsIgnoreCase(content_type, protocols::http2::headers::kContentTypeK8sPB);
}

bool IsK8sPBBody(std::string_view body) { return absl::StartsWith(body, kK8sPBMagic); }

std::string ParseK8sPB(std::string_view str, bool is_gzipped,
                       std::optional<int> str_field_truncation_len, bool decompress_gzip) {
  if (str.empty()) {
    return "";
  }
  std::string inflated;
  std::string_view payload = str;
  if (is_gzipped) {
    if (!decompress_gzip && !FLAGS_socket_tracer_enable_http2_gzip) {
      return "<GZip decompression is disabled>";
    }
    auto data_or =
        px::zlib::InflateBounded(str, kMaxGunzippedBytes, /*accept_truncated_input*/ true);
    if (!data_or.ok()) {
      return "<Failed to gunzip data>";
    }
    inflated = data_or.ConsumeValueOrDie();
    payload = inflated;
  }
  if (!IsK8sPBBody(payload)) {
    return "<Failed to parse k8s protobuf>";
  }
  payload.remove_prefix(kK8sPBMagic.size());

  std::string api_version;
  std::string kind;
  std::string raw;
  std::string content_encoding;
  std::string content_type;
  ParseK8sUnknownEnvelope(payload, &api_version, &kind, &raw, &content_encoding, &content_type);

  if (kind == "Secret" || kind == "SecretList") {
    return kRedactedK8sSecret;
  }

  TextFormat::Printer pb_printer;
  pb_printer.SetTruncateStringFieldLongerThan(str_field_truncation_len.value_or(0));

  std::string out;
  if (!api_version.empty()) {
    absl::StrAppend(&out, "apiVersion: \"", absl::CEscape(api_version), "\"");
  }
  if (!kind.empty()) {
    if (!out.empty()) {
      out.push_back(' ');
    }
    absl::StrAppend(&out, "kind: \"", absl::CEscape(kind), "\"");
  }
  if (!content_type.empty()) {
    if (!out.empty()) {
      out.push_back(' ');
    }
    absl::StrAppend(&out, "contentType: \"", absl::CEscape(content_type), "\"");
  }
  if (!content_encoding.empty()) {
    if (!out.empty()) {
      out.push_back(' ');
    }
    absl::StrAppend(&out, "contentEncoding: \"", absl::CEscape(content_encoding), "\"");
  }
  if (!raw.empty()) {
    std::string raw_text;
    Status s = PBWireToText(raw, &pb_printer, &raw_text);
    PX_UNUSED(s);
    absl::StripTrailingAsciiWhitespace(&raw_text);
    if (!raw_text.empty()) {
      if (!out.empty()) {
        out.push_back(' ');
      }
      absl::StrAppend(&out, "raw { ", raw_text, " }");
    }
  }
  if (out.empty()) {
    return "<Failed to parse k8s protobuf>";
  }
  return out;
}

void ParseReqRespBody(px::stirling::protocols::http2::Stream* http2_stream,
                      std::string_view truncation_suffix,
                      std::optional<int> str_field_truncation_len) {
  bool has_grpc_encoding = http2_stream->HasGRPCEncodingHeader();
  bool is_gzipped = http2_stream->HasGZipGRPCEncoding();
  if (has_grpc_encoding && !is_gzipped) {
    // Don't do anything if the compression is done with an unsupported algorithm.
    return;
  }
  if (http2_stream->HasGRPCContentType()) {
    *http2_stream->send.mutable_data() =
        ParsePB(http2_stream->send.data(), is_gzipped, str_field_truncation_len);
    *http2_stream->recv.mutable_data() =
        ParsePB(http2_stream->recv.data(), is_gzipped, str_field_truncation_len);
  } else {
    if (http2_stream->send.HasK8sPBContentType() || IsK8sPBBody(http2_stream->send.data())) {
      *http2_stream->send.mutable_data() =
          ParseK8sPB(http2_stream->send.data(), http2_stream->send.HasGZipContentEncoding(),
                     str_field_truncation_len);
    }
    if (http2_stream->recv.HasK8sPBContentType() || IsK8sPBBody(http2_stream->recv.data())) {
      *http2_stream->recv.mutable_data() =
          ParseK8sPB(http2_stream->recv.data(), http2_stream->recv.HasGZipContentEncoding(),
                     str_field_truncation_len);
    }
  }
  if (http2_stream->send.data_truncated()) {
    http2_stream->send.mutable_data()->append(truncation_suffix);
  }
  if (http2_stream->recv.data_truncated()) {
    http2_stream->recv.mutable_data()->append(truncation_suffix);
  }
}

}  // namespace grpc
}  // namespace stirling
}  // namespace px
