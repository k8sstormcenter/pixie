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

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <absl/numeric/int128.h>
#include <absl/strings/escaping.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/strings/substitute.h>

#include "src/common/system/config.h"
#include "src/common/testing/testing.h"
#include "src/shared/upid/upid.h"
#include "src/stirling/core/connector_context.h"
#include "src/stirling/core/data_tables.h"
#include "src/stirling/source_connectors/socket_tracer/conn_tracker.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/parse.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/call_model.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/capture.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/expect.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/rng.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/scenarios.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/spdy_model.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/tracked_connection.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/testing/wire.h"
#include "src/stirling/source_connectors/socket_tracer/protocols/websocket/types.h"
#include "src/stirling/source_connectors/socket_tracer/socket_trace_connector.h"
#include "src/stirling/source_connectors/socket_tracer/testing/socket_trace_connector_friend.h"

// Compares the rows of the table of WebSocket messages with the ones that follow from what the two
// sides of the connections sent. The events of the connections go the whole way: through the
// connector, into the table, and out of it while the connections go on. What a row has to hold is
// worked out here from the descriptions of its columns. Which records there are is worked out by
// the models that the tests of the parsers and of the decoders use.

namespace px {
namespace stirling {

namespace ws = protocols::websocket::testing;

using protocols::websocket::Message;
using protocols::websocket::Opcode;
using protocols::websocket::Record;
using protocols::websocket::RecordKind;
using ws::Chunk;
using ws::Connection;
using ws::Limits;
using ws::Rng;
using ws::Scenario;
using ws::Sent;
using ws::Session;
using ws::Shape;

namespace {

constexpr message_type_t kClient = message_type_t::kRequest;
constexpr message_type_t kServer = message_type_t::kResponse;

constexpr uint64_t kSecondNs = 1000ULL * 1000 * 1000;
// When the first events take place on the clock of the probes. The table does not give out what is
// still to come, so that this has to be earlier than now.
constexpr uint64_t kStartNs = kSecondNs;

constexpr std::string_view kTruncated = "... [TRUNCATED]";
// How much a column shows that has no limit of its own.
constexpr size_t kColumnLimit = 1024;

constexpr uint64_t kStartTimeTicks = 112358;

//-----------------------------------------------------------------------------
// Rows
//-----------------------------------------------------------------------------

// The two ends of a connection, and the process that is traced.
struct Endpoints {
  uint32_t pid = 12345;
  int32_t fd = 3;
  uint64_t tsid = 1;
  endpoint_role_t role = kRoleClient;
  bool encrypted = false;
  std::string remote_addr = "198.51.100.7";
  uint16_t remote_port = 443;
  std::string local_addr = "10.0.0.5";
  uint16_t local_port = 54321;

