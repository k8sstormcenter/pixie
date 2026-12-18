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

#include <unistd.h>
#include <cstring>
#include <regex>
#include <string>

#include <gmock/gmock.h>

#include "src/common/testing/testing.h"
#include "src/stirling/source_connectors/dynamic_tracer/dynamic_trace_connector.h"

namespace px {
namespace stirling {

TEST(DynamicTraceConnectorTest, ConvertFields) {
  constexpr std::string_view kOutputStruct = R"(
      name: "out_table_value_t"
      fields {
        name: "tgid_"
        type: INT32
      }
      fields {
        name: "tgid_start_time_"
        type: UINT64
      }
      fields {
        name: "goid_"
        type: INT64
      }
      fields {
        name: "time_"
        type: UINT64
      }
      fields {
        name: "arg0"
        type: INT
      }
      fields {
        name: "arg1"
        type: BOOL
      }
      fields {
        name: "arg2"
        type: BOOL
      }
  )";

  ::px::stirling::dynamic_tracing::ir::physical::Struct output_struct;
  ASSERT_TRUE(
      google::protobuf::TextFormat::ParseFromString(std::string(kOutputStruct), &output_struct));

  BackedDataElements elements = ConvertFields(output_struct.fields());

  ASSERT_EQ(elements.elements().size(), 6);
  // Check that tgid_ and tgid_start_time_ -> upid.
  EXPECT_EQ(elements.elements()[0].name(), "upid");
  EXPECT_EQ(elements.elements()[1].name(), "goid_");
  EXPECT_EQ(elements.elements()[2].name(), "time_");
  EXPECT_EQ(elements.elements()[3].name(), "arg0");
  EXPECT_EQ(elements.elements()[4].name(), "arg1");
  EXPECT_EQ(elements.elements()[5].name(), "arg2");

  // There's a hack to convert any column with name "time_" to TIME64NS. Check that.
  EXPECT_EQ(elements.elements()[2].type(), types::TIME64NS);
}

TEST(DynamicTraceConnectorTest, StructDecoderExtractStringBoundsAndClamp) {
  {
    std::string truncated_buf(12, '\0');
    StructDecoder decoder(truncated_buf);
    EXPECT_NOT_OK(decoder.ExtractString());
  }
  {
    constexpr size_t kMaxStrLen = dynamic_tracing::kStructStringSize - sizeof(size_t) - 1;
    std::string buf(dynamic_tracing::kStructStringSize + 16, 'Z');
    size_t oversized_len = 500;
    std::memcpy(buf.data(), &oversized_len, sizeof(oversized_len));
    std::memset(buf.data() + sizeof(size_t), 'a', kMaxStrLen);
    buf[dynamic_tracing::kStructStringSize - 1] = 0;

    StructDecoder decoder(buf);
    ASSERT_OK_AND_ASSIGN(std::string s, decoder.ExtractString());
    EXPECT_EQ(s, std::string(kMaxStrLen, 'a'));
  }
}

TEST(DynamicTraceConnectorTest, StructDecoderExtractByteArrayBoundsAndClamp) {
  {
    std::string truncated_buf(20, '\0');
    StructDecoder decoder(truncated_buf);
    EXPECT_NOT_OK(decoder.ExtractByteArrayAsHex());
  }
  {
    constexpr size_t kMaxByteArrayLen = dynamic_tracing::kStructByteArraySize - sizeof(size_t) - 1;
    std::string buf(dynamic_tracing::kStructByteArraySize + 16, '\xff');
    size_t oversized_len = 500;
    std::memcpy(buf.data(), &oversized_len, sizeof(oversized_len));
    std::memset(buf.data() + sizeof(size_t), 0xab, kMaxByteArrayLen);
    buf[dynamic_tracing::kStructByteArraySize - 1] = 0;

    StructDecoder decoder(buf);
    ASSERT_OK_AND_ASSIGN(std::string hex, decoder.ExtractByteArrayAsHex());
    EXPECT_EQ(hex.size(), 2 * kMaxByteArrayLen);
  }
}

TEST(DynamicTraceConnectorTest, StructDecoderExtractStructBlobBoundsAndIndexValidation) {
  google::protobuf::RepeatedPtrField<dynamic_tracing::ir::physical::StructSpec> specs;
  auto* spec = specs.Add();
  auto* entry = spec->add_entries();
  entry->set_offset(0);
  entry->set_size(4);
  entry->set_type(dynamic_tracing::ir::shared::ScalarType::INT32);
  entry->set_path("/x");

  {
    std::string truncated_buf(16, '\0');
    StructDecoder decoder(truncated_buf);
    EXPECT_NOT_OK(decoder.ExtractStructBlobAsJSON(specs));
  }
  {
    std::string buf(dynamic_tracing::kStructBlobSize, '\0');
    size_t len = 4;
    int8_t neg_idx = -1;
    std::memcpy(buf.data(), &len, sizeof(len));
    std::memcpy(buf.data() + sizeof(len), &neg_idx, sizeof(neg_idx));
    StructDecoder decoder(buf);
    EXPECT_NOT_OK(decoder.ExtractStructBlobAsJSON(specs));
  }
  {
    std::string buf(dynamic_tracing::kStructBlobSize, '\0');
    size_t len = 4;
    int8_t oob_idx = 1;
    std::memcpy(buf.data(), &len, sizeof(len));
    std::memcpy(buf.data() + sizeof(len), &oob_idx, sizeof(oob_idx));
    StructDecoder decoder(buf);
    EXPECT_NOT_OK(decoder.ExtractStructBlobAsJSON(specs));
  }
  {
    std::string buf(dynamic_tracing::kStructBlobSize + 16, '\0');
    size_t oversized_len = 1024;
    int8_t valid_idx = 0;
    int32_t field_val = 42;
    std::memcpy(buf.data(), &oversized_len, sizeof(oversized_len));
    std::memcpy(buf.data() + sizeof(oversized_len), &valid_idx, sizeof(valid_idx));
    std::memcpy(buf.data() + sizeof(oversized_len) + sizeof(valid_idx), &field_val,
                sizeof(field_val));
    StructDecoder decoder(buf);
    ASSERT_OK_AND_ASSIGN(std::string json, decoder.ExtractStructBlobAsJSON(specs));
    EXPECT_EQ(json, R"({"x":42})");
  }
}

TEST(DynamicTraceConnectorTest, ParseStructBlobToJSONBoundsCheck) {
  {
    dynamic_tracing::ir::physical::StructSpec spec;
    auto* entry = spec.add_entries();
    entry->set_offset(4);
    entry->set_size(8);
    entry->set_type(dynamic_tracing::ir::shared::ScalarType::INT64);
    entry->set_path("/val");

    std::string short_bytes(8, '\0');
    EXPECT_NOT_OK(ParseStructBlobToJSON(spec, short_bytes));
  }
  {
    dynamic_tracing::ir::physical::StructSpec spec;
    auto* entry = spec.add_entries();
    entry->set_offset(-4);
    entry->set_size(4);
    entry->set_type(dynamic_tracing::ir::shared::ScalarType::INT32);
    entry->set_path("/val");

    std::string bytes(8, '\0');
    EXPECT_NOT_OK(ParseStructBlobToJSON(spec, bytes));
  }
}

}  // namespace stirling
}  // namespace px
