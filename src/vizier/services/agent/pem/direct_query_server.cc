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

#include "src/vizier/services/agent/pem/direct_query_server.h"

#include <openssl/base.h>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/mem.h>
#include <openssl/nid.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <rapidjson/document.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>
#include <absl/strings/ascii.h>
#include <absl/strings/escaping.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_split.h>
#include <absl/strings/string_view.h>
#include <absl/strings/strip.h>
#include <absl/strings/substitute.h>
#include <sole.hpp>

#include "src/common/base/base.h"

DEFINE_string(standalone_otel_endpoint, gflags::StringFromEnv("PL_STANDALONE_OTEL_ENDPOINT", ""),
              "Optional OTel collector gRPC endpoint for standalone PEM script exports.");
DEFINE_bool(standalone_otel_insecure, gflags::BoolFromEnv("PL_STANDALONE_OTEL_INSECURE", true),
            "Whether to connect to the standalone OTel collector endpoint without TLS.");

namespace px {
namespace vizier {
namespace agent {

namespace {

constexpr int64_t kDefaultMaxOutputRowsPerTable = 10000;
constexpr int64_t kMaxOutputRowsPerTableCap = 1000000;

}  // namespace

int64_t ParseMaxOutputRowsPerTable(std::string_view query_str) {
  int64_t max_rows = kDefaultMaxOutputRowsPerTable;
  for (absl::string_view line : absl::StrSplit(query_str, '\n')) {
    absl::string_view trimmed = absl::StripAsciiWhitespace(line);
    if (trimmed.empty()) {
      continue;
    }
    if (!absl::StartsWith(trimmed, "#")) {
      break;
    }
    if (!absl::ConsumePrefix(&trimmed, "#px:set")) {
      continue;
    }
    trimmed = absl::StripAsciiWhitespace(trimmed);
    if (!absl::ConsumePrefix(&trimmed, "max_output_rows_per_table=")) {
      continue;
    }
    int64_t parsed = 0;
    if (absl::SimpleAtoi(absl::StripAsciiWhitespace(trimmed), &parsed) && parsed > 0) {
      max_rows = std::min<int64_t>(parsed, kMaxOutputRowsPerTableCap);
    }
  }
  return max_rows;
}

}  // namespace agent
}  // namespace vizier
}  // namespace px

#ifndef PX_PEM_DIRECT_QUERY_DISABLED

#include "src/carnot/carnot.h"
#include "src/carnot/carnotpb/carnot.pb.h"
#include "src/carnot/engine_state.h"
#include "src/carnot/exec/local_grpc_result_server.h"
#include "src/carnot/planner/compiler/compiler.h"
#include "src/carnot/planner/dynamic_tracing/ir/logicalpb/logical.pb.h"
#include "src/carnot/planpb/plan.pb.h"
#include "src/shared/tracepoint_translation/translation.h"
#include "src/stirling/source_connectors/dynamic_tracer/dynamic_tracing/ir/logicalpb/logical.pb.h"
#include "src/vizier/services/agent/pem/tracepoint_manager.h"
#include "src/vizier/services/agent/shared/vizier_results/result_conversion.h"