  conn_id_t conn_id() const {
    conn_id_t conn_id{};
    conn_id.upid.pid = pid;
    conn_id.upid.start_time_ticks = kStartTimeTicks;
    conn_id.fd = fd;
    conn_id.tsid = tsid;
    return conn_id;
  }
};

// A row, whose time is given from the first events on.
struct Row {
  uint64_t time = 0;
  // The earliest time that a row can have that is expected at the time above.
  uint64_t earliest = 0;
  // The other columns.
  std::string columns;
};

struct Columns {
  absl::uint128 upid = 0;
  absl::uint128 conn_id = 0;
  std::string remote_addr;
  int64_t remote_port = 0;
  std::string local_addr;
  int64_t local_port = 0;
  int64_t trace_role = 0;
  bool encrypted = false;
  std::string subprotocol;
  std::string kind;
  int64_t direction = 0;
  int64_t opcode = 0;
  bool compressed = false;
  int64_t fragments = 0;
  std::string payload;
  int64_t payload_size = 0;
  std::string output;
  int64_t output_size = 0;
  std::string req_path;
};

// A few bytes as they are. Of many bytes, how many they are, a hash, and where they begin and end.
std::string Abbreviated(std::string_view bytes) {
  constexpr size_t kFew = 160;
  constexpr size_t kEnd = 40;
  if (bytes.size() <= kFew) {
    return absl::StrCat("\"", absl::CHexEscape(bytes), "\"");
  }
  return absl::StrCat(bytes.size(), " bytes, hash ", std::hash<std::string_view>()(bytes), ", \"",
                      absl::CHexEscape(bytes.substr(0, kEnd)), "\" to \"",
                      absl::CHexEscape(bytes.substr(bytes.size() - kEnd)), "\"");
}

std::string ToString(const Columns& c) {
  const auto number = [](absl::uint128 value) {
    return absl::StrCat(absl::Uint128High64(value), ":", absl::Uint128Low64(value));
  };
  const std::string connection = absl::StrCat(
      "upid=", number(c.upid), " conn_id=", number(c.conn_id), " remote=", c.remote_addr, "|",
      c.remote_port, " local=", c.local_addr, "|", c.local_port, " role=", c.trace_role,
      " encrypted=", static_cast<int>(c.encrypted), " subprotocol=", Abbreviated(c.subprotocol),
      " path=", Abbreviated(c.req_path));
  const std::string message =
      absl::StrCat(c.kind, " direction=", c.direction, " opcode=", c.opcode,
                   " compressed=", static_cast<int>(c.compressed), " fragments=", c.fragments,
                   " payload_size=", c.payload_size, " payload=", Abbreviated(c.payload),
                   " output_size=", c.output_size, " output=", Abbreviated(c.output));
  return absl::StrCat(message, " ", connection);
}

bool IsPrintable(char c) { return c >= 0x20 && c <= 0x7e; }

// What a column shows of data that begins with the given bytes, and that has the given size: as
// many bytes as the limit allows. Text is shown as it was sent. So is other data if it can be
// printed. If it cannot, each byte that cannot is given by its number, and the limit goes for the
// result as well. What is not all of the data ends with a mark.
std::string Shown(std::string_view bytes, size_t size, bool text, size_t limit) {
  std::string shown(bytes.substr(0, limit));
  bool whole = size <= shown.size();
  const bool printable = std::all_of(
      shown.begin(), shown.end(), [](char c) { return IsPrintable(c) || c == '\n' || c == '\t'; });
  if (!text && !printable) {
    std::string escaped;
    for (const char c : shown) {
      if (IsPrintable(c)) {
        escaped.push_back(c);
      } else {
        absl::StrAppendFormat(&escaped, "\\x%02X", static_cast<int>(static_cast<uint8_t>(c)));
      }
    }
    whole = whole && escaped.size() <= limit;
    shown = escaped.substr(0, limit);
  }
  return whole ? shown : absl::StrCat(shown, kTruncated);
}

std::string_view KindName(RecordKind kind) {
  switch (kind) {
    case RecordKind::kFrame:
      return "frame";
    case RecordKind::kExec:
      return "exec";
    case RecordKind::kInput:
      return "input";
    case RecordKind::kExit:
      return "exit";
    case RecordKind::kCall:
      return "call";
    case RecordKind::kStream:
      return "stream";
    case RecordKind::kData:
      return "data";
  }
  return "";
}

// The row of a record. It has the time at which the last bytes arrived that it is about.
Row ExpectedRow(const Record& record, const Endpoints& endpoints) {
  const Message& msg = record.msg;
  const Limits limits = ws::CurrentLimits();
  const size_t limit = limits.reconstruct ? limits.reconstruction_limit : FLAGS_max_body_bytes;
  const bool text = msg.opcode == Opcode::kText;
  // The sizes of an exec session are the ones of all that was sent, of which the records hold what
  // can be read. What stands in the place of a payload that was removed is not a part of it.
  const bool exec = record.kind == RecordKind::kExec || record.kind == RecordKind::kInput ||
                    record.kind == RecordKind::kExit;
  const auto shown = [&](const std::string& data, size_t size) {
    return Shown(data, exec || msg.removed ? data.size() : size, text, limit);
  };

  Columns columns;
  columns.upid = md::UPID(/*asid=*/0, endpoints.pid, kStartTimeTicks).value();
  columns.conn_id = absl::MakeUint128(endpoints.fd, endpoints.tsid);
  columns.remote_addr = endpoints.remote_addr;
  columns.remote_port = endpoints.remote_port;
  columns.local_addr = endpoints.local_addr;
  columns.local_port = endpoints.local_port;
  columns.trace_role = endpoints.role;
  columns.encrypted = endpoints.encrypted;
  columns.subprotocol =
      Shown(record.subprotocol, record.subprotocol.size(), /*text=*/true, kColumnLimit);
  columns.kind = KindName(record.kind);
  columns.direction = msg.type == kClient ? 1 : 2;
  columns.opcode = static_cast<int64_t>(msg.opcode);
  columns.compressed = msg.compressed;
  columns.fragments = msg.fragments;
  columns.payload = shown(msg.payload, msg.payload_size);
  columns.payload_size = msg.payload_size;
  columns.output = shown(record.output, record.output_size);
  columns.output_size = record.output_size;
  columns.req_path = Shown(record.req_path, record.req_path.size(), /*text=*/true, kColumnLimit);

  Row row;
  row.time = msg.end_timestamp_ns;
  row.earliest = row.time;
  row.columns = ToString(columns);
  return row;
}

// The rows that the table gave out at one time.
std::vector<Row> ReadRows(const types::ColumnWrapperRecordBatch& records) {
  const auto column = [&](std::string_view name) -> const types::SharedColumnWrapper& {
    return records[kWebSocketTable.ColIndex(name)];
  };
  const auto text = [&](std::string_view name, size_t row) {
    return std::string(column(name)->Get<types::StringValue>(row));
  };
  const auto number = [&](std::string_view name, size_t row) {
    return column(name)->Get<types::Int64Value>(row).val;
  };
  const uint64_t start = system::Config::GetInstance().ConvertToRealTime(kStartNs);

  std::vector<Row> rows;
  for (size_t i = 0; i < records[0]->Size(); ++i) {
    Columns columns;
    columns.upid = column("upid")->Get<types::UInt128Value>(i).val;
    columns.conn_id = column("conn_id")->Get<types::UInt128Value>(i).val;
    columns.remote_addr = text("remote_addr", i);
    columns.remote_port = number("remote_port", i);
    columns.local_addr = text("local_addr", i);
    columns.local_port = number("local_port", i);
    columns.trace_role = number("trace_role", i);
    columns.encrypted = column("encrypted")->Get<types::BoolValue>(i).val;
    columns.subprotocol = text("subprotocol", i);
    columns.kind = text("kind", i);
    columns.direction = number("direction", i);
    columns.opcode = number("opcode", i);
    columns.compressed = column("compressed")->Get<types::BoolValue>(i).val;
    columns.fragments = number("fragments", i);
    columns.payload = text("payload", i);
    columns.payload_size = number("payload_size", i);
    columns.output = text("output", i);
    columns.output_size = number("output_size", i);
    columns.req_path = text("req_path", i);

    Row row;
    row.time = column("time_")->Get<types::Time64NSValue>(i).val - start;
    row.columns = ToString(columns);
    rows.push_back(std::move(row));
  }
  return rows;
}

// The rows that are expected and that the table did not give out yet.
class MissingRows {
 public:
  explicit MissingRows(const std::vector<Row>& expected) {
    for (const Row& row : expected) {
      times_[row.columns].emplace(row.time, row.earliest);
    }
  }

  // Takes away a row that has the time of the given one, or a later one if it can be as early.
  bool Take(const Row& row) { return Take(row, times_[row.columns].lower_bound(row.time)); }

  // Takes away a row that is expected no later than the given one.
  bool TakeOlder(const Row& row) { return Take(row, times_[row.columns].begin()); }

  // Says when the rows are expected that differ from the given one only in their time.
  std::string TimesOf(const Row& row) const {
    std::string times;
    const auto same = times_.find(row.columns);
    if (same != times_.end()) {
      for (const auto& [time, earliest] : same->second) {
        absl::StrAppend(&times, " ", earliest, "-", time);
      }
    }
    return times.empty() ? " never" : times;
  }

  // Says which rows are left.
  std::string ToString() const {
    std::string rows;
    for (const auto& [columns, times] : times_) {
      if (!times.empty()) {
        absl::StrAppend(&rows, "\n  ", times.size(), ", the first one of ", times.begin()->first,
                        ": ", columns);
      }
    }
    return rows;
  }

 private:
  // The times and the earliest times of rows, in the order of the times.
  using Times = std::multimap<uint64_t, uint64_t>;

  bool Take(const Row& row, Times::iterator first) {
    Times& times = times_[row.columns];
    const auto found = std::find_if(
        first, times.end(), [&](const auto& expected) { return expected.second <= row.time; });
    if (found == times.end()) {
      return false;
    }
    times.erase(found);
    return true;
  }

