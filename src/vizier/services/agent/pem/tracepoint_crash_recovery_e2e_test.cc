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
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_join.h>
#include <absl/strings/str_split.h>
#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <sole.hpp>

#include "src/carnot/planner/dynamic_tracing/ir/logicalpb/logical.pb.h"
#include "src/carnot/udf/udf.h"
#include "src/carnot/udf/udf_wrapper.h"
#include "src/common/event/event.h"
#include "src/common/testing/event/simulated_time_system.h"
#include "src/common/testing/testing.h"
#include "src/common/uuid/uuid_utils.h"
#include "src/stirling/core/source_registry.h"
#include "src/stirling/source_connectors/dynamic_bpftrace/dynamic_bpftrace_connector.h"
#include "src/stirling/stirling.h"
#include "src/table_store/table_store.h"
#include "src/vizier/funcs/md_udtfs/md_udtfs_impl.h"
#include "src/vizier/services/agent/pem/tracepoint_manager.h"
#include "src/vizier/services/agent/shared/manager/test_utils.h"
#include "src/vizier/services/metadata/metadatapb/service.grpc.pb.h"

namespace px {
namespace vizier {
namespace agent {
namespace {

using ::px::stirling::BackedDataElements;
using ::px::stirling::ConnectorContext;
using ::px::stirling::DataElement;
using ::px::stirling::DataTable;
using ::px::stirling::DataTableSchema;
using ::px::stirling::DynamicBPFTraceConnector;
using ::px::stirling::DynamicDataTableSchema;
using ::px::stirling::SourceConnector;
using ::px::stirling::SourceRegistry;
using ::px::stirling::Stirling;
using ::px::stirling::SystemWideStandaloneContext;
using ::px::stirling::stirlingpb::Publish;
using ::px::vizier::funcs::md::GetTracepointStatus;
using ::px::vizier::services::metadata::MetadataTracepointService;
using ::px::vizier::services::metadata::RegisterTracepointRequest;
using ::px::vizier::services::metadata::RegisterTracepointResponse;

std::string ResolveHarnessPath() {
  std::string candidate1 = px::testing::BazelRunfilePath(
      "src/vizier/services/metadata/controllers/test_harness/test_harness_/test_harness");
  if (std::filesystem::exists(candidate1)) {
    return candidate1;
  }
  return px::testing::BazelRunfilePath(
      "src/vizier/services/metadata/controllers/test_harness/test_harness");
}

struct HttpResponse {
  int status_code = 0;
  std::string body;
};

HttpResponse DoLoopbackHttp(const std::string& host, int port, const std::string& method,
                            const std::string& target, const std::string& body) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return {};
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  ::inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return {};
  }

  std::string req = absl::StrCat(method, " ", target, " HTTP/1.1\r\n", "Host: ", host, ":", port,
                                 "\r\n", "Connection: close\r\n");
  if (!body.empty()) {
    absl::StrAppend(&req, "Content-Type: application/octet-stream\r\n",
                    "Content-Length: ", body.size(), "\r\n");
  }
  absl::StrAppend(&req, "\r\n", body);

  size_t sent = 0;
  while (sent < req.size()) {
    ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
    if (n <= 0) {
      break;
    }
    sent += static_cast<size_t>(n);
  }

  std::string raw;
  char buf[4096];
  while (true) {
    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) {
      break;
    }
    raw.append(buf, static_cast<size_t>(n));
  }
  ::close(fd);

  HttpResponse resp;
  size_t header_end = raw.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    return resp;
  }
  std::string header = raw.substr(0, header_end);
  resp.body = raw.substr(header_end + 4);
  size_t sp1 = header.find(' ');
  if (sp1 != std::string::npos) {
    size_t sp2 = header.find(' ', sp1 + 1);
    std::string code_str = header.substr(sp1 + 1, sp2 == std::string::npos ? sp2 : sp2 - sp1 - 1);
    int code = 0;
    if (absl::SimpleAtoi(code_str, &code)) {
      resp.status_code = code;
    }
  }
  return resp;
}