namespace px {
namespace vizier {
namespace agent {

namespace {

constexpr char kBearerPrefixLower[] = "bearer ";
constexpr size_t kBearerPrefixLen = sizeof(kBearerPrefixLower) - 1;
constexpr char kExpectedHs256Audience[] = "vizier";
constexpr char kExpectedHs256Issuer[] = "PL";
constexpr char kServiceScope[] = "service";
constexpr int64_t kJwksClockSkewLeewaySecs = 60;

absl::string_view stripBearerPrefix(absl::string_view value) {
  if (value.size() < kBearerPrefixLen) {
    return {};
  }
  for (size_t i = 0; i < kBearerPrefixLen; ++i) {
    char c = value[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (c != kBearerPrefixLower[i]) return {};
  }
  return value.substr(kBearerPrefixLen);
}

bool constantTimeEquals(absl::string_view a, absl::string_view b) {
  if (a.size() != b.size()) return false;
  uint8_t acc = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    acc |= static_cast<uint8_t>(a[i] ^ b[i]);
  }
  return acc == 0;
}

bool base64UrlDecode(absl::string_view in, std::string* out) {
  std::string std_b64;
  std_b64.reserve(in.size() + 4);
  for (char c : in) {
    if (c == '-') {
      std_b64.push_back('+');
    } else if (c == '_') {
      std_b64.push_back('/');
    } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '+' || c == '/') {
      std_b64.push_back(c);
    } else {
      return false;
    }
  }
  while (std_b64.size() % 4 != 0) std_b64.push_back('=');
  return absl::Base64Unescape(std_b64, out);
}

std::string hmacSha256(absl::string_view key, absl::string_view data) {
  uint8_t out[EVP_MAX_MD_SIZE];
  unsigned out_len = 0;
  const auto* res = HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
                         reinterpret_cast<const uint8_t*>(data.data()), data.size(), out, &out_len);
  if (res == nullptr) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(out), out_len);
}

bool ExtractEpochSeconds(const rapidjson::Value& val, int64_t* out) {
  if (val.IsInt64()) {
    *out = val.GetInt64();
    return true;
  }
  if (val.IsUint64()) {
    *out = static_cast<int64_t>(val.GetUint64());
    return true;
  }
  if (val.IsDouble()) {
    *out = static_cast<int64_t>(val.GetDouble());
    return true;
  }
  return false;
}

bool AudienceMatches(const rapidjson::Value& aud, std::string_view expected) {
  if (aud.IsString()) {
    return absl::string_view(aud.GetString(), aud.GetStringLength()) == expected;
  }
  if (aud.IsArray()) {
    for (const auto& v : aud.GetArray()) {
      if (v.IsString() && absl::string_view(v.GetString(), v.GetStringLength()) == expected) {
        return true;
      }
    }
  }
  return false;
}

::grpc::Status verifyHs256Jwt(absl::string_view token, const std::string& signing_key) {
  if (signing_key.empty()) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: HS256 disabled");
  }
  std::vector<absl::string_view> parts = absl::StrSplit(token, '.');
  if (parts.size() != 3) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: malformed JWT");
  }
  std::string header_json;
  if (!base64UrlDecode(parts[0], &header_json)) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: bad header b64");
  }
  rapidjson::Document header;
  if (header.Parse(header_json.c_str()).HasParseError() || !header.IsObject() ||
      !header.HasMember("alg") || !header["alg"].IsString() ||
      std::strcmp(header["alg"].GetString(), "HS256") != 0) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: unsupported JWT alg (HS256 only)");
  }

  std::string signing_input = absl::StrCat(parts[0], ".", parts[1]);
  std::string computed_mac = hmacSha256(signing_key, signing_input);
  if (computed_mac.empty()) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: HMAC compute failed");
  }
  std::string signature;
  if (!base64UrlDecode(parts[2], &signature)) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: bad signature b64");
  }
  if (!constantTimeEquals(signature, computed_mac)) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: signature mismatch");
  }

  std::string payload_json;
  if (!base64UrlDecode(parts[1], &payload_json)) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: bad payload b64");
  }
  rapidjson::Document payload;
  if (payload.Parse(payload_json.c_str()).HasParseError() || !payload.IsObject()) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: payload not a JSON object");
  }
  if (!payload.HasMember("aud") || !AudienceMatches(payload["aud"], kExpectedHs256Audience)) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: wrong audience (expected vizier)");
  }
  if (!payload.HasMember("iss") || !payload["iss"].IsString() ||
      std::strcmp(payload["iss"].GetString(), kExpectedHs256Issuer) != 0) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: wrong iss (expected PL)");
  }
  if (!payload.HasMember("Scopes") || !payload["Scopes"].IsString()) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: missing Scopes claim");
  }
  bool has_service_scope = false;
  for (absl::string_view scope : absl::StrSplit(payload["Scopes"].GetString(), ',')) {
    if (scope == kServiceScope) {
      has_service_scope = true;
      break;
    }
  }
  if (!has_service_scope) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: token lacks the service scope");
  }
  int64_t exp_secs = 0;
  if (!payload.HasMember("exp") || !ExtractEpochSeconds(payload["exp"], &exp_secs)) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: invalid exp claim");
  }
  const auto now_secs = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
  if (now_secs >= exp_secs) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: token expired");
  }
  return ::grpc::Status::OK;
}

struct ParsedJwk {
  std::string kid;
  int key_type = 0;  // EVP_PKEY_RSA or EVP_PKEY_EC
  bssl::UniquePtr<EVP_PKEY> pkey;
};

