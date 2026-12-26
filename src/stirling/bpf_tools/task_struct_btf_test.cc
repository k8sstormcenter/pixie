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

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "src/common/testing/testing.h"
#include "src/stirling/bpf_tools/bpftrace_wrapper.h"
#include "src/stirling/bpf_tools/task_struct_resolver.h"

namespace px {
namespace stirling {
namespace utils {
namespace {

constexpr uint16_t kBTFMagic = 0xeb9f;
constexpr uint32_t kBTFKindInt = 1;
constexpr uint32_t kBTFKindStruct = 4;
constexpr uint32_t kBTFKindUnion = 5;
constexpr uint32_t kBTFKindEnum64 = 19;

struct TestBTFHeader {
  uint16_t magic;
  uint8_t version;
  uint8_t flags;
  uint32_t hdr_len;
  uint32_t type_off;
  uint32_t type_len;
  uint32_t str_off;
  uint32_t str_len;
};

struct TestBTFType {
  uint32_t name_off;
  uint32_t info;
  uint32_t size_or_type;
};

struct TestBTFMember {
  uint32_t name_off;
  uint32_t type;
  uint32_t offset;
};

class BTFBuilder {
 public:
  BTFBuilder() { str_sec_.push_back('\0'); }

  uint32_t AddString(std::string_view s) {
    const uint32_t off = static_cast<uint32_t>(str_sec_.size());
    str_sec_.append(s.data(), s.size());
    str_sec_.push_back('\0');
    return off;
  }

  uint32_t AddInt(std::string_view name, uint32_t byte_size) {
    TestBTFType t = {};
    t.name_off = AddString(name);
    t.info = kBTFKindInt << 24;
    t.size_or_type = byte_size;
    Append(&t, sizeof(t));
    const uint32_t encoding = byte_size * 8;
    Append(&encoding, sizeof(encoding));
    return ++next_type_id_;
  }

  uint32_t AddEnum64(std::string_view name) {
    TestBTFType t = {};
    t.name_off = AddString(name);
    t.info = (kBTFKindEnum64 << 24) | 1U;
    t.size_or_type = 8;
    Append(&t, sizeof(t));
    const uint32_t entry[3] = {AddString("VAL"), 1, 0};
    Append(entry, sizeof(entry));
    return ++next_type_id_;
  }

  uint32_t AddStructOrUnion(uint32_t kind, std::string_view name, uint32_t byte_size,
                            const std::vector<TestBTFMember>& members, bool kflag = false) {
    TestBTFType t = {};
    t.name_off = name.empty() ? 0 : AddString(name);
    t.info = (kind << 24) | static_cast<uint32_t>(members.size()) | (kflag ? (1U << 31) : 0U);
    t.size_or_type = byte_size;
    Append(&t, sizeof(t));
    for (const auto& m : members) {
      Append(&m, sizeof(m));
    }
    return ++next_type_id_;
  }

  std::string Build() const {
    TestBTFHeader hdr = {};
    hdr.magic = kBTFMagic;
    hdr.version = 1;
    hdr.flags = 0;
    hdr.hdr_len = sizeof(TestBTFHeader);
    hdr.type_off = 0;
    hdr.type_len = static_cast<uint32_t>(type_sec_.size());
    hdr.str_off = hdr.type_len;
    hdr.str_len = static_cast<uint32_t>(str_sec_.size());

    std::string out;
    out.resize(sizeof(hdr) + type_sec_.size() + str_sec_.size());
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (!type_sec_.empty()) {
      std::memcpy(out.data() + sizeof(hdr), type_sec_.data(), type_sec_.size());
    }
    if (!str_sec_.empty()) {
      std::memcpy(out.data() + sizeof(hdr) + type_sec_.size(), str_sec_.data(), str_sec_.size());
    }
    return out;
  }

 private:
  void Append(const void* data, size_t len) {
    const auto* p = reinterpret_cast<const char*>(data);
    type_sec_.append(p, len);
  }