  std::map<std::string, Times> times_;
};

// Whether the rows that the table gave out, some at a time, are the expected ones:
//
// - The rows are in the order of their times, over all that the table gave out.
// - Every row that is expected is there once, and no other one is.
// - A row has the time that is expected. Only if the table already gave out a later row when the
//   row came, it has the time of that one.
::testing::AssertionResult SameRows(const std::vector<std::vector<Row>>& batches,
                                    const std::vector<Row>& expected) {
  const auto not_expected = [](const Row& row, const MissingRows& missing) {
    return ::testing::AssertionFailure() << "a row of " << row.time << " that is expected at"
                                         << missing.TimesOf(row) << ":\n  " << row.columns;
  };

  MissingRows missing(expected);
  uint64_t last = 0;
  std::vector<Row> late;
  for (const std::vector<Row>& batch : batches) {
    const uint64_t given_out = last;
    for (const Row& row : batch) {
      if (row.time < last) {
        return ::testing::AssertionFailure()
               << "a row of " << row.time << " after one of " << last << ":\n  " << row.columns;
      }
      last = row.time;
      if (row.time == given_out) {
        late.push_back(row);
      } else if (!missing.Take(row)) {
        return not_expected(row, missing);
      }
    }
  }
  // The times of these rows only grow: the first one goes with the earliest that is expected.
  for (const Row& row : late) {
    if (!missing.TakeOlder(row)) {
      return not_expected(row, missing);
    }
  }

  const std::string left = missing.ToString();
  if (!left.empty()) {
    return ::testing::AssertionFailure() << "rows are missing:" << left;
  }
  return ::testing::AssertionSuccess();
}

//-----------------------------------------------------------------------------
// The tracer
//-----------------------------------------------------------------------------

sockaddr_t SocketAddress(const std::string& addr, uint16_t port) {
  sockaddr_t address;
  std::memset(&address, 0, sizeof(address));
  if (inet_pton(AF_INET, addr.c_str(), &address.in4.sin_addr) == 1) {
    address.in4.sin_family = AF_INET;
    address.in4.sin_port = htons(port);
  } else {
    CHECK_EQ(inet_pton(AF_INET6, addr.c_str(), &address.in6.sin6_addr), 1) << addr;
    address.in6.sin6_family = AF_INET6;
    address.in6.sin6_port = htons(port);
  }
  return address;
}

// The connector with its tables.
class Tracer : public NotCopyMoveable {
 public:
  explicit Tracer(const absl::flat_hash_set<md::UPID>& upids)
      : context_(upids), connector_(SocketTraceConnectorFriend::Create("websocket_tracer")) {
    connector_->set_data_tables(tables_.tables());
    source_ = dynamic_cast<SocketTraceConnectorFriend*>(connector_.get());
    CHECK(source_ != nullptr);
    source_->test_only_set_now_fn([this] {
      return std::chrono::steady_clock::time_point(std::chrono::nanoseconds(now_ns_));
    });
    // The clients are not traced before it is known which addresses belong to the cluster.
    PX_CHECK_OK(context_.SetClusterCIDR("1.2.3.4/32"));
  }

  void Open(const Endpoints& endpoints) {
    socket_control_event_t event{};
    event.type = kConnOpen;
    event.timestamp_ns = kStartNs;
    event.conn_id = endpoints.conn_id();
    event.open.raddr = SocketAddress(endpoints.remote_addr, endpoints.remote_port);
    event.open.laddr = SocketAddress(endpoints.local_addr, endpoints.local_port);
    event.open.role = endpoints.role;
    source_->AcceptControlEvent(event);
  }

  void Add(const Endpoints& endpoints, const Chunk& chunk) {
    std::unique_ptr<SocketDataEvent> event =
        ws::DataEvent(chunk, endpoints.conn_id(), endpoints.role, kStartNs + chunk.timestamp_ns);
    event->attr.ssl = endpoints.encrypted;
    event->attr.ssl_source = endpoints.encrypted ? kLibSSL_3_Source : kSSLNone;
    source_->AcceptDataEvent(std::move(event));
  }

  void Close(const Endpoints& endpoints, uint64_t timestamp_ns) {
    socket_control_event_t event{};
    event.type = kConnClose;
    event.timestamp_ns = kStartNs + timestamp_ns;
    event.conn_id = endpoints.conn_id();
    source_->AcceptControlEvent(event);
  }

  void Iterate() {
    now_ns_ += 1000 * 1000;
    connector_->TransferData(&context_);
  }

  // The rows that the table gives out now.
  std::vector<Row> Take() {
    std::vector<Row> rows;
    for (const TaggedRecordBatch& batch :
         tables_[SocketTraceConnector::kWebSocketTableNum]->ConsumeRecords()) {
      for (Row& row : ReadRows(batch.records)) {
        rows.push_back(std::move(row));
      }
    }
    return rows;
  }

 private:
  uint64_t now_ns_ = kStartNs;
  StandaloneContext context_;
  DataTables tables_{SocketTraceConnector::kTables};
  std::unique_ptr<SourceConnector> connector_;
  SocketTraceConnectorFriend* source_ = nullptr;
};

// A connection: the events of its bytes, and the records that follow from them.
struct Traced {
  Endpoints endpoints;
  std::vector<Chunk> chunks;
  std::vector<Record> records;
  // The earliest times that the rows of the records can have, if these are not the ones at which
  // the records end.
  std::vector<uint64_t> earliest;
};

std::vector<Row> ExpectedRows(const Traced& traced) {
  std::vector<Row> rows;
  for (const Record& record : traced.records) {
    rows.push_back(ExpectedRow(record, traced.endpoints));
    if (!traced.earliest.empty()) {
      rows.back().earliest = traced.earliest[rows.size() - 1];
    }
  }
  return rows;
}

// How often the tracer iterates, and how often the table is asked for its rows: once in so many
// events, and once in so many iterations.
struct Pace {
  uint64_t events = 1;
  uint64_t iterations = 1;
};

// Never before the connections are closed.
constexpr uint64_t kNever = 1ULL << 40;

constexpr Pace kPaces[] = {{1, 1}, {1, 4}, {5, 1}, {kNever, 1}};

// Whether the rows of the connections are the expected ones. The events of a connection arrive in
// their order. The ones of several connections are mixed, whatever their times are.
::testing::AssertionResult Follows(const std::vector<Traced>& connections, const Pace& pace,
                                   Rng* rng) {
  absl::flat_hash_set<md::UPID> upids;
  std::vector<Row> expected;
  size_t events = 0;
  for (const Traced& traced : connections) {
    upids.insert(md::UPID(/*asid=*/0, traced.endpoints.pid, kStartTimeTicks));
    for (Row& row : ExpectedRows(traced)) {
      expected.push_back(std::move(row));
    }
    events += traced.chunks.size();
  }

  Tracer tracer(upids);
  for (const Traced& traced : connections) {
    tracer.Open(traced.endpoints);
  }
  std::vector<std::vector<Row>> batches;
  std::vector<size_t> next(connections.size(), 0);
  for (; events > 0; --events) {
    size_t which = rng->Below(connections.size());
    while (next[which] == connections[which].chunks.size()) {
      which = (which + 1) % connections.size();
    }
    const Traced& traced = connections[which];
    const Chunk& chunk = traced.chunks[next[which]];
    ++next[which];
    tracer.Add(traced.endpoints, chunk);
    if (next[which] == traced.chunks.size()) {
      tracer.Close(traced.endpoints, chunk.timestamp_ns + 1);
    }
    if (rng->OneIn(pace.events)) {
      tracer.Iterate();
      if (rng->OneIn(pace.iterations)) {
        batches.push_back(tracer.Take());
      }
    }
  }
  for (int64_t i = 0; i < ConnTracker::kDeathCountdownIters; ++i) {
    tracer.Iterate();
    if (rng->OneIn(2)) {
      batches.push_back(tracer.Take());
    }
  }
  batches.push_back(tracer.Take());
  return SameRows(batches, expected);
}

::testing::AssertionResult Follows(const Traced& traced, const Pace& pace, Rng* rng) {
  return Follows(std::vector<Traced>{traced}, pace, rng);
}

std::string ToString(const Pace& pace) {
  return absl::Substitute("an iteration after one event in $0, rows after one iteration in $1",
                          pace.events, pace.iterations);
}

class WebSocketTableTest : public ::testing::Test {
 protected:
  void SetUp() override {
    FLAGS_stirling_check_proc_for_conn_close = false;
    FLAGS_stirling_conn_stats_sampling_ratio = 1;
  }