std::vector<ParsedJwk> ParseJwksDocument(const std::string& json_str) {
  std::vector<ParsedJwk> parsed_keys;
  rapidjson::Document doc;
  if (doc.Parse(json_str.c_str()).HasParseError() || !doc.IsObject() || !doc.HasMember("keys") ||
      !doc["keys"].IsArray()) {
    return parsed_keys;
  }

  for (const auto& entry : doc["keys"].GetArray()) {
    if (!entry.IsObject() || !entry.HasMember("kty") || !entry["kty"].IsString()) {
      continue;
    }
    if (entry.HasMember("use") && entry["use"].IsString() &&
        std::strcmp(entry["use"].GetString(), "sig") != 0) {
      continue;
    }
    std::string kid;
    if (entry.HasMember("kid") && entry["kid"].IsString()) {
      kid = entry["kid"].GetString();
    }
    const absl::string_view kty(entry["kty"].GetString(), entry["kty"].GetStringLength());

    if (kty == "RSA") {
      if (entry.HasMember("alg") && entry["alg"].IsString() &&
          std::strcmp(entry["alg"].GetString(), "RS256") != 0) {
        continue;
      }
      if (!entry.HasMember("n") || !entry["n"].IsString() || !entry.HasMember("e") ||
          !entry["e"].IsString()) {
        continue;
      }
      std::string n_bytes;
      std::string e_bytes;
      if (!base64UrlDecode(entry["n"].GetString(), &n_bytes) ||
          !base64UrlDecode(entry["e"].GetString(), &e_bytes) || n_bytes.empty() ||
          e_bytes.empty()) {
        continue;
      }
      bssl::UniquePtr<BIGNUM> n(
          BN_bin2bn(reinterpret_cast<const uint8_t*>(n_bytes.data()), n_bytes.size(), nullptr));
      bssl::UniquePtr<BIGNUM> e(
          BN_bin2bn(reinterpret_cast<const uint8_t*>(e_bytes.data()), e_bytes.size(), nullptr));
      bssl::UniquePtr<RSA> rsa(RSA_new());
      if (!n || !e || !rsa || RSA_set0_key(rsa.get(), n.get(), e.get(), nullptr) != 1) {
        continue;
      }
      n.release();
      e.release();
      bssl::UniquePtr<EVP_PKEY> pkey(EVP_PKEY_new());
      if (!pkey || EVP_PKEY_assign_RSA(pkey.get(), rsa.get()) != 1) {
        continue;
      }
      rsa.release();
      parsed_keys.push_back(ParsedJwk{std::move(kid), EVP_PKEY_RSA, std::move(pkey)});
    } else if (kty == "EC") {
      if (entry.HasMember("alg") && entry["alg"].IsString() &&
          std::strcmp(entry["alg"].GetString(), "ES256") != 0) {
        continue;
      }
      if (!entry.HasMember("crv") || !entry["crv"].IsString() ||
          std::strcmp(entry["crv"].GetString(), "P-256") != 0 || !entry.HasMember("x") ||
          !entry["x"].IsString() || !entry.HasMember("y") || !entry["y"].IsString()) {
        continue;
      }
      std::string x_bytes;
      std::string y_bytes;
      if (!base64UrlDecode(entry["x"].GetString(), &x_bytes) ||
          !base64UrlDecode(entry["y"].GetString(), &y_bytes) || x_bytes.empty() ||
          y_bytes.empty() || x_bytes.size() > 32 || y_bytes.size() > 32) {
        continue;
      }
      bssl::UniquePtr<BIGNUM> x(
          BN_bin2bn(reinterpret_cast<const uint8_t*>(x_bytes.data()), x_bytes.size(), nullptr));
      bssl::UniquePtr<BIGNUM> y(
          BN_bin2bn(reinterpret_cast<const uint8_t*>(y_bytes.data()), y_bytes.size(), nullptr));
      bssl::UniquePtr<EC_KEY> ec(EC_KEY_new_by_curve_name(NID_X9_62_prime256v1));
      if (!x || !y || !ec ||
          EC_KEY_set_public_key_affine_coordinates(ec.get(), x.get(), y.get()) != 1) {
        continue;
      }
      bssl::UniquePtr<EVP_PKEY> pkey(EVP_PKEY_new());
      if (!pkey || EVP_PKEY_assign_EC_KEY(pkey.get(), ec.get()) != 1) {
        continue;
      }
      ec.release();
      parsed_keys.push_back(ParsedJwk{std::move(kid), EVP_PKEY_EC, std::move(pkey)});
    }
  }
  return parsed_keys;
}

bool VerifySignatureWithKey(EVP_PKEY* pkey, absl::string_view signing_input,
                            absl::string_view der_sig) {
  bssl::UniquePtr<EVP_MD_CTX> md_ctx(EVP_MD_CTX_new());
  if (!md_ctx) {
    return false;
  }
  return EVP_DigestVerifyInit(md_ctx.get(), nullptr, EVP_sha256(), nullptr, pkey) == 1 &&
         EVP_DigestVerifyUpdate(md_ctx.get(), signing_input.data(), signing_input.size()) == 1 &&
         EVP_DigestVerifyFinal(md_ctx.get(), reinterpret_cast<const uint8_t*>(der_sig.data()),
                               der_sig.size()) == 1;
}

std::unique_ptr<carnot::planner::CompilerState> BuildDirectQueryCompilerState(
    carnot::EngineState* engine_state, const ::px::api::vizierpb::ExecuteScriptRequest* request,
    types::Time64NSValue time_now, int64_t max_output_rows) {
  std::unique_ptr<carnot::planpb::OTelEndpointConfig> otel_endpoint_config;
  std::unique_ptr<carnot::planner::PluginConfig> plugin_config;

  if (request->has_configs() && request->configs().has_otel_endpoint_config() &&
      !request->configs().otel_endpoint_config().url().empty()) {
    const auto& req_otel = request->configs().otel_endpoint_config();
    otel_endpoint_config = std::make_unique<carnot::planpb::OTelEndpointConfig>();
    otel_endpoint_config->set_url(req_otel.url());
    otel_endpoint_config->set_insecure(req_otel.insecure());
    otel_endpoint_config->set_timeout(req_otel.timeout());
    for (const auto& [k, v] : req_otel.headers()) {
      (*otel_endpoint_config->mutable_headers())[k] = v;
    }
    plugin_config = std::make_unique<carnot::planner::PluginConfig>();
    if (request->configs().has_plugin_config()) {
      plugin_config->start_time_ns = request->configs().plugin_config().start_time_ns();
      plugin_config->end_time_ns = request->configs().plugin_config().end_time_ns();
    } else {
      plugin_config->start_time_ns = time_now.val;
      plugin_config->end_time_ns = time_now.val;
    }
  } else if (!FLAGS_standalone_otel_endpoint.empty()) {
    otel_endpoint_config = std::make_unique<carnot::planpb::OTelEndpointConfig>();
    otel_endpoint_config->set_url(FLAGS_standalone_otel_endpoint);
    otel_endpoint_config->set_insecure(FLAGS_standalone_otel_insecure);
    plugin_config = std::make_unique<carnot::planner::PluginConfig>();
    plugin_config->start_time_ns = time_now.val;
    plugin_config->end_time_ns = time_now.val;
  }

  auto base_compiler_state = engine_state->CreateLocalExecutionCompilerState(time_now);
  auto rel_map =
      std::make_unique<carnot::planner::RelationMap>(*base_compiler_state->relation_map());
  return std::make_unique<carnot::planner::CompilerState>(
      std::move(rel_map), carnot::planner::SensitiveColumnMap{},
      base_compiler_state->registry_info(), time_now, max_output_rows,
      base_compiler_state->result_address(), base_compiler_state->result_ssl_targetname(),
      base_compiler_state->redaction_options(), std::move(otel_endpoint_config),
      std::move(plugin_config), base_compiler_state->debug_info());
}

}  // namespace