class HarnessProcess {
 public:
  explicit HarnessProcess(const std::vector<sole::uuid>& agent_ids) {
    int pipe_fd[2];
    CHECK_EQ(::pipe(pipe_fd), 0);
    // Keep child stdin open via a dedicated pipe: Bazel connects test stdin to
    // /dev/null (immediate EOF), which would trigger test_harness's EOF shutdown
    // right after printing READY. Closing stdin_write_fd_ in the destructor (or
    // automatically on parent crash) lets test_harness self-terminate cleanly.
    int stdin_pipe[2];
    CHECK_EQ(::pipe(stdin_pipe), 0);
    std::vector<std::string> id_strs;
    for (const auto& id : agent_ids) {
      id_strs.push_back(id.str());
    }
    std::string arg = absl::StrCat("--agent_ids=", absl::StrJoin(id_strs, ","));
    std::string bin = ResolveHarnessPath();

    pid_ = ::fork();
    CHECK_GE(pid_, 0);
    if (pid_ == 0) {
      ::dup2(stdin_pipe[0], STDIN_FILENO);
      ::close(stdin_pipe[0]);
      ::close(stdin_pipe[1]);
      ::dup2(pipe_fd[1], STDOUT_FILENO);
      ::close(pipe_fd[0]);
      ::close(pipe_fd[1]);
      ::execl(bin.c_str(), bin.c_str(), arg.c_str(), nullptr);
      _exit(127);
    }
    ::close(stdin_pipe[0]);
    stdin_write_fd_ = stdin_pipe[1];
    ::close(pipe_fd[1]);

    std::string line;
    char ch = '\0';
    while (::read(pipe_fd[0], &ch, 1) == 1) {
      if (ch == '\n') {
        break;
      }
      line.push_back(ch);
    }
    ::close(pipe_fd[0]);

    CHECK(absl::StartsWith(line, "READY ")) << "Unexpected harness output: " << line;
    std::vector<std::string_view> parts = absl::StrSplit(line, ' ');
    for (auto p : parts) {
      if (absl::StartsWith(p, "grpc=")) {
        grpc_addr_ = std::string(p.substr(5));
      } else if (absl::StartsWith(p, "http=")) {
        std::string_view hp = p.substr(5);
        size_t colon = hp.rfind(':');
        http_host_ = std::string(hp.substr(0, colon));
        CHECK(absl::SimpleAtoi(hp.substr(colon + 1), &http_port_));
      }
    }
    CHECK(!grpc_addr_.empty() && http_port_ > 0);
  }

  ~HarnessProcess() {
    if (stdin_write_fd_ >= 0) {
      ::close(stdin_write_fd_);
      stdin_write_fd_ = -1;
    }
    if (pid_ > 0) {
      ::kill(pid_, SIGTERM);
      int status = 0;
      ::waitpid(pid_, &status, 0);
    }
  }

  const std::string& grpc_addr() const { return grpc_addr_; }

  Status PostAgentToMds(const messages::VizierMessage& msg) const {
    std::string bytes;
    if (!msg.SerializeToString(&bytes)) {
      return error::Internal("Failed to serialize VizierMessage");
    }
    auto resp = DoLoopbackHttp(http_host_, http_port_, "POST", "/agent_to_mds", bytes);
    if (resp.status_code != 200) {
      return error::Internal("POST /agent_to_mds failed with status $0: $1", resp.status_code,
                             resp.body);
    }
    return Status::OK();
  }

  std::unique_ptr<messages::VizierMessage> PopMdsToAgent(const sole::uuid& agent_id) const {
    auto resp = DoLoopbackHttp(http_host_, http_port_, "GET",
                               absl::StrCat("/mds_to_agent?agent_id=", agent_id.str()), "");
    if (resp.status_code != 200 || resp.body.empty()) {
      return nullptr;
    }
    auto msg = std::make_unique<messages::VizierMessage>();
    if (!msg->ParseFromString(resp.body)) {
      return nullptr;
    }
    return msg;
  }

 private:
  pid_t pid_ = -1;
  int stdin_write_fd_ = -1;
  std::string grpc_addr_;
  std::string http_host_;
  int http_port_ = 0;
};