  // Sets the limits, and says what they are.
  static std::string SetLimits(bool reconstruct, uint64_t max_body, uint32_t payload_limit,
                               uint32_t reconstruction_limit) {
    FLAGS_stirling_websocket_reconstruct_messages = reconstruct;
    FLAGS_max_body_bytes = max_body;
    FLAGS_websocket_payload_limit_bytes = payload_limit;
    FLAGS_websocket_reconstruction_limit_bytes = reconstruction_limit;
    return absl::Substitute("reconstruct $0, limits $1, $2 and $3", reconstruct, max_body,
                            payload_limit, reconstruction_limit);
  }

  static std::string SetRandomLimits(bool reconstruct, Rng* rng) {
    if (rng->OneIn(3)) {
      return SetLimits(reconstruct, 512, 1024, 256 * 1024);
    }
    const uint64_t max_body = rng->Below(1500);
    const uint32_t payload_limit = rng->Between(1, 1500);
    const uint32_t reconstruction_limit = rng->Between(1, 3000);
    return SetLimits(reconstruct, max_body, payload_limit, reconstruction_limit);
  }

 private:
  gflags::FlagSaver flag_saver_;
};

Traced FromScenario(const Scenario& scenario, endpoint_role_t role) {
  Traced traced;
  traced.endpoints.role = role;
  traced.chunks = ws::WithHandshake(scenario.conn, ws::WholeWrites(scenario.writes));
  traced.records = ws::FrameRecords(scenario.messages, scenario.conn, ws::CurrentLimits());
  return traced;
}

Scenario ToScenario(const Session& session) {
  Scenario scenario;
  scenario.conn = session.conn();
  scenario.writes = session.sent();
  scenario.messages = session.sent();
  return scenario;
}

//-----------------------------------------------------------------------------
// Messages
//-----------------------------------------------------------------------------

constexpr size_t kScenarios = 17;

class WebSocketTableScenarioTest
    : public WebSocketTableTest,
      public ::testing::WithParamInterface<std::tuple<size_t, bool, endpoint_role_t>> {};

TEST_P(WebSocketTableScenarioTest, ARowForEachMessage) {
  const auto& [index, reconstruct, role] = GetParam();
  const struct {
    uint64_t max_body;
    uint32_t payload_limit;
    uint32_t reconstruction_limit;
  } kLimits[] = {
      // The ones that the flags have, and ones of which one or the other cuts more.
      {512, 1024, 256 * 1024}, {0, 1, 1}, {1, 1, 1}, {7, 100, 5}, {100, 7, 1000}, {4096, 1024, 64},
  };
  Rng rng(index);
  for (const auto& l : kLimits) {
    const std::string limits =
        SetLimits(reconstruct, l.max_body, l.payload_limit, l.reconstruction_limit);
    const Traced traced = FromScenario(ws::Scenarios()[index], role);
    for (const Pace& pace : kPaces) {
      ASSERT_TRUE(Follows(traced, pace, &rng)) << limits << ", " << ToString(pace);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Scenarios, WebSocketTableScenarioTest,
                         ::testing::Combine(::testing::Range<size_t>(0, kScenarios),
                                            ::testing::Bool(),
                                            ::testing::Values(kRoleClient, kRoleServer)));

TEST(WebSocketTableScenariosTest, AllScenariosAreRun) {
  EXPECT_EQ(ws::Scenarios().size(), kScenarios);
}

class WebSocketTableRandomTest : public WebSocketTableTest,
                                 public ::testing::WithParamInterface<std::tuple<uint64_t, bool>> {
 protected:
  static constexpr uint64_t kSessions = 600;

  // The seeds of a test, which are not the ones of its other instances.
  static uint64_t Seed(uint64_t i) { return 700000 + std::get<0>(GetParam()) * kSessions + i; }
  static bool reconstruct() { return std::get<1>(GetParam()); }

  static Pace RandomPace(Rng* rng) {
    Pace pace;
    pace.events = rng->OneIn(4) ? kNever : rng->Between(1, 6);
    pace.iterations = rng->Between(1, 6);
    return pace;
  }

  // The ends of the connection with the given number, which no other one of a test has.
  static Endpoints RandomEndpoints(size_t number, Rng* rng) {
    Endpoints endpoints;
    endpoints.pid = 12345 + rng->Below(3);
    endpoints.fd = 3 + number;
    endpoints.tsid = rng->Next();
    endpoints.role = rng->OneIn(2) ? kRoleClient : kRoleServer;
    endpoints.encrypted = rng->OneIn(2);
    endpoints.remote_addr = rng->OneIn(2) ? "203.0.113.9" : "2001:db8::9";
    endpoints.remote_port = rng->Below(65536);
    endpoints.local_port = rng->Below(65536);
    return endpoints;
  }
};

TEST_P(WebSocketTableRandomTest, SeveralConnectionsAtOnce) {
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i);
    Rng rng(seed);
    const std::string limits = SetRandomLimits(reconstruct(), &rng);
    std::vector<Traced> connections;
    const size_t count = rng.Between(1, 4);
    for (size_t number = 0; number < count; ++number) {
      const uint64_t session = rng.Next();
      Traced traced = FromScenario(ws::RandomScenario(session), kRoleClient);
      traced.endpoints = RandomEndpoints(number, &rng);
      connections.push_back(std::move(traced));
    }
    const Pace pace = RandomPace(&rng);
    ASSERT_TRUE(Follows(connections, pace, &rng))
        << "seed " << seed << ", " << count << " connections, " << limits << ", " << ToString(pace);
  }
}

// When the byte at a position of a side arrived.
uint64_t ArrivalOf(const std::vector<Chunk>& chunks, message_type_t type, size_t pos) {
  const auto chunk = std::find_if(chunks.begin(), chunks.end(), [&](const Chunk& c) {
    return c.type == type && c.pos <= pos && pos < c.pos + c.bytes.size();
  });
  CHECK(chunk != chunks.end());
  return chunk->timestamp_ns;
}

// Where the last byte is of a message that the tracer keeps, from the beginning of the message on.
// It keeps the first bytes of each frame, or all of them if it inflates the message.
size_t LastKept(const Sent& sent, const Limits& limits) {
  const ws::FrameSpan& last = sent.frame_spans.back();
  if (sent.compressed && limits.reconstruct) {
    return last.end - 1;
  }
  return std::min(last.payload + limits.kept(), last.end) - 1;
}

// A message that arrives in many events has the time of the last one. The tracer does not wait for
// what it does not keep: a message can have the time at which all arrived that is kept of it.
TEST_P(WebSocketTableRandomTest, MessagesThatArriveOverTime) {
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i);
    Rng rng(seed);
    const std::string limits = SetRandomLimits(reconstruct(), &rng);
    const Scenario scenario = ws::RandomScenario(seed);
    const size_t max_size = rng.OneIn(6) ? rng.Between(1, 4) : rng.Between(5, 3000);
    std::vector<Chunk> chunks = ws::CutAtRandom(ws::WholeWrites(scenario.writes), max_size, &rng);
    constexpr uint64_t kStepNs = 10;
    uint64_t time = 0;
    for (Chunk& chunk : chunks) {
      chunk.timestamp_ns = time += kStepNs;
    }

