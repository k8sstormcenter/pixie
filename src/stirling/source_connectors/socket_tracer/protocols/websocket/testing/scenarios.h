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

#pragma once

#include <string>
#include <vector>

#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"

// Sessions that the suites give to the tracer in many ways. None of their payloads is taken for
// a part of a protocol that messages carry, so that each message is expected as one record.

namespace px {
namespace stirling {
namespace protocols {
namespace websocket {
namespace testing {

struct Scenario {
  std::string name;
  Connection conn;
  // What the two sides wrote: one write for each entry.
  std::vector<Sent> writes;
  // The messages that the writes hold, in the order in which the records of a side are expected.
  std::vector<Sent> messages;
};

// All the scenarios.
const std::vector<Scenario>& Scenarios();

// The scenario with short messages of both sides after its own. A tracer that lost its place in a
// stream has enough frames then to find it again.
Scenario WithMessagesAfter(Scenario scenario);

// A session that is drawn at random: messages of every kind and of many sizes.
Scenario RandomScenario(uint64_t seed);

// The name of a scenario with nothing but letters, digits and underscores, for the name of a
// test.
std::string TestName(const Scenario& scenario);

}  // namespace testing
}  // namespace websocket
}  // namespace protocols
}  // namespace stirling
}  // namespace px