  std::string type_sec_;
  std::string str_sec_;
  uint32_t next_type_id_ = 0;
};

TEST(TaskStructBTFTest, DirectMembersAtLargeOffsets) {
  BTFBuilder b;
  const uint32_t u64_id = b.AddInt("u64", 8);
  const uint32_t int_id = b.AddInt("int", 4);
  b.AddEnum64("sample_enum64");

  const std::vector<TestBTFMember> members = {
      {b.AddString("start_boottime"), u64_id, 8192U * 8U},
      {b.AddString("group_leader"), u64_id, 9216U * 8U},
      {b.AddString("exit_code"), int_id, 10240U * 8U},
  };
  b.AddStructOrUnion(kBTFKindStruct, "task_struct", 12288, members);

  ASSERT_OK_AND_ASSIGN(TaskStructOffsets offsets, ResolveTaskStructOffsetsFromBTFBytes(b.Build()));
  EXPECT_EQ(offsets.real_start_time_offset, 8192U);
  EXPECT_EQ(offsets.group_leader_offset, 9216U);
  EXPECT_EQ(offsets.exit_code_offset, 10240U);
}

TEST(TaskStructBTFTest, LegacyRealStartTimeField) {
  BTFBuilder b;
  const uint32_t u64_id = b.AddInt("u64", 8);
  const uint32_t int_id = b.AddInt("int", 4);

  const std::vector<TestBTFMember> members = {
      {b.AddString("real_start_time"), u64_id, 1600U * 8U},
      {b.AddString("group_leader"), u64_id, 1760U * 8U},
      {b.AddString("exit_code"), int_id, 1920U * 8U},
  };
  b.AddStructOrUnion(kBTFKindStruct, "task_struct", 4096, members);

  ASSERT_OK_AND_ASSIGN(TaskStructOffsets offsets, ResolveTaskStructOffsetsFromBTFBytes(b.Build()));
  EXPECT_EQ(offsets.real_start_time_offset, 1600U);
  EXPECT_EQ(offsets.group_leader_offset, 1760U);
  EXPECT_EQ(offsets.exit_code_offset, 1920U);
}

TEST(TaskStructBTFTest, AnonymousNestedStructGroup) {
  BTFBuilder b;
  const uint32_t u64_id = b.AddInt("u64", 8);
  const uint32_t int_id = b.AddInt("int", 4);

  // Inner anonymous struct inside union (mimics Linux struct_group()).
  const uint32_t inner_struct_id =
      b.AddStructOrUnion(kBTFKindStruct, "", 64,
                         {
                             {b.AddString("exit_code"), int_id, 8U * 8U},
                             {b.AddString("group_leader"), u64_id, 16U * 8U},
                         });
  const uint32_t anon_union_id = b.AddStructOrUnion(kBTFKindUnion, "", 64,
                                                    {
                                                        {0, inner_struct_id, 0},
                                                    });

  // Outer task_struct using kflag=true with bitfield_size=0.
  b.AddStructOrUnion(kBTFKindStruct, "task_struct", 8192,
                     {
                         {b.AddString("start_boottime"), u64_id, 5000U * 8U},
                         {0, anon_union_id, 6000U * 8U},
                     },
                     /*kflag=*/true);

  ASSERT_OK_AND_ASSIGN(TaskStructOffsets offsets, ResolveTaskStructOffsetsFromBTFBytes(b.Build()));
  EXPECT_EQ(offsets.real_start_time_offset, 5000U);
  EXPECT_EQ(offsets.exit_code_offset, 6008U);
  EXPECT_EQ(offsets.group_leader_offset, 6016U);
}

TEST(TaskStructBTFTest, CorruptOrIncompleteBTFReturnsError) {
  EXPECT_NOT_OK(ResolveTaskStructOffsetsFromBTFBytes(""));
  EXPECT_NOT_OK(ResolveTaskStructOffsetsFromBTFBytes("not-a-btf-blob-at-all-0123456789"));

  // Valid header with wrong magic.
  BTFBuilder b;
  std::string blob = b.Build();
  blob[0] = 0x00;
  EXPECT_NOT_OK(ResolveTaskStructOffsetsFromBTFBytes(blob));

  // Missing exit_code field in task_struct.
  BTFBuilder missing;
  const uint32_t u64_id = missing.AddInt("u64", 8);
  missing.AddStructOrUnion(kBTFKindStruct, "task_struct", 4096,
                           {
                               {missing.AddString("start_boottime"), u64_id, 100U * 8U},
                               {missing.AddString("group_leader"), u64_id, 200U * 8U},
                           });
  EXPECT_NOT_OK(ResolveTaskStructOffsetsFromBTFBytes(missing.Build()));
}

TEST(BPFTraceTimeAdjustmentTest, BootClockToMonotonic) {
  using px::stirling::bpf_tools::BPFTraceWrapper;
  constexpr int64_t kSuspendDeltaNs = 90504000000000LL;  // 25.14 hours
  constexpr uint64_t kBootTsNs = 100000000000000ULL;

  EXPECT_EQ(BPFTraceWrapper::AdjustBPFTraceTimeToMono(kBootTsNs, /*uses_boot_clock=*/true,
                                                      kSuspendDeltaNs),
            kBootTsNs - static_cast<uint64_t>(kSuspendDeltaNs));

  EXPECT_EQ(BPFTraceWrapper::AdjustBPFTraceTimeToMono(kBootTsNs, /*uses_boot_clock=*/false,
                                                      kSuspendDeltaNs),
            kBootTsNs);

  EXPECT_EQ(BPFTraceWrapper::AdjustBPFTraceTimeToMono(12345ULL, /*uses_boot_clock=*/true,
                                                      kSuspendDeltaNs),
            0ULL);
}

}  // namespace
}  // namespace utils
}  // namespace stirling
}  // namespace px