struct DirectQueryAuthenticator::Impl {
  explicit Impl(DirectQueryOptions opts)
      : jwt_signing_key_(std::move(opts.jwt_signing_key)),
        jwks_file_(std::move(opts.jwks_file)),
        inline_jwks_json_(std::move(opts.jwks_json)),
        expected_audience_(std::move(opts.expected_audience)) {
    for (auto& sub : opts.allowed_subjects) {
      absl::string_view trimmed = absl::StripAsciiWhitespace(sub);
      if (!trimmed.empty()) {
        allowed_subjects_.emplace(trimmed);
      }
    }
    if (!inline_jwks_json_.empty()) {
      cached_keys_ =
          std::make_shared<const std::vector<ParsedJwk>>(ParseJwksDocument(inline_jwks_json_));
    }
  }

  std::shared_ptr<const std::vector<ParsedJwk>> GetOrReloadKeys() const {
    absl::MutexLock lock(&jwks_mu_);
    if (!inline_jwks_json_.empty() || jwks_file_.empty()) {
      return cached_keys_;
    }
    struct stat st {};
    if (::stat(jwks_file_.c_str(), &st) != 0) {
      return cached_keys_;
    }
    if (!has_file_stat_ || st.st_mtim.tv_sec != last_mtime_sec_ ||
        st.st_mtim.tv_nsec != last_mtime_nsec_ || st.st_ino != last_ino_ ||
        st.st_size != last_size_) {
      std::ifstream ifs(jwks_file_, std::ios::binary);
      if (ifs.good()) {
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
        cached_keys_ = std::make_shared<const std::vector<ParsedJwk>>(ParseJwksDocument(content));
        has_file_stat_ = true;
        last_mtime_sec_ = st.st_mtim.tv_sec;
        last_mtime_nsec_ = st.st_mtim.tv_nsec;
        last_ino_ = st.st_ino;
        last_size_ = st.st_size;
      }
    }
    return cached_keys_;
  }

