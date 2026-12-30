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

// Direct-query gRPC endpoint for the normal (metadata-connected) PEM — entlein/dx#29.
//
// STUB: dx-agent provides this interface + the TDD contract in
// direct_query_server_test.cc and DIRECT_QUERY_CONTRACT.md. The pem-agent (build VM)
// implements the bodies in direct_query_server.cc against the PEM's existing Carnot.
//
// Reference impl to port from: src/experimental/standalone_pem/vizier_server.h
// (px::vizier::agent::VizierServer). Differences for the real PEM: reuse the live
// Carnot + metadata (no second engine), and REQUIRE a valid cluster service JWT.

#pragma once

#include <grpcpp/grpcpp.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/synchronization/mutex.h>

#include "src/api/proto/vizierpb/vizierapi.grpc.pb.h"
#include "src/api/proto/vizierpb/vizierapi.pb.h"
#include "src/common/base/base.h"
#include "src/common/metrics/metrics.h"
#include "src/vizier/services/agent/shared/manager/memory_guard.h"

DECLARE_string(standalone_otel_endpoint);
DECLARE_bool(standalone_otel_insecure);

namespace px {
namespace carnot {
class Carnot;
class EngineState;
namespace exec {
class LocalGRPCResultSinkServer;
}  // namespace exec
}  // namespace carnot

namespace vizier {
namespace agent {

class TracepointManager;

// Parses leading `#px:set max_output_rows_per_table=<N>` directive comments
// from `query_str` (default 10000, capped at 1000000).
int64_t ParseMaxOutputRowsPerTable(std::string_view query_str);

// AuthenticateRequest verifies the `authorization: Bearer <jwt>` metadata on an
// incoming call against `jwt_signing_key` (HS256, unexpired, vizier-audience).
// Returns OK iff the token is valid; UNAUTHENTICATED otherwise. A missing token
// MUST NOT fall through to execution. See DIRECT_QUERY_CONTRACT.md § Auth.
::grpc::Status AuthenticateRequest(::grpc::ServerContext* ctx, const std::string& jwt_signing_key);

struct DirectQueryOptions {
  std::string jwt_signing_key;
  std::string jwks_file;
  std::string jwks_json;
  std::string expected_audience = "px-soc";
  std::vector<std::string> allowed_subjects;
  bool allow_mutations = false;
  TracepointManager* tracepoint_manager = nullptr;
  std::function<bool()> ready_fn;
  double memory_limit_ratio = -1.0;
  int64_t max_rss_mb = -1;
  AgentMemorySampleFn memory_sample_fn;
  std::function<void()> release_free_memory_fn;
};

// DirectQueryAuthenticator supports dual JWT verification:
//   1. RS256 / ES256 Kubernetes bound ServiceAccount tokens verified against an
//      OIDC JWKS file (reloaded on mtime/inode change) or inline JWKS JSON,
//      enforcing fail-closed non-empty allowed_subjects, expected_audience, exp,
//      and optional nbf (with 60s clock-skew leeway).
//   2. Optional HS256 Pixie cluster service tokens when jwt_signing_key is set.
class DirectQueryAuthenticator {
 public:
  explicit DirectQueryAuthenticator(DirectQueryOptions options);
  ~DirectQueryAuthenticator();

  DirectQueryAuthenticator(const DirectQueryAuthenticator&) = delete;
  DirectQueryAuthenticator& operator=(const DirectQueryAuthenticator&) = delete;

  ::grpc::Status Authenticate(::grpc::ServerContext* ctx) const;
  ::grpc::Status AuthenticateToken(std::string_view token) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// DirectQueryServer serves api.vizierpb.VizierService.ExecuteScript and
// HealthCheck directly on the PEM, authenticated, against the live node-local
// Carnot.
class DirectQueryServer final : public api::vizierpb::VizierService::Service {
 public:
  DirectQueryServer() = delete;
  DirectQueryServer(carnot::Carnot* carnot, carnot::EngineState* engine_state,
                    carnot::exec::LocalGRPCResultSinkServer* result_server,
                    std::string jwt_signing_key);
  DirectQueryServer(carnot::Carnot* carnot, carnot::EngineState* engine_state,
                    carnot::exec::LocalGRPCResultSinkServer* result_server,
                    DirectQueryOptions options);

  ::grpc::Status ExecuteScript(
      ::grpc::ServerContext* context, const ::px::api::vizierpb::ExecuteScriptRequest* request,
      ::grpc::ServerWriter<::px::api::vizierpb::ExecuteScriptResponse>* writer) override;

  ::grpc::Status HealthCheck(
      ::grpc::ServerContext* context, const ::px::api::vizierpb::HealthCheckRequest* request,
      ::grpc::ServerWriter<::px::api::vizierpb::HealthCheckResponse>* writer) override;

 private:
  void SyncInprocChannelMetric();

  carnot::Carnot* carnot_;
  carnot::EngineState* engine_state_;
  carnot::exec::LocalGRPCResultSinkServer* result_server_;
  DirectQueryOptions options_;
  DirectQueryAuthenticator authenticator_;

  prometheus::Counter& requests_total_;
  prometheus::Counter& rejected_total_;
  prometheus::Gauge& active_rpcs_;
  prometheus::Counter& inproc_channels_created_total_;
  uint64_t last_synced_inproc_channels_ = 0;

  // exec_mu_ serializes ResetQueryResults / ExecutePlan / ConsumeQueryResults
  // on the shared LocalGRPCResultSinkServer accumulator, and is released before
  // streaming ExecuteScriptResponses to the gRPC writer.
  mutable absl::Mutex exec_mu_;
};

}  // namespace agent
}  // namespace vizier
}  // namespace px
