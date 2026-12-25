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

#include "src/stirling/source_connectors/perf_profiler/perf_profile_connector.h"

#include <chrono>

#include "src/common/testing/testing.h"

namespace px {
namespace stirling {

TEST(PerfProfileConnectorTest, DisabledFlagInitializesTransfersAndStopsCleanly) {
  gflags::FlagSaver flag_saver;
  FLAGS_stirling_enable_perf_profiler = false;

  auto connector = PerfProfileConnector::Create("perf_profiler_disabled_test");
  ASSERT_NE(connector, nullptr);

  DataTable data_table(/*id*/ 0, kStackTraceTable);
  connector->set_data_tables({&data_table});

  ASSERT_OK(connector->Init());
  EXPECT_GT(connector->sampling_freq_mgr().period(), std::chrono::milliseconds{0});
  EXPECT_GT(connector->push_freq_mgr().period(), std::chrono::milliseconds{0});

  SystemWideStandaloneContext ctx;
  EXPECT_NO_THROW(connector->TransferData(&ctx));

  EXPECT_TRUE(data_table.ConsumeRecords().empty());
  EXPECT_OK(connector->Stop());
}

}  // namespace stirling
}  // namespace px