class HttpNATSConnector final : public event::NATSConnector<messages::VizierMessage> {
 public:
  explicit HttpNATSConnector(const HarnessProcess* harness)
      : event::NATSConnector<messages::VizierMessage>("", "", "", nullptr), harness_(harness) {}

  Status Connect(event::Dispatcher*) override { return Status::OK(); }

  Status Publish(const messages::VizierMessage& msg) override {
    return harness_->PostAgentToMds(msg);
  }

 private:
  const HarnessProcess* harness_;
};

class TestableDynamicBPFTraceConnector final : public DynamicBPFTraceConnector {
 public:
  TestableDynamicBPFTraceConnector(std::string_view source_name,
                                   std::unique_ptr<DynamicDataTableSchema> schema)
      : DynamicBPFTraceConnector(source_name, std::move(schema), /*bpftrace*/ nullptr) {}

  void set_poll_fn(std::function<void()> fn) { poll_fn_ = std::move(fn); }

 protected:
  Status InitImpl() override { return Status::OK(); }
  Status StopImpl() override { return Status::OK(); }
  void PollPerfBuffers() override {
    if (poll_fn_ != nullptr) {
      poll_fn_();
    }
  }

 private:
  std::function<void()> poll_fn_;
};

class ThrowingRunCoreSource final : public SourceConnector {
 public:
  static constexpr std::string_view kName = "runcore_throwing_source";
  static constexpr auto kSamplingPeriod = std::chrono::milliseconds{10};
  static constexpr auto kPushPeriod = std::chrono::milliseconds{1000};
  static constexpr DataElement kElements[] = {
      {"time_", "Timestamp", types::DataType::TIME64NS, types::SemanticType::ST_NONE,
       types::PatternType::GENERAL},
      {"val", "Value", types::DataType::INT64, types::SemanticType::ST_NONE,
       types::PatternType::GENERAL},
  };
  static constexpr auto kTable =
      DataTableSchema("runcore_throwing_table", "Table for RunCore test", kElements);
  static constexpr auto kTables = MakeArray(kTable);

  static std::atomic<int>* cb_count;
  static Status* captured_err;
  static std::mutex* captured_mu;

  static std::unique_ptr<SourceConnector> Create(std::string_view name) {
    return std::unique_ptr<SourceConnector>(new ThrowingRunCoreSource(name));
  }

 protected:
  explicit ThrowingRunCoreSource(std::string_view name) : SourceConnector(name, kTables) {
    set_runtime_failure_callback([](const Status& err) {
      if (captured_mu != nullptr && captured_err != nullptr) {
        std::lock_guard<std::mutex> lock(*captured_mu);
        *captured_err = err;
      }
      if (cb_count != nullptr) {
        cb_count->fetch_add(1);
      }
    });
  }

  Status InitImpl() override {
    sampling_freq_mgr_.set_period(kSamplingPeriod);
    push_freq_mgr_.set_period(kPushPeriod);
    return Status::OK();
  }

  void TransferDataImpl(ConnectorContext*) override {
    throw std::runtime_error("unhandled runcore crash");
  }

  Status StopImpl() override { return Status::OK(); }
};

std::atomic<int>* ThrowingRunCoreSource::cb_count = nullptr;
Status* ThrowingRunCoreSource::captured_err = nullptr;
std::mutex* ThrowingRunCoreSource::captured_mu = nullptr;

class HarnessStirling final : public Stirling {
 public:
  explicit HarnessStirling(table_store::TableStore* table_store) : table_store_(table_store) {}

  void RegisterUserDebugSignalHandlers(int) override {}
  void GetPublishProto(Publish*) override {}
  void RegisterDataPushCallback(stirling::DataPushCallback) override {}
  void RegisterTableReadyCallback(stirling::TableReadyCallback) override {}
  void RegisterAgentMetadataCallback(stirling::AgentMetadataCallback) override {}
  void RegisterProcessParentCallback(stirling::ProcessParentCallback) override {}
  void RegisterProcessCgroupCallback(stirling::ProcessCgroupCallback) override {}
  void Run() override {}
  Status RunAsThread() override { return Status::OK(); }
  bool IsRunning() const override { return true; }
  Status WaitUntilRunning(std::chrono::milliseconds) const override { return Status::OK(); }
  void Stop() override {}
  void WaitForThreadJoin() override {}