    Traced traced;
    size_t client_pos = 0;
    size_t server_pos = 0;
    for (const Sent& sent : scenario.messages) {
      size_t* pos = sent.type == kClient ? &client_pos : &server_pos;
      traced.earliest.push_back(
          ArrivalOf(chunks, sent.type, *pos + LastKept(sent, ws::CurrentLimits())));
      *pos += sent.wire.size();
      Record record = ws::FrameRecord(sent, scenario.conn, ws::CurrentLimits());
      record.msg.end_timestamp_ns = ArrivalOf(chunks, sent.type, *pos - 1);
      traced.records.push_back(std::move(record));
    }
    traced.chunks = ws::WithHandshake(scenario.conn, chunks);
    const Pace pace = RandomPace(&rng);
    ASSERT_TRUE(Follows(traced, pace, &rng)) << "seed " << seed << ", events of up to " << max_size
                                             << " bytes, " << limits << ", " << ToString(pace);
  }
}

// The rows of a connection that lost bytes are the ones of the records that the tracker makes of
// it, which the tests of the tracker look at.
TEST_P(WebSocketTableRandomTest, ConnectionsThatLostBytes) {
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i);
    Rng rng(seed);
    const std::string limits = SetRandomLimits(reconstruct(), &rng);
    const Scenario scenario = ws::RandomScenario(seed);
    std::vector<Chunk> chunks = ws::WholeWrites(scenario.writes);
    const uint64_t losses = rng.Between(1, 3);
    for (uint64_t loss = 0; loss < losses; ++loss) {
      const message_type_t type = rng.OneIn(2) ? kClient : kServer;
      const size_t size = ws::StreamSize(chunks, type);
      if (size == 0) {
        continue;
      }
      const size_t begin = rng.Below(size);
      const size_t end = std::min<size_t>(size, begin + rng.Between(1, 400));
      chunks =
          rng.OneIn(2) ? ws::Drop(chunks, type, begin, end) : ws::Blank(chunks, type, begin, end);
    }

    Traced traced;
    traced.chunks = ws::WithHandshake(scenario.conn, chunks);
    ws::TrackedConnection connection(traced.endpoints.role);
    for (const Chunk& chunk : traced.chunks) {
      connection.Add(chunk);
    }
    traced.records = connection.Close();
    ASSERT_TRUE(Follows(traced, Pace{kNever, 1}, &rng)) << "seed " << seed << ", " << limits;
  }
}

//-----------------------------------------------------------------------------
// Payloads
//-----------------------------------------------------------------------------

class WebSocketTablePayloadTest : public WebSocketTableTest,
                                  public ::testing::WithParamInterface<bool> {
 protected:
  static bool reconstruct() { return GetParam(); }

  static void ExpectRows(const Session& session, const std::string& what) {
    Rng rng(1);
    ASSERT_TRUE(Follows(FromScenario(ToScenario(session), kRoleClient), Pace{3, 2}, &rng)) << what;
  }
};

// Payloads that are shorter than a limit, as long as it, and longer, with a byte that cannot be
// printed at the beginning, before the limit, at it, or nowhere.
TEST_P(WebSocketTablePayloadTest, SizesAroundTheLimits) {
  Connection conn;
  conn.extensions = "permessage-deflate";
  for (const uint32_t limit : {1, 2, 5, 64, 512, 1024, 1500}) {
    // What the parser keeps can be less than what the table shows, as much, or more.
    for (const uint32_t payload_limit : {std::max<uint32_t>(limit / 2, 1), limit, 2 * limit}) {
      const std::string limits = SetLimits(reconstruct(), limit, payload_limit, limit);
      std::set<size_t> sizes = {0, 1, limit / 4, limit / 4 + 1};
      for (const size_t around : {size_t{limit}, size_t{payload_limit}}) {
        sizes.insert({around - 1, around, around + 1, 4 * around});
      }
      Session session(conn);
      for (const size_t size : sizes) {
        std::string letters;
        for (size_t i = 0; i < size; ++i) {
          letters.push_back(static_cast<char>('a' + i % 26));
        }
        std::set<std::string> payloads = {letters, std::string(size, '\xff'),
                                          std::string(size, '\n')};
        for (const size_t pos : {size_t{0}, size_t{limit} - 1, size_t{limit}}) {
          if (pos < size) {
            std::string payload = letters;
            payload[pos] = '\x01';
            payloads.insert(payload);
          }
        }
        for (const std::string& payload : payloads) {
          for (const uint8_t opcode : {ws::kOpText, ws::kOpBinary}) {
            for (const bool compressed : {false, true}) {
              session.Request(opcode, payload, Shape{compressed, {}});
              session.Response(opcode, payload, Shape{compressed, {size / 2}});
            }
          }
        }
      }
      ASSERT_NO_FATAL_FAILURE(ExpectRows(session, limits));
    }
  }
}