  ::grpc::Status VerifyJwksJwt(absl::string_view alg, absl::string_view kid,
                               absl::string_view header_b64, absl::string_view payload_b64,
                               absl::string_view sig_b64) const {
    if (allowed_subjects_.empty() || expected_audience_.empty()) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                            "direct-query: JWKS allowed_subjects not configured");
    }

    std::string raw_sig;
    if (!base64UrlDecode(sig_b64, &raw_sig) || raw_sig.empty()) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: bad signature b64");
    }

    std::string der_sig;
    int expected_key_type = 0;
    if (alg == "ES256") {
      expected_key_type = EVP_PKEY_EC;
      if (raw_sig.size() != 64) {
        return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                              "direct-query: ES256 signature must be 64 bytes (R || S)");
      }
      bssl::UniquePtr<BIGNUM> r(
          BN_bin2bn(reinterpret_cast<const uint8_t*>(raw_sig.data()), 32, nullptr));
      bssl::UniquePtr<BIGNUM> s(
          BN_bin2bn(reinterpret_cast<const uint8_t*>(raw_sig.data() + 32), 32, nullptr));
      bssl::UniquePtr<ECDSA_SIG> ecdsa_sig(ECDSA_SIG_new());
      if (!r || !s || BN_is_zero(r.get()) || BN_is_zero(s.get()) || !ecdsa_sig ||
          ECDSA_SIG_set0(ecdsa_sig.get(), r.get(), s.get()) != 1) {
        return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                              "direct-query: invalid ES256 signature");
      }
      r.release();
      s.release();
      uint8_t* der_buf = nullptr;
      const int der_len = i2d_ECDSA_SIG(ecdsa_sig.get(), &der_buf);
      if (der_len <= 0 || der_buf == nullptr) {
        return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                              "direct-query: ES256 DER encoding failed");
      }
      DEFER(OPENSSL_free(der_buf));
      der_sig.assign(reinterpret_cast<const char*>(der_buf), static_cast<size_t>(der_len));
    } else {
      expected_key_type = EVP_PKEY_RSA;
      der_sig = std::move(raw_sig);
    }

    const std::string signing_input = absl::StrCat(header_b64, ".", payload_b64);
    auto try_verify = [&](const std::vector<ParsedJwk>& keys, bool* matched_kid) -> bool {
      for (const auto& k : keys) {
        if (k.key_type != expected_key_type) {
          continue;
        }
        if (!kid.empty()) {
          if (k.kid != kid) {
            continue;
          }
          *matched_kid = true;
        }
        if (VerifySignatureWithKey(k.pkey.get(), signing_input, der_sig)) {
          return true;
        }
      }
      return false;
    };

    auto keys = GetOrReloadKeys();
    bool matched_kid = false;
    bool verified = keys != nullptr && try_verify(*keys, &matched_kid);
    if (!verified && !kid.empty() && !matched_kid && !jwks_file_.empty()) {
      auto refreshed = GetOrReloadKeys();
      if (refreshed != nullptr && refreshed != keys) {
        verified = try_verify(*refreshed, &matched_kid);
      }
    }
    if (!verified) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                            "direct-query: JWKS signature verification failed");
    }

    std::string payload_json;
    if (!base64UrlDecode(payload_b64, &payload_json)) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: bad payload b64");
    }
    rapidjson::Document payload;
    if (payload.Parse(payload_json.c_str()).HasParseError() || !payload.IsObject()) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                            "direct-query: payload not a JSON object");
    }

    const auto now_secs = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
    int64_t exp_secs = 0;
    if (!payload.HasMember("exp") || !ExtractEpochSeconds(payload["exp"], &exp_secs)) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: invalid exp claim");
    }
    if (now_secs >= exp_secs + kJwksClockSkewLeewaySecs) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: token expired");
    }

    if (payload.HasMember("nbf")) {
      int64_t nbf_secs = 0;
      if (!ExtractEpochSeconds(payload["nbf"], &nbf_secs) ||
          now_secs + kJwksClockSkewLeewaySecs < nbf_secs) {
        return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                              "direct-query: token not yet valid");
      }
    }

    if (!payload.HasMember("aud") || !AudienceMatches(payload["aud"], expected_audience_)) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: wrong audience");
    }

    if (!payload.HasMember("sub") || !payload["sub"].IsString()) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: missing sub claim");
    }
    const absl::string_view sub(payload["sub"].GetString(), payload["sub"].GetStringLength());
    if (!allowed_subjects_.contains(sub)) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                            "direct-query: subject not allowed");
    }

    return ::grpc::Status::OK;
  }

  ::grpc::Status AuthenticateToken(absl::string_view token) const {
    if (token.empty()) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: empty token");
    }
    std::vector<absl::string_view> parts = absl::StrSplit(token, '.');
    if (parts.size() != 3 || parts[0].empty() || parts[1].empty() || parts[2].empty()) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: malformed JWT");
    }
    std::string header_json;
    if (!base64UrlDecode(parts[0], &header_json)) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: bad header b64");
    }
    rapidjson::Document header;
    if (header.Parse(header_json.c_str()).HasParseError() || !header.IsObject() ||
        !header.HasMember("alg") || !header["alg"].IsString()) {
      return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: missing alg");
    }
    const absl::string_view alg(header["alg"].GetString(), header["alg"].GetStringLength());
    std::string kid;
    if (header.HasMember("kid") && header["kid"].IsString()) {
      kid.assign(header["kid"].GetString(), header["kid"].GetStringLength());
    }

    if (alg == "HS256") {
      return verifyHs256Jwt(token, jwt_signing_key_);
    }
    if (alg == "RS256" || alg == "ES256") {
      return VerifyJwksJwt(alg, kid, parts[0], parts[1], parts[2]);
    }
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: unsupported JWT alg");
  }

  std::string jwt_signing_key_;
  std::string jwks_file_;
  std::string inline_jwks_json_;
  std::string expected_audience_;
  absl::flat_hash_set<std::string> allowed_subjects_;

  mutable absl::Mutex jwks_mu_;
  mutable bool has_file_stat_ = false;
  mutable time_t last_mtime_sec_ = 0;
  mutable int64_t last_mtime_nsec_ = 0;
  mutable ino_t last_ino_ = 0;
  mutable off_t last_size_ = 0;
  mutable std::shared_ptr<const std::vector<ParsedJwk>> cached_keys_;
};

DirectQueryAuthenticator::DirectQueryAuthenticator(DirectQueryOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

DirectQueryAuthenticator::~DirectQueryAuthenticator() = default;

::grpc::Status DirectQueryAuthenticator::AuthenticateToken(std::string_view token) const {
  auto status = impl_->AuthenticateToken(token);
  if (!status.ok()) {
    VLOG(1) << status.error_message();
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: invalid bearer token");
  }
  return ::grpc::Status::OK;
}

::grpc::Status DirectQueryAuthenticator::Authenticate(::grpc::ServerContext* ctx) const {
  if (ctx == nullptr) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED, "direct-query: null context");
  }
  const auto& md = ctx->client_metadata();
  auto it = md.find("authorization");
  if (it == md.end()) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: missing authorization metadata");
  }
  absl::string_view raw(it->second.data(), it->second.size());
  absl::string_view token = stripBearerPrefix(raw);
  if (token.empty()) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: authorization is not a Bearer token");
  }
  return AuthenticateToken(token);
}

::grpc::Status AuthenticateRequest(::grpc::ServerContext* ctx, const std::string& jwt_signing_key) {
  if (jwt_signing_key.empty()) {
    return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                          "direct-query: signing key not configured");
  }
  DirectQueryOptions opts;
  opts.jwt_signing_key = jwt_signing_key;
  DirectQueryAuthenticator auth(std::move(opts));
  return auth.Authenticate(ctx);
}

DirectQueryServer::DirectQueryServer(carnot::Carnot* carnot, carnot::EngineState* engine_state,
                                     carnot::exec::LocalGRPCResultSinkServer* result_server,
                                     std::string jwt_signing_key)
    : DirectQueryServer(carnot, engine_state, result_server,
                        DirectQueryOptions{.jwt_signing_key = std::move(jwt_signing_key)}) {}