  void set_throw_next_poll(bool v) { throw_next_poll_ = v; }
  void set_compile_fail(bool v) { compile_fail_ = v; }
  void set_row_value(int64_t v) { next_row_val_ = v; }
  int64_t last_pushed_val() const { return last_pushed_val_; }
  int pushed_rows() const { return pushed_rows_; }

  void InjectRuntimeError(const sole::uuid& id, const Status& err) {
    std::lock_guard<std::mutex> lock(mu_);
    statuses_[id] = err;
  }

  void Tick() {
    std::lock_guard<std::mutex> lock(mu_);
    SystemWideStandaloneContext ctx;
    for (auto& [id, conn] : connectors_) {
      if (conn == nullptr || conn->stopped()) {
        continue;
      }
      conn->TransferData(&ctx);
    }
  }

  void RegisterTracepoint(
      sole::uuid trace_id,
      std::unique_ptr<stirling::dynamic_tracing::ir::logical::TracepointDeployment> program)
      override {
    std::lock_guard<std::mutex> lock(mu_);
    if (compile_fail_) {
      statuses_[trace_id] = error::Internal("BPF compile error");
      return;
    }

    std::string table_name =
        program->tracepoints_size() > 0 ? program->tracepoints(0).table_name() : "dyn_tbl";

    BackedDataElements cols(1);
    cols.emplace_back("val", "", types::DataType::INT64);
    auto schema = DynamicDataTableSchema::Create(table_name, "e2e dynamic table", std::move(cols));
    auto data_table = std::make_unique<DataTable>(/*id*/ 0, schema->Get());

    auto conn = std::make_unique<TestableDynamicBPFTraceConnector>(
        absl::StrCat("dt_", trace_id.str()), std::move(schema));
    ASSERT_OK(conn->Init());
    conn->set_data_tables({data_table.get()});
    conn->set_runtime_failure_callback(
        [this, trace_id](const Status& err) { statuses_[trace_id] = err; });
    conn->set_poll_fn([this, table_name]() {
      if (throw_next_poll_) {
        throw_next_poll_ = false;
        throw std::runtime_error("Could not clear map with ident \"@ln\", err=-1");
      }
      last_pushed_val_ = next_row_val_;
      ++pushed_rows_;
      PX_UNUSED(table_store_->GetTable(table_name));
    });

    Publish pub;
    auto* ic = pub.add_published_info_classes();
    ic->set_id(++next_table_id_);
    auto* s = ic->mutable_schema();
    s->set_name(table_name);
    auto* el = s->add_elements();
    el->set_name("val");
    el->set_type(types::DataType::INT64);
    el->set_stype(types::SemanticType::ST_NONE);
    el->set_ptype(types::PatternType::GENERAL);

    connectors_[trace_id] = std::move(conn);
    tables_[trace_id] = std::move(data_table);
    statuses_[trace_id] = pub;
  }

  StatusOr<Publish> GetTracepointInfo(sole::uuid trace_id) override {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = statuses_.find(trace_id);
    if (it == statuses_.end()) {
      return error::NotFound("Tracepoint $0 not found", trace_id.str());
    }
    return it->second;
  }

  Status RemoveTracepoint(sole::uuid trace_id) override {
    std::lock_guard<std::mutex> lock(mu_);
    connectors_.erase(trace_id);
    tables_.erase(trace_id);
    statuses_.erase(trace_id);
    return Status::OK();
  }

 private:
  table_store::TableStore* table_store_;
  std::mutex mu_;
  uint64_t next_table_id_ = 100;
  bool throw_next_poll_ = false;
  bool compile_fail_ = false;
  int64_t next_row_val_ = 101;
  int64_t last_pushed_val_ = 0;
  int pushed_rows_ = 0;
  absl::flat_hash_map<sole::uuid, std::unique_ptr<TestableDynamicBPFTraceConnector>> connectors_;
  absl::flat_hash_map<sole::uuid, std::unique_ptr<DataTable>> tables_;
  absl::flat_hash_map<sole::uuid, StatusOr<Publish>> statuses_;
};

