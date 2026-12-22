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

#include "src/carnot/plan/clickhouse_dsn.h"

#include <string>

#include "src/common/testing/testing.h"

namespace px {
namespace carnot {
namespace plan {

struct ClickHouseDSNTestCase {
  std::string name;
  std::string input;
  bool expect_ok;
  std::string host;
  int port;
  std::string username;
  std::string password;
  std::string database;
  bool has_explicit_database;
};

class ClickHouseDSNTest : public ::testing::TestWithParam<ClickHouseDSNTestCase> {};

TEST_P(ClickHouseDSNTest, Parse) {
  const auto& tc = GetParam();
  auto status_or_dsn = ParseClickHouseDSN(tc.input);
  if (!tc.expect_ok) {
    ASSERT_NOT_OK(status_or_dsn) << "Input: " << tc.input;
    EXPECT_EQ(status_or_dsn.status().code(), statuspb::Code::INVALID_ARGUMENT);
    return;
  }
  ASSERT_OK(status_or_dsn) << "Input: " << tc.input;
  const auto& dsn = status_or_dsn.ValueOrDie();
  EXPECT_EQ(dsn.host, tc.host);
  EXPECT_EQ(dsn.port, tc.port);
  EXPECT_EQ(dsn.username, tc.username);
  EXPECT_EQ(dsn.password, tc.password);
  EXPECT_EQ(dsn.database, tc.database);
  EXPECT_EQ(dsn.has_explicit_database, tc.has_explicit_database);
}

INSTANTIATE_TEST_SUITE_P(ParseCases, ClickHouseDSNTest,
                         ::testing::Values(
                             ClickHouseDSNTestCase{
                                 "FullSchemeWithExplicitDB",
                                 "clickhouse://reader:s3cr3t@ch.internal:9440/forensic_db",
                                 true,
                                 "ch.internal",
                                 9440,
                                 "reader",
                                 "s3cr3t",
                                 "forensic_db",
                                 true,
                             },
                             ClickHouseDSNTestCase{
                                 "PasswordWithAtSign",
                                 "clickhouse://admin:p@ss@word@ch.internal:9000/pixie",
                                 true,
                                 "ch.internal",
                                 9000,
                                 "admin",
                                 "p@ss@word",
                                 "pixie",
                                 true,
                             },
                             ClickHouseDSNTestCase{
                                 "OmittedDatabaseUsesDefault",
                                 "reader:pass@ch.internal:9000",
                                 true,
                                 "ch.internal",
                                 9000,
                                 "reader",
                                 "pass",
                                 "default",
                                 false,
                             },
                             ClickHouseDSNTestCase{
                                 "TrailingSlashKeepsDefaultDatabase",
                                 "ch.internal:9000/",
                                 true,
                                 "ch.internal",
                                 9000,
                                 "default",
                                 "",
                                 "default",
                                 false,
                             },
                             ClickHouseDSNTestCase{
                                 "HostOnlyDefaults",
                                 "ch.internal",
                                 true,
                                 "ch.internal",
                                 9000,
                                 "default",
                                 "",
                                 "default",
                                 false,
                             },
                             ClickHouseDSNTestCase{
                                 "QueryParamStrippedWithDB",
                                 "clickhouse://reader:pass@ch.internal:9440/forensic_db?secure=1",
                                 true,
                                 "ch.internal",
                                 9440,
                                 "reader",
                                 "pass",
                                 "forensic_db",
                                 true,
                             },
                             ClickHouseDSNTestCase{
                                 "QueryParamStrippedWithoutDB",
                                 "clickhouse://reader:pass@ch.internal:9440?secure=1",
                                 true,
                                 "ch.internal",
                                 9440,
                                 "reader",
                                 "pass",
                                 "default",
                                 false,
                             },
                             ClickHouseDSNTestCase{
                                 "UserWithoutPassword",
                                 "readonly@ch.internal:9000/logs",
                                 true,
                                 "ch.internal",
                                 9000,
                                 "readonly",
                                 "",
                                 "logs",
                                 true,
                             },
                             ClickHouseDSNTestCase{
                                 "InvalidPortZero",
                                 "ch.internal:0/db",
                                 false,
                                 "",
                                 0,
                                 "",
                                 "",
                                 "",
                                 false,
                             },
                             ClickHouseDSNTestCase{
                                 "InvalidPortTooHigh",
                                 "ch.internal:70000/db",
                                 false,
                                 "",
                                 0,
                                 "",
                                 "",
                                 "",
                                 false,
                             },
                             ClickHouseDSNTestCase{
                                 "InvalidPortNonNumeric",
                                 "ch.internal:abc/db",
                                 false,
                                 "",
                                 0,
                                 "",
                                 "",
                                 "",
                                 false,
                             },
                             ClickHouseDSNTestCase{
                                 "EmptyHostWithPort",
                                 "@:9000/db",
                                 false,
                                 "",
                                 0,
                                 "",
                                 "",
                                 "",
                                 false,
                             },
                             ClickHouseDSNTestCase{
                                 "EmptyString",
                                 "",
                                 false,
                                 "",
                                 0,
                                 "",
                                 "",
                                 "",
                                 false,
                             }),
                         [](const ::testing::TestParamInfo<ClickHouseDSNTestCase>& info) {
                           return info.param.name;
                         });

TEST(ClickHouseDSNTLSTest, ParsesSchemeAndQueryParams) {
  ASSERT_OK_AND_ASSIGN(auto dsn, ParseClickHouseDSN("clickhouses://user:pass@ch:9440/db"));
  EXPECT_FALSE(dsn.insecure);
  EXPECT_TRUE(dsn.has_explicit_insecure);
  EXPECT_EQ(dsn.host, "ch");
  EXPECT_EQ(dsn.port, 9440);
  EXPECT_EQ(dsn.database, "db");

  ASSERT_OK_AND_ASSIGN(dsn, ParseClickHouseDSN("clickhouse://user:pass@ch:9000/db"));
  EXPECT_FALSE(dsn.insecure);
  EXPECT_FALSE(dsn.has_explicit_insecure);

  ASSERT_OK_AND_ASSIGN(dsn, ParseClickHouseDSN("clickhouse://user:pass@ch:9000/db?insecure=true"));
  EXPECT_TRUE(dsn.insecure);
  EXPECT_TRUE(dsn.has_explicit_insecure);

  ASSERT_OK_AND_ASSIGN(dsn, ParseClickHouseDSN("clickhouse://user:pass@ch:9000/db?secure=false"));
  EXPECT_TRUE(dsn.insecure);
  EXPECT_TRUE(dsn.has_explicit_insecure);

  ASSERT_OK_AND_ASSIGN(dsn, ParseClickHouseDSN("clickhouse://user:pass@ch:9440/db?secure=true"));
  EXPECT_FALSE(dsn.insecure);
  EXPECT_TRUE(dsn.has_explicit_insecure);

  ASSERT_OK_AND_ASSIGN(dsn, ParseClickHouseDSN("clickhouse://user:pass@ch:9440/db?insecure=false"));
  EXPECT_FALSE(dsn.insecure);
  EXPECT_TRUE(dsn.has_explicit_insecure);
}

}  // namespace plan
}  // namespace carnot
}  // namespace px