DirectQueryServer::DirectQueryServer(carnot::Carnot* carnot, carnot::EngineState* engine_state,
                                     carnot::exec::LocalGRPCResultSinkServer* result_server,
                                     DirectQueryOptions options)
    : carnot_(carnot),
      engine_state_(engine_state),
      result_server_(result_server),
      options_(options),
      authenticator_(std::move(options)),
      requests_total_(prometheus::BuildCounter()
                          .Name("pem_direct_query_requests_total")
                          .Help("Total number of direct-query ExecuteScript RPCs received by PEM.")
                          .Register(GetMetricsRegistry())
                          .Add({})),
      rejected_total_(
          prometheus::BuildCounter()
              .Name("pem_direct_query_rejected_total")
              .Help("Total number of direct-query ExecuteScript RPCs rejected due to memory "
                    "limits.")
              .Register(GetMetricsRegistry())
              .Add({})),
      active_rpcs_(prometheus::BuildGauge()
                       .Name("pem_direct_query_active_rpcs")
                       .Help("Number of direct-query ExecuteScript RPCs currently in flight.")
                       .Register(GetMetricsRegistry())
                       .Add({})),
      inproc_channels_created_total_(
          prometheus::BuildCounter()
              .Name("pem_direct_query_inproc_channels_created_total")
              .Help("Total number of in-process ResultSink channels created for direct-query.")
              .Register(GetMetricsRegistry())
              .Add({})) {
  SyncInprocChannelMetric();
}

void DirectQueryServer::SyncInprocChannelMetric() {
  if (result_server_ == nullptr) {
    return;
  }
  const uint64_t current = result_server_->inproc_channels_created();
  if (current > last_synced_inproc_channels_) {
    inproc_channels_created_total_.Increment(
        static_cast<double>(current - last_synced_inproc_channels_));
    last_synced_inproc_channels_ = current;
  }
}

::grpc::Status DirectQueryServer::HealthCheck(
    ::grpc::ServerContext* context, const ::px::api::vizierpb::HealthCheckRequest*,
    ::grpc::ServerWriter<::px::api::vizierpb::HealthCheckResponse>* writer) {
  if (auto s = authenticator_.Authenticate(context); !s.ok()) {
    return s;
  }
  if (options_.ready_fn && !options_.ready_fn()) {
    return ::grpc::Status(::grpc::StatusCode::UNAVAILABLE, "direct-query: PEM not ready");
  }
  ::px::api::vizierpb::HealthCheckResponse resp;
  resp.mutable_status()->set_code(0);
  writer->Write(resp);
  return ::grpc::Status::OK;
}