TEST_P(WebSocketTablePayloadTest, EveryByte) {
  SetLimits(reconstruct(), 512, 1024, 256 * 1024);
  Session session{Connection()};
  std::string all;
  for (int value = 0; value < 256; ++value) {
    const char byte = static_cast<char>(value);
    all.push_back(byte);
    for (const uint8_t opcode : {ws::kOpText, ws::kOpBinary}) {
      session.Response(opcode, std::string(1, byte));
      session.Request(opcode, absl::StrCat("a\n", std::string(1, byte), "\t~"));
    }
  }
  for (const uint8_t opcode : {ws::kOpText, ws::kOpBinary}) {
    session.Request(opcode, all);
    session.Response(opcode, all + all + all);
  }
  ASSERT_NO_FATAL_FAILURE(ExpectRows(session, "every byte"));
}

// The bytes of a control frame are shown like the ones of a binary message.
TEST_P(WebSocketTablePayloadTest, ControlFrames) {
  constexpr size_t kMaxSize = 125;
  for (const uint32_t limit : {1, 60, 124, 125, 512}) {
    const std::string limits = SetLimits(reconstruct(), limit, limit, limit);
    Session session{Connection()};
    for (const uint8_t opcode : {ws::kOpPing, ws::kOpPong, ws::kOpClose}) {
      for (const size_t size : {size_t{0}, size_t{2}, size_t{59}, kMaxSize - 1, kMaxSize}) {
        session.Request(opcode, std::string(size, 'p'));
        session.Response(opcode, std::string(size, '\x03'));
      }
    }
    ASSERT_NO_FATAL_FAILURE(ExpectRows(session, limits));
  }
}

INSTANTIATE_TEST_SUITE_P(Reconstruct, WebSocketTablePayloadTest, ::testing::Bool());

//-----------------------------------------------------------------------------
// Connections
//-----------------------------------------------------------------------------

Traced Greeting(const Connection& conn = {}) {
  Session session(conn);
  session.Request(ws::kOpText, "a request");
  session.Response(ws::kOpText, "a response");
  return FromScenario(ToScenario(session), kRoleClient);
}

TEST_F(WebSocketTableTest, BothEndsOfAnyConnection) {
  Rng rng(1);
  for (const endpoint_role_t role : {kRoleClient, kRoleServer}) {
    for (const bool encrypted : {false, true}) {
      for (const std::string_view addr : {"198.51.100.7", "0.0.0.1", "2001:db8::1:7", "fe80::1"}) {
        for (const uint16_t port : {0, 1, 443, 65535}) {
          Traced traced = Greeting();
          traced.endpoints.role = role;
          traced.endpoints.encrypted = encrypted;
          traced.endpoints.remote_addr = std::string(addr);
          traced.endpoints.remote_port = port;
          traced.endpoints.local_addr = std::string(addr);
          traced.endpoints.local_port = 65535 - port;
          traced.endpoints.pid = 1 + port;
          traced.endpoints.fd = 2 * port;
          traced.endpoints.tsid = ~uint64_t{port};
          ASSERT_TRUE(Follows(traced, Pace{1, 1}, &rng))
              << "role " << role << ", encrypted " << encrypted << ", " << addr << " " << port;
        }
      }
    }
  }
}

// A descriptor is used again after its connection was closed.
TEST_F(WebSocketTableTest, ConnectionsWithTheSameDescriptor) {
  const absl::flat_hash_set<md::UPID> upids = {
      md::UPID(/*asid=*/0, Endpoints().pid, kStartTimeTicks)};
  Tracer tracer(upids);
  std::vector<std::vector<Row>> batches;
  std::vector<Row> expected;
  constexpr uint64_t kConnections = 5;
  constexpr uint64_t kLaterNs = 1000 * 1000;
  for (uint64_t number = 0; number < kConnections; ++number) {
    Connection conn;
    conn.path = absl::StrCat("/", number);
    Traced traced = Greeting(conn);
    traced.endpoints.tsid = 100 + number;
    for (Record& record : traced.records) {
      record.msg.end_timestamp_ns += number * kLaterNs;
    }
    for (Row& row : ExpectedRows(traced)) {
      expected.push_back(std::move(row));
    }
    tracer.Open(traced.endpoints);
    for (Chunk& chunk : traced.chunks) {
      chunk.timestamp_ns += number * kLaterNs;
      tracer.Add(traced.endpoints, chunk);
      tracer.Iterate();
    }
    tracer.Close(traced.endpoints, traced.chunks.back().timestamp_ns + 1);
    batches.push_back(tracer.Take());
  }
  for (int64_t i = 0; i < ConnTracker::kDeathCountdownIters; ++i) {
    tracer.Iterate();
  }
  batches.push_back(tracer.Take());
  EXPECT_TRUE(SameRows(batches, expected));
}

TEST_F(WebSocketTableTest, LongPathsAndSubprotocols) {
  Rng rng(1);
  for (const size_t size :
       {size_t{1}, kColumnLimit - 1, kColumnLimit, kColumnLimit + 1, 4 * kColumnLimit}) {
    Connection conn;
    conn.path = absl::StrCat("/", std::string(size - 1, 'p'));
    conn.subprotocol = std::string(size, 's');
    EXPECT_TRUE(Follows(Greeting(conn), Pace{1, 1}, &rng)) << size;
  }
}

//-----------------------------------------------------------------------------
// Calls
//-----------------------------------------------------------------------------

// Messages of which many are requests and their responses, some of which come late or never.
std::vector<ws::CallMessage> RandomCalls(const Connection& conn, uint64_t seed) {
  constexpr uint64_t kStepNs = 1000;
  Rng rng(seed);
  Session session(conn, seed);
  std::vector<ws::CallMessage> messages;
  // The requests without a response: the side that asked, and the id.
  std::vector<std::pair<message_type_t, uint64_t>> asked;
  uint64_t time = 0;
  uint64_t next_id = 1;

  const uint64_t steps = rng.Between(10, 40);
  for (uint64_t step = 0; step < steps; ++step) {
    message_type_t side = rng.OneIn(2) ? kClient : kServer;
    uint8_t opcode = rng.OneIn(4) ? ws::kOpBinary : ws::kOpText;
    // A letter that takes more than one byte is text all the same.
    std::string filler = rng.OneIn(4) ? "\xc3\xa4" : "";
    filler.append(rng.Below(700), 'x');
    std::string payload;
    const uint64_t what = rng.Below(10);
    if (what < 4) {
      // Once in a while an id that is still waited for.
      const uint64_t id = !asked.empty() && rng.OneIn(6) ? rng.Pick(asked).second : next_id++;
      payload = absl::Substitute(R"({"id":$0,"method":"m$1","params":"$2"})", id, step, filler);
      asked.emplace_back(side, id);
    } else if (what < 8 && !asked.empty()) {
      const size_t which = rng.Below(asked.size());
      side = asked[which].first == kClient ? kServer : kClient;
      payload =
          absl::Substitute(R"({"id":$0,"result":[$1,"$2"]})", asked[which].second, step, filler);
      asked.erase(asked.begin() + which);
    } else if (what < 9) {
      payload = absl::Substitute(R"({"event":"e$0","of":"$1"})", step, filler);
    } else {
      opcode = rng.OneIn(2) ? ws::kOpPing : ws::kOpPong;
      payload = absl::StrCat(step);
    }

    session.Send(side, opcode, payload);
    ws::CallMessage message;
    message.sent = session.sent().back();
    // Now and then a request waits for too long.
    time += rng.OneIn(12) ? 16 * kSecondNs : kStepNs;
    message.sent.timestamp_ns = time;
    messages.push_back(std::move(message));
  }
  return messages;
}