struct StatusRow {
  sole::uuid id;
  std::string name;
  std::string state;
  std::string status;
};

std::vector<StatusRow> QueryTracepointStatus(
    std::shared_ptr<MetadataTracepointService::Stub> stub) {
  carnot::udf::UDTFWrapper<GetTracepointStatus> wrapper;
  auto udtf = std::make_unique<GetTracepointStatus>(stub, [](grpc::ClientContext*) {});
  carnot::udf::FunctionContext ctx(nullptr, nullptr);
  EXPECT_OK(udtf->Init(&ctx));

  arrow::UInt128Builder id_b;
  arrow::StringBuilder name_b;
  arrow::StringBuilder state_b;
  arrow::StringBuilder status_b;
  arrow::StringBuilder tables_b;
  arrow::Int64Builder events_lost_b;
  std::vector<arrow::ArrayBuilder*> outs{&id_b,     &name_b,   &state_b,
                                         &status_b, &tables_b, &events_lost_b};
  wrapper.ExecBatchUpdate(udtf.get(), &ctx, 32, &outs);

  std::shared_ptr<arrow::Array> id_col, name_col, state_col, status_col;
  CHECK(id_b.Finish(&id_col).ok());
  CHECK(name_b.Finish(&name_col).ok());
  CHECK(state_b.Finish(&state_col).ok());
  CHECK(status_b.Finish(&status_col).ok());

  auto* ids = static_cast<arrow::UInt128Array*>(id_col.get());
  auto* names = static_cast<arrow::StringArray*>(name_col.get());
  auto* states = static_cast<arrow::StringArray*>(state_col.get());
  auto* statuses = static_cast<arrow::StringArray*>(status_col.get());

  std::vector<StatusRow> rows;
  for (int64_t i = 0; i < names->length(); ++i) {
    absl::uint128 raw = ids->Value(i);
    sole::uuid u;
    u.ab = absl::Uint128High64(raw);
    u.cd = absl::Uint128Low64(raw);
    rows.push_back({u, names->GetString(i), states->GetString(i), statuses->GetString(i)});
  }
  return rows;
}

StatusRow FindRow(const std::vector<StatusRow>& rows, const std::string& name,
                  const sole::uuid& id) {
  for (const auto& r : rows) {
    if (r.name == name && r.id == id) {
      return r;
    }
  }
  return {};
}