::grpc::Status DirectQueryServer::ExecuteScript(
    ::grpc::ServerContext* context, const ::px::api::vizierpb::ExecuteScriptRequest* request,
    ::grpc::ServerWriter<::px::api::vizierpb::ExecuteScriptResponse>* writer) {
  requests_total_.Increment();
  active_rpcs_.Increment();
  DEFER(active_rpcs_.Decrement());
  SyncInprocChannelMetric();

  if (auto s = authenticator_.Authenticate(context); !s.ok()) {
    return s;
  }
  if (request->mutation() &&
      (!options_.allow_mutations || options_.tracepoint_manager == nullptr)) {
    return ::grpc::Status(::grpc::StatusCode::UNIMPLEMENTED,
                          "direct-query: mutations out of scope (#29)");
  }
  if (carnot_ == nullptr || engine_state_ == nullptr || result_server_ == nullptr) {
    return ::grpc::Status(::grpc::StatusCode::FAILED_PRECONDITION,
                          "direct-query: server not wired with a live Carnot");
  }

  const double limit_ratio = options_.memory_limit_ratio >= 0.0
                                 ? options_.memory_limit_ratio
                                 : FLAGS_agent_query_memory_limit_ratio;
  const int64_t max_rss_mb =
      options_.max_rss_mb >= 0 ? options_.max_rss_mb : FLAGS_agent_query_max_rss_mb;
  std::function<void()> release_fn = options_.release_free_memory_fn
                                         ? options_.release_free_memory_fn
                                         : []() { ::px::ReleaseFreeMemory(); };
  auto check_memory = [&]() -> Status {
    return CheckAgentQueryMemoryAdmission(options_.memory_sample_fn, limit_ratio, max_rss_mb,
                                          release_fn);
  };
  if (Status mem_s = check_memory(); !mem_s.ok()) {
    rejected_total_.Increment();
    return ::grpc::Status(::grpc::StatusCode::RESOURCE_EXHAUSTED, mem_s.msg());
  }
  DEFER(release_fn());

  const auto query_id = sole::uuid4();
  const std::string query_id_str = query_id.str();
  const auto time_now = ::px::CurrentTimeNS();
  const int64_t max_output_rows = ParseMaxOutputRowsPerTable(request->query_str());

  bool had_deployments = false;
  if (request->mutation()) {
    options_.tracepoint_manager->Poll();

    auto trace_compiler_state =
        BuildDirectQueryCompilerState(engine_state_, request, time_now, max_output_rows);
    auto mutations_or = ::px::carnot::planner::compiler::Compiler().CompileTrace(
        request->query_str(), trace_compiler_state.get(), {});
    if (!mutations_or.ok()) {
      return ::grpc::Status(
          ::grpc::StatusCode::INVALID_ARGUMENT,
          absl::Substitute("direct-query: failed to compile trace ($0)", mutations_or.msg()));
    }

    auto mutations = mutations_or.ConsumeValueOrDie();
    const auto& deployments = mutations->Deployments();
    had_deployments = !deployments.empty();

    ::px::api::vizierpb::ExecuteScriptResponse mutation_resp;
    mutation_resp.set_query_id(query_id_str);
    auto* m_info = mutation_resp.mutable_mutation_info();

    bool tracepoints_running = true;
    for (size_t i = 0; i < deployments.size(); ++i) {
      carnot::planner::dynamic_tracing::ir::logical::TracepointDeployment planner_tp;
      auto to_proto_s = deployments[i]->ToProto(&planner_tp);
      if (!to_proto_s.ok()) {
        return ::grpc::Status(::grpc::StatusCode::INTERNAL,
                              "direct-query: failed to serialize tracepoint deployment");
      }

      auto stirling_tp =
          std::make_unique<stirling::dynamic_tracing::ir::logical::TracepointDeployment>();
      ::px::tracepoint::ConvertPlannerTracepointToStirlingTracepoint(planner_tp, stirling_tp.get());
      const std::string tp_name = stirling_tp->name();

      auto tp_info = options_.tracepoint_manager->GetTracepointByName(tp_name);
      if (tp_info.has_value() && tp_info->current_state == statuspb::FAILED_STATE &&
          tp_info->ever_running && tp_info->status.code() == statuspb::INTERNAL) {
        LOG(WARNING) << absl::Substitute(
            "direct-query: removing runtime-failed tracepoint '$0' ($1) before re-registration: $2",
            tp_info->name, tp_info->id.str(), tp_info->status.msg());
        auto rm_s = options_.tracepoint_manager->RemoveLocalTracepoint(tp_info->id);
        LOG_IF(WARNING, !rm_s.ok())
            << absl::Substitute("direct-query: failed to remove tracepoint '$0' ($1): $2",
                                tp_info->name, tp_info->id.str(), rm_s.msg());
        tp_info = options_.tracepoint_manager->GetTracepointByName(tp_name);
      }
      if (!tp_info.has_value() || tp_info->current_state == statuspb::TERMINATED_STATE) {
        const auto tp_id = sole::uuid4();
        std::chrono::seconds ttl(0);
        if (planner_tp.has_ttl() && planner_tp.ttl().seconds() > 0) {
          ttl = std::chrono::seconds(planner_tp.ttl().seconds());
        }
        auto reg_s = options_.tracepoint_manager->RegisterLocalTracepoint(
            tp_id, std::move(stirling_tp), ttl);
        if (!reg_s.ok()) {
          return ::grpc::Status(
              ::grpc::StatusCode::INTERNAL,
              absl::Substitute("direct-query: failed to register tracepoint ($0)", reg_s.msg()));
        }
        options_.tracepoint_manager->Poll();
        tp_info = options_.tracepoint_manager->GetTracepointByName(tp_name);
      }

      if (!tp_info.has_value()) {
        tracepoints_running = false;
        continue;
      }

      auto* m_state = m_info->add_states();
      m_state->set_id(tp_info->id.str());
      m_state->set_name(tp_info->name);
      m_state->set_state(static_cast<::px::api::vizierpb::LifeCycleState>(tp_info->current_state));

      if (tp_info->current_state == statuspb::FAILED_STATE) {
        return ::grpc::Status(::grpc::StatusCode::INTERNAL,
                              absl::Substitute("direct-query: tracepoint '$0' failed ($1)",
                                               tp_info->name, tp_info->status.msg()));
      }
      if (tp_info->current_state != statuspb::RUNNING_STATE) {
        tracepoints_running = false;
      }
    }

    if (had_deployments) {
      if (!tracepoints_running) {
        m_info->mutable_status()->set_code(::grpc::StatusCode::UNAVAILABLE);
        writer->Write(mutation_resp);
        return ::grpc::Status(::grpc::StatusCode::CANCELLED,
                              "direct-query: tracepoints still deploying");
      }
      m_info->mutable_status()->set_code(0);
      writer->Write(mutation_resp);
    }
  }

  auto compiler_state =
      BuildDirectQueryCompilerState(engine_state_, request, time_now, max_output_rows);
  auto plan_or = ::px::carnot::planner::compiler::Compiler().Compile(request->query_str(),
                                                                     compiler_state.get());
  if (!plan_or.ok()) {
    if (request->mutation() && had_deployments &&
        absl::StrContains(plan_or.msg(), "query does not output a result")) {
      return ::grpc::Status::OK;
    }
    auto msg = absl::Substitute("direct-query: PxL compile failed ($0)", plan_or.msg());
    VLOG(1) << msg;
    return ::grpc::Status(::grpc::StatusCode::INVALID_ARGUMENT, msg);
  }
  auto plan = plan_or.ConsumeValueOrDie();
  auto* dest = plan.add_execution_status_destinations();
  dest->set_grpc_address(compiler_state->result_address());
  dest->set_ssl_targetname(compiler_state->result_ssl_targetname());

  std::vector<::px::carnotpb::TransferResultChunkRequest> chunks;
  {
    absl::MutexLock lk(&exec_mu_);
    if (Status mem_s = check_memory(); !mem_s.ok()) {
      rejected_total_.Increment();
      return ::grpc::Status(::grpc::StatusCode::RESOURCE_EXHAUSTED, mem_s.msg());
    }
    result_server_->ResetQueryResults();
    DEFER(result_server_->ResetQueryResults());
    auto exec_s = carnot_->ExecutePlan(plan, query_id);
    if (!exec_s.ok()) {
      auto msg = absl::Substitute("direct-query: PxL execute failed ($0)", exec_s.msg());
      VLOG(1) << msg;
      return ::grpc::Status(::grpc::StatusCode::INTERNAL, msg);
    }
    chunks = result_server_->ConsumeQueryResults();
  }

  EmitSchemaResponses(plan, query_id_str, writer);

  for (auto& chunk : chunks) {
    if (context->IsCancelled()) {
      return ::grpc::Status(::grpc::StatusCode::CANCELLED, "direct-query: client cancelled");
    }
    auto resp = ExecuteScriptResponseFromChunk(chunk, query_id_str);
    chunk.Clear();
    if (!resp.has_value()) {
      continue;
    }
    if (!writer->Write(*resp)) {
      return ::grpc::Status(::grpc::StatusCode::CANCELLED, "direct-query: stream write failed");
    }
  }
  return ::grpc::Status::OK;
}

}  // namespace agent
}  // namespace vizier
}  // namespace px