Traced FromCalls(const std::vector<ws::CallMessage>& messages, const Connection& conn) {
  std::vector<Sent> sent;
  for (const ws::CallMessage& message : messages) {
    sent.push_back(message.sent);
  }
  Traced traced;
  traced.chunks = ws::WithHandshake(conn, ws::WholeWrites(sent));
  traced.records = FLAGS_stirling_websocket_reconstruct_messages
                       ? ws::CallRecords(messages, conn, ws::CurrentLimits())
                       : ws::FrameRecords(sent, conn, ws::CurrentLimits());
  return traced;
}

TEST_P(WebSocketTableRandomTest, RequestsAndTheirResponses) {
  Connection conn;
  conn.path = "/calls";
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i);
    Rng rng(seed);
    const std::string limits = SetRandomLimits(reconstruct(), &rng);
    std::vector<Traced> connections;
    const size_t count = rng.Between(1, 3);
    for (size_t number = 0; number < count; ++number) {
      Traced traced = FromCalls(RandomCalls(conn, rng.Next()), conn);
      traced.endpoints = RandomEndpoints(number, &rng);
      connections.push_back(std::move(traced));
    }
    const Pace pace = RandomPace(&rng);
    ASSERT_TRUE(Follows(connections, pace, &rng))
        << "seed " << seed << ", " << count << " connections, " << limits << ", " << ToString(pace);
  }
}

// The table gives out the rows of other connections while a request waits for its response, and
// drops what is older than these.
class WebSocketTableLateRowTest : public WebSocketTableTest {
 protected:
  void SetUp() override {
    WebSocketTableTest::SetUp();
    SetLimits(/*reconstruct=*/true, 512, 1024, 256 * 1024);

    // The request, a message of the other connection, and the response, in this order.
    ws::CallMessage request;
    ws::CallMessage response;
    Session session{Connection()};
    session.Request(ws::kOpText, R"({"id":1,"method":"slow"})");
    request.sent = session.sent().back();
    request.sent.timestamp_ns = 1000;
    session.Response(ws::kOpText, R"({"id":1,"result":"late"})");
    response.sent = session.sent().back();
    response.sent.timestamp_ns = 9000;
    calls_ = FromCalls({request, response}, session.conn());
    calls_.endpoints.fd = 3;

    Session other{Connection()};
    other.Response(ws::kOpText, "a message");
    other_ = FromScenario(ToScenario(other), kRoleClient);
    other_.endpoints.fd = 4;
    other_.chunks.back().timestamp_ns = kOtherNs;
    other_.records.back().msg.end_timestamp_ns = kOtherNs;
  }

  // The first events of the connections, up to the message of the other one.
  void Begin(Tracer* tracer) {
    tracer->Open(calls_.endpoints);
    tracer->Open(other_.endpoints);
    for (size_t i = 0; i + 1 < calls_.chunks.size(); ++i) {
      tracer->Add(calls_.endpoints, calls_.chunks[i]);
    }
    for (const Chunk& chunk : other_.chunks) {
      tracer->Add(other_.endpoints, chunk);
    }
    tracer->Iterate();
    tracer->Iterate();
    const std::vector<Row> rows = tracer->Take();
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_EQ(rows[0].time, kOtherNs);
    EXPECT_EQ(rows[0].columns, ExpectedRow(other_.records[0], other_.endpoints).columns);
  }

  static constexpr uint64_t kOtherNs = 5000;
  const absl::flat_hash_set<md::UPID> upids_ = {
      md::UPID(/*asid=*/0, Endpoints().pid, kStartTimeTicks)};
  Traced calls_;
  Traced other_;
};

TEST_F(WebSocketTableLateRowTest, ACallHasTheTimeOfItsResponse) {
  Tracer tracer(upids_);
  ASSERT_NO_FATAL_FAILURE(Begin(&tracer));

  tracer.Add(calls_.endpoints, calls_.chunks.back());
  tracer.Iterate();
  const std::vector<Row> rows = tracer.Take();
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0].time, 9000U);
  ASSERT_EQ(calls_.records.size(), 1U);
  EXPECT_EQ(calls_.records[0].kind, RecordKind::kCall);
  EXPECT_EQ(rows[0].columns, ExpectedRow(calls_.records[0], calls_.endpoints).columns);
}

TEST_F(WebSocketTableLateRowTest, ARequestWithoutAResponseIsNotLost) {
  Tracer tracer(upids_);
  ASSERT_NO_FATAL_FAILURE(Begin(&tracer));

  tracer.Close(calls_.endpoints, 9000);
  for (int64_t i = 0; i < ConnTracker::kDeathCountdownIters; ++i) {
    tracer.Iterate();
  }
  const std::vector<Row> rows = tracer.Take();
  ASSERT_EQ(rows.size(), 1U);
  // It is older than the last row that was given out, and gets the time of that one.
  EXPECT_EQ(rows[0].time, kOtherNs);
  EXPECT_TRUE(absl::StrContains(rows[0].columns, "slow")) << rows[0].columns;
  EXPECT_TRUE(absl::StartsWith(rows[0].columns, "frame ")) << rows[0].columns;
}

//-----------------------------------------------------------------------------
// Tunnels
//-----------------------------------------------------------------------------