TEST(TracepointCrashRecoveryE2ETest, DynamicBpftraceCrashRecoveryRunCoreAndCompileFailure) {
  std::vector<sole::uuid> agent_ids = {sole::uuid4(), sole::uuid4(), sole::uuid4()};
  HarnessProcess harness(agent_ids);

  auto channel = grpc::CreateChannel(harness.grpc_addr(), grpc::InsecureChannelCredentials());
  std::shared_ptr<MetadataTracepointService::Stub> stub(
      MetadataTracepointService::NewStub(channel).release());

  struct FakePem {
    event::SimulatedTimeSystem time_system;
    std::unique_ptr<event::APIImpl> api;
    std::unique_ptr<event::Dispatcher> dispatcher;
    std::unique_ptr<HttpNATSConnector> nats;
    std::unique_ptr<table_store::TableStore> table_store;
    std::unique_ptr<RelationInfoManager> rel_mgr;
    std::unique_ptr<HarnessStirling> stirling;
    agent::Info info;
    std::unique_ptr<TracepointManager> tp_mgr;
  };

  std::vector<std::unique_ptr<FakePem>> pems;
  for (const auto& id : agent_ids) {
    auto pem = std::make_unique<FakePem>();
    pem->api = std::make_unique<event::APIImpl>(&pem->time_system);
    pem->dispatcher = pem->api->AllocateDispatcher("pem");
    pem->nats = std::make_unique<HttpNATSConnector>(&harness);
    pem->table_store = std::make_unique<table_store::TableStore>();
    pem->rel_mgr = std::make_unique<RelationInfoManager>();
    pem->stirling = std::make_unique<HarnessStirling>(pem->table_store.get());
    pem->info.agent_id = id;
    pem->info.capabilities.set_collects_data(true);
    pem->tp_mgr = std::make_unique<TracepointManager>(pem->dispatcher.get(), &pem->info,
                                                      pem->nats.get(), pem->stirling.get(),
                                                      pem->table_store.get(), pem->rel_mgr.get());
    pems.push_back(std::move(pem));
  }

  auto pump_bus = [&]() -> int {
    int count = 0;
    for (size_t i = 0; i < agent_ids.size(); ++i) {
      while (auto msg = harness.PopMdsToAgent(agent_ids[i])) {
        EXPECT_OK(pems[i]->tp_mgr->HandleMessage(std::move(msg)));
        ++count;
      }
    }
    return count;
  };

  auto register_tp = [&](const std::string& name,
                         const std::string& table_name) -> RegisterTracepointResponse {
    RegisterTracepointRequest req;
    auto* r = req.add_requests();
    r->set_name(name);
    r->mutable_ttl()->set_seconds(300);
    auto* dep = r->mutable_tracepoint_deployment();
    dep->set_name(name);
    auto* p = dep->add_programs();
    p->set_table_name(table_name);
    RegisterTracepointResponse resp;
    grpc::ClientContext ctx;
    EXPECT_TRUE(stub->RegisterTracepoint(&ctx, req, &resp).ok());
    return resp;
  };

  // (a) 3-PEM runtime crash & recovery (DynamicBPFTraceConnector)
  auto reg1 = register_tp("crash_rec_tp", "crash_rec_tbl");
  ASSERT_EQ(reg1.tracepoints_size(), 1);
  ASSERT_EQ(reg1.tracepoints(0).status().err_code(), statuspb::OK);
  ASSERT_OK_AND_ASSIGN(sole::uuid id1, ParseUUID(reg1.tracepoints(0).id()));

  ASSERT_EQ(pump_bus(), 3);
  for (auto& pem : pems) {
    pem->stirling->set_row_value(101);
    pem->tp_mgr->Poll();
    pem->stirling->Tick();
    EXPECT_EQ(pem->stirling->last_pushed_val(), 101);
  }
  auto rows = QueryTracepointStatus(stub);
  auto row = FindRow(rows, "crash_rec_tp", id1);
  EXPECT_EQ(row.state, "running");

  // pem1 throws from PollPerfBuffers inside unmodified DynamicBPFTraceConnector::TransferDataImpl.
  pems[0]->stirling->set_throw_next_poll(true);
  for (auto& pem : pems) {
    pem->stirling->Tick();
    pem->tp_mgr->Poll();
  }
  rows = QueryTracepointStatus(stub);
  row = FindRow(rows, "crash_rec_tp", id1);
  EXPECT_EQ(row.state, "crashed");
  EXPECT_THAT(row.status, ::testing::HasSubstr("Dynamic BPFTrace tap"));
  EXPECT_THAT(row.status, ::testing::HasSubstr("Could not clear map"));
  // Metadata must NOT dispatch unsolicited retries on its own.
  EXPECT_EQ(pump_bus(), 0);

  // Next RegisterTracepoint replaces id1 with id2.
  auto reg2 = register_tp("crash_rec_tp", "crash_rec_tbl");
  ASSERT_EQ(reg2.tracepoints_size(), 1);
  ASSERT_EQ(reg2.tracepoints(0).status().err_code(), statuspb::OK);
  ASSERT_OK_AND_ASSIGN(sole::uuid id2, ParseUUID(reg2.tracepoints(0).id()));
  EXPECT_NE(id1, id2);

  ASSERT_EQ(pump_bus(), 6);  // 3 Remove + 3 Register
  for (auto& pem : pems) {
    pem->stirling->set_row_value(202);
    pem->tp_mgr->Poll();
    pem->stirling->Tick();
    EXPECT_EQ(pem->stirling->last_pushed_val(), 202);
  }
  rows = QueryTracepointStatus(stub);
  row = FindRow(rows, "crash_rec_tp", id2);
  EXPECT_EQ(row.state, "running");

  // (b) RunCore backstop E2E: real Stirling::RunCore catches unhandled exception, stops source,
  // and calls NotifyRuntimeFailure.
  std::atomic<int> rc_cb_count{0};
  Status rc_err = Status::OK();
  std::mutex rc_mu;
  ThrowingRunCoreSource::cb_count = &rc_cb_count;
  ThrowingRunCoreSource::captured_err = &rc_err;
  ThrowingRunCoreSource::captured_mu = &rc_mu;

  auto rc_reg = register_tp("runcore_tp", "runcore_tbl");
  ASSERT_OK_AND_ASSIGN(sole::uuid rc_id1, ParseUUID(rc_reg.tracepoints(0).id()));
  ASSERT_EQ(pump_bus(), 3);
  for (auto& pem : pems) {
    pem->tp_mgr->Poll();
  }
  auto rc_registry = std::make_unique<SourceRegistry>();
  rc_registry->RegisterOrDie<ThrowingRunCoreSource>("runcore_throwing_source");
  auto real_stirling = Stirling::Create(std::move(rc_registry));
  real_stirling->RegisterDataPushCallback(
      [](uint64_t, types::TabletID, std::unique_ptr<types::ColumnWrapperRecordBatch>) {
        return Status::OK();
      });
  ASSERT_OK(real_stirling->RunAsThread());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (rc_cb_count.load() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  real_stirling->Stop();
  ASSERT_EQ(rc_cb_count.load(), 1);
  {
    std::lock_guard<std::mutex> lock(rc_mu);
    ASSERT_EQ(rc_err.code(), statuspb::INTERNAL);
    pems[0]->stirling->InjectRuntimeError(rc_id1, rc_err);
  }
  pems[0]->tp_mgr->Poll();
  rows = QueryTracepointStatus(stub);
  row = FindRow(rows, "runcore_tp", rc_id1);
  EXPECT_EQ(row.state, "crashed");
  EXPECT_THAT(row.status, ::testing::HasSubstr("unhandled runcore crash"));

  auto rc_reg2 = register_tp("runcore_tp", "runcore_tbl");
  ASSERT_EQ(rc_reg2.tracepoints(0).status().err_code(), statuspb::OK);
  ASSERT_OK_AND_ASSIGN(sole::uuid rc_id2, ParseUUID(rc_reg2.tracepoints(0).id()));
  EXPECT_NE(rc_id1, rc_id2);
  ASSERT_EQ(pump_bus(), 6);
  for (auto& pem : pems) {
    pem->tp_mgr->Poll();
  }
  rows = QueryTracepointStatus(stub);
  row = FindRow(rows, "runcore_tp", rc_id2);
  EXPECT_EQ(row.state, "running");

  // (c) Compile-failure non-loop E2E: never RUNNING -> state == "failed", no re-create.
  for (auto& pem : pems) {
    pem->stirling->set_compile_fail(true);
  }
  auto cf_reg1 = register_tp("compile_fail_tp", "compile_fail_tbl");
  ASSERT_EQ(cf_reg1.tracepoints(0).status().err_code(), statuspb::OK);
  ASSERT_OK_AND_ASSIGN(sole::uuid cf_id1, ParseUUID(cf_reg1.tracepoints(0).id()));
  ASSERT_EQ(pump_bus(), 3);
  for (auto& pem : pems) {
    pem->tp_mgr->Poll();
  }
  rows = QueryTracepointStatus(stub);
  row = FindRow(rows, "compile_fail_tp", cf_id1);
  EXPECT_EQ(row.state, "failed");

  auto cf_reg2 = register_tp("compile_fail_tp", "compile_fail_tbl");
  ASSERT_EQ(cf_reg2.tracepoints(0).status().err_code(), statuspb::ALREADY_EXISTS);
  EXPECT_EQ(pump_bus(), 0);

  for (auto& pem : pems) {
    pem->dispatcher->Exit();
  }
}

}  // namespace
}  // namespace agent
}  // namespace vizier
}  // namespace px