#else  // PX_PEM_DIRECT_QUERY_DISABLED

namespace px {
namespace vizier {
namespace agent {

struct DirectQueryAuthenticator::Impl {};

DirectQueryAuthenticator::DirectQueryAuthenticator(DirectQueryOptions)
    : impl_(std::make_unique<Impl>()) {}

DirectQueryAuthenticator::~DirectQueryAuthenticator() = default;

::grpc::Status DirectQueryAuthenticator::Authenticate(::grpc::ServerContext*) const {
  return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                        "direct-query: compiled out of this build "
                        "(PX_PEM_DIRECT_QUERY_DISABLED)");
}

::grpc::Status DirectQueryAuthenticator::AuthenticateToken(std::string_view) const {
  return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                        "direct-query: compiled out of this build "
                        "(PX_PEM_DIRECT_QUERY_DISABLED)");
}

DirectQueryServer::DirectQueryServer(carnot::Carnot* carnot, carnot::EngineState* engine_state,
                                     carnot::exec::LocalGRPCResultSinkServer* result_server,
                                     std::string jwt_signing_key)
    : DirectQueryServer(carnot, engine_state, result_server,
                        DirectQueryOptions{.jwt_signing_key = std::move(jwt_signing_key)}) {}

DirectQueryServer::DirectQueryServer(carnot::Carnot* carnot, carnot::EngineState* engine_state,
                                     carnot::exec::LocalGRPCResultSinkServer* result_server,
                                     DirectQueryOptions options)
    : carnot_(carnot),
      engine_state_(engine_state),
      result_server_(result_server),
      options_(options),
      authenticator_(std::move(options)),
      requests_total_(prometheus::BuildCounter()
                          .Name("pem_direct_query_requests_total")
                          .Help("Total number of direct-query ExecuteScript RPCs received by PEM.")
                          .Register(GetMetricsRegistry())
                          .Add({})),
      rejected_total_(
          prometheus::BuildCounter()
              .Name("pem_direct_query_rejected_total")
              .Help("Total number of direct-query ExecuteScript RPCs rejected due to memory "
                    "limits.")
              .Register(GetMetricsRegistry())
              .Add({})),
      active_rpcs_(prometheus::BuildGauge()
                       .Name("pem_direct_query_active_rpcs")
                       .Help("Number of direct-query ExecuteScript RPCs currently in flight.")
                       .Register(GetMetricsRegistry())
                       .Add({})),
      inproc_channels_created_total_(
          prometheus::BuildCounter()
              .Name("pem_direct_query_inproc_channels_created_total")
              .Help("Total number of in-process ResultSink channels created for direct-query.")
              .Register(GetMetricsRegistry())
              .Add({})) {}

void DirectQueryServer::SyncInprocChannelMetric() {}

::grpc::Status AuthenticateRequest(::grpc::ServerContext*, const std::string&) {
  return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                        "direct-query: compiled out of this build "
                        "(PX_PEM_DIRECT_QUERY_DISABLED)");
}

::grpc::Status DirectQueryServer::HealthCheck(
    ::grpc::ServerContext*, const ::px::api::vizierpb::HealthCheckRequest*,
    ::grpc::ServerWriter<::px::api::vizierpb::HealthCheckResponse>*) {
  return ::grpc::Status(::grpc::StatusCode::UNAUTHENTICATED,
                        "direct-query: compiled out of this build "
                        "(PX_PEM_DIRECT_QUERY_DISABLED)");
}

::grpc::Status DirectQueryServer::ExecuteScript(
    ::grpc::ServerContext*, const ::px::api::vizierpb::ExecuteScriptRequest*,
    ::grpc::ServerWriter<::px::api::vizierpb::ExecuteScriptResponse>*) {
  (void)carnot_;
  (void)engine_state_;
  (void)result_server_;
  (void)options_;
  (void)authenticator_;
  (void)requests_total_;
  (void)rejected_total_;
  (void)active_rpcs_;
  (void)inproc_channels_created_total_;
  (void)last_synced_inproc_channels_;
  SyncInprocChannelMetric();
  return ::grpc::Status(::grpc::StatusCode::UNIMPLEMENTED,
                        "direct-query: compiled out of this build "
                        "(PX_PEM_DIRECT_QUERY_DISABLED)");
}

}  // namespace agent
}  // namespace vizier
}  // namespace px

#endif  // PX_PEM_DIRECT_QUERY_DISABLED