// Streams on which both sides send, that end or are reset, and messages in between that are not a
// part of the tunnel.
void FillAtRandom(Rng* rng, ws::spdy::Tunnel* tunnel) {
  struct Open {
    uint32_t id = 0;
    bool client_done = false;
    bool server_done = false;
  };
  std::vector<Open> open;
  uint32_t next_id = 1;
  const uint64_t steps = rng->Between(10, 60);
  for (uint64_t step = 0; step < steps; ++step) {
    const uint64_t what = rng->Below(16);
    if (open.empty() || what < 2) {
      Open stream;
      stream.id = next_id;
      next_id += 2;
      tunnel->Open(kClient, stream.id,
                   ws::spdy::PortForwardHeaders(rng->OneIn(3) ? "error" : "data", 8080, step));
      open.push_back(stream);
      continue;
    }
    message_type_t side = rng->OneIn(2) ? kClient : kServer;
    if (what == 2) {
      const uint8_t opcode = rng->OneIn(2) ? ws::kOpPing : ws::kOpText;
      tunnel->Other(side, opcode, rng->Text(rng->Below(100)));
      continue;
    }
    if (what == 3) {
      tunnel->Wait(rng->Between(1, 40) * kSecondNs);
      continue;
    }

    const size_t which = rng->Below(open.size());
    Open& stream = open[which];
    if (what == 4) {
      tunnel->Reset(side, stream.id);
      open.erase(open.begin() + which);
      continue;
    }
    if (side == kClient ? stream.client_done : stream.server_done) {
      side = side == kClient ? kServer : kClient;
    }
    const bool fin = what == 5;
    if (rng->OneIn(4)) {
      const std::string bytes = rng->Bytes(rng->Below(300));
      tunnel->Data(side, stream.id, bytes, fin);
    } else {
      tunnel->DataOfSize(side, stream.id, rng->Below(1200), fin);
    }
    if (fin) {
      (side == kClient ? stream.client_done : stream.server_done) = true;
      if (stream.client_done && stream.server_done) {
        open.erase(open.begin() + which);
      }
    }
  }
}

TEST_P(WebSocketTableRandomTest, StreamsOfTunnels) {
  if (!reconstruct()) {
    GTEST_SKIP() << "Tunnels are only read if messages are reconstructed.";
  }
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i);
    Rng rng(seed);
    // What a row shows can be less than what the messages are kept up to.
    const uint32_t reconstruction_limit = rng.OneIn(2) ? 256 * 1024 : rng.Between(1, 2000);
    const std::string limits = SetLimits(true, 512, 256 * 1024, reconstruction_limit);
    std::vector<Traced> connections;
    const size_t count = rng.Between(1, 3);
    for (size_t number = 0; number < count; ++number) {
      ws::spdy::Tunnel tunnel(ws::spdy::PortForwardConnection(), {}, rng.Next());
      FillAtRandom(&rng, &tunnel);
      Traced traced;
      traced.endpoints = RandomEndpoints(number, &rng);
      traced.chunks = ws::WithHandshake(tunnel.conn(), ws::WholeWrites(tunnel.sent()));
      traced.records = ws::spdy::ExpectedRecords(tunnel, ws::CurrentLimits());
      connections.push_back(std::move(traced));
    }
    const Pace pace = RandomPace(&rng);
    ASSERT_TRUE(Follows(connections, pace, &rng))
        << "seed " << seed << ", " << count << " connections, " << limits << ", " << ToString(pace);
  }
}

//-----------------------------------------------------------------------------
// Exec sessions
//-----------------------------------------------------------------------------

// A session of a shell: lines that are typed, and echoed by a terminal, output of many sizes, and
// the status at the end.
Scenario RandomExecSession(uint64_t seed) {
  constexpr char kStdin = 0;
  constexpr char kStdout = 1;
  constexpr char kStderr = 2;
  constexpr char kStatus = 3;
  Rng rng(seed);
  const bool terminal = rng.OneIn(2);
  Connection conn;
  conn.path = absl::StrCat("/api/v1/namespaces/default/pods/web/exec?command=sh&stdin=true",
                           "&stdout=true&tty=", terminal ? "true" : "false");
  conn.subprotocol = rng.OneIn(2) ? "v5.channel.k8s.io" : "v4.channel.k8s.io";

  Session session(conn, seed);
  const auto send = [&](message_type_t side, char channel, std::string_view data) {
    session.Send(side, ws::kOpBinary, absl::StrCat(std::string(1, channel), data));
  };
  const uint64_t lines = rng.Between(1, 12);
  for (uint64_t i = 0; i < lines; ++i) {
    const std::string line = absl::StrCat("echo ", i, " ", rng.Text(rng.Below(60)));
    send(kClient, kStdin, line + (terminal ? "\r" : "\n"));
    if (terminal && !rng.OneIn(5)) {
      send(kServer, kStdout, line + "\r\n");
    }
    const uint64_t outputs = rng.Below(4);
    for (uint64_t output = 0; output < outputs; ++output) {
      const size_t size = rng.OneIn(4) ? rng.Below(3000) : rng.Below(80);
      const std::string data = rng.OneIn(4) ? rng.Bytes(size) : rng.Text(size);
      send(kServer, !terminal && rng.OneIn(4) ? kStderr : kStdout, data + "\n");
    }
  }
  if (!rng.OneIn(4)) {
    send(kServer, kStatus, R"({"metadata":{},"status":"Success"})");
  }
  return ToScenario(session);
}

// The rows of a session are the ones of the records that the tracker makes of it, which the tests
// of the decoder look at. An input is only shown once the output that follows it is known, and its
// row is not lost for that.
TEST_P(WebSocketTableRandomTest, ExecSessions) {
  for (uint64_t i = 0; i < kSessions; ++i) {
    const uint64_t seed = Seed(i);
    Rng rng(seed);
    const std::string limits = SetRandomLimits(reconstruct(), &rng);
    std::vector<Traced> connections;
    const size_t count = rng.Between(1, 3);
    size_t records = 0;
    for (size_t number = 0; number < count; ++number) {
      const Scenario session = RandomExecSession(rng.Next());
      Traced traced;
      traced.endpoints = RandomEndpoints(number, &rng);
      traced.chunks = ws::WithHandshake(session.conn, ws::WholeWrites(session.writes));
      ws::TrackedConnection connection(traced.endpoints.role);
      for (const Chunk& chunk : traced.chunks) {
        connection.Add(chunk);
      }
      traced.records = connection.Close();
      records += traced.records.size();
      connections.push_back(std::move(traced));
    }
    ASSERT_GE(records, count) << "seed " << seed;
    const Pace pace = RandomPace(&rng);
    ASSERT_TRUE(Follows(connections, pace, &rng))
        << "seed " << seed << ", " << count << " sessions, " << limits << ", " << ToString(pace);
  }
}

INSTANTIATE_TEST_SUITE_P(Seeds, WebSocketTableRandomTest,
                         ::testing::Combine(::testing::Range<uint64_t>(0, 6), ::testing::Bool()));

}  // namespace

}  // namespace stirling
}  // namespace px
