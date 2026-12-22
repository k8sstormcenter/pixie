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

#include "src/vizier/services/agent/shared/manager/ssl.h"

#include <openssl/asn1.h>
#include <openssl/base.h>
#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/nid.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdlib>

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include "src/common/base/base.h"

DECLARE_bool(standalone_pem);

DEFINE_bool(disable_SSL, gflags::BoolFromEnv("PL_DISABLE_SSL", false), "Disable GRPC SSL");

DEFINE_string(client_tls_cert,
              gflags::StringFromEnv("PL_CLIENT_TLS_CERT", "../../services/certs/client.crt"),
              "The GRPC client TLS cert");

DEFINE_string(client_tls_key,
              gflags::StringFromEnv("PL_CLIENT_TLS_KEY", "../../services/certs/client.key"),
              "The GRPC client TLS key");

DEFINE_string(tls_ca_crt, gflags::StringFromEnv("PL_TLS_CA_CERT", "../../services/certs/ca.crt"),
              "The GRPC CA cert");

namespace px {
namespace vizier {
namespace agent {

namespace {

bool IsReadableFile(const std::string& path) {
  if (path.empty()) {
    return false;
  }
  std::error_code ec;
  if (!std::filesystem::exists(path, ec) || ec || std::filesystem::is_directory(path, ec)) {
    return false;
  }
  std::ifstream ifs(path);
  return ifs.good();
}

std::string ReadBioToString(BIO* bio) {
  const size_t pending = BIO_pending(bio);
  if (pending == 0) {
    return {};
  }
  std::string out(pending, '\0');
  const int n = BIO_read(bio, out.data(), static_cast<int>(pending));
  if (n <= 0) {
    return {};
  }
  out.resize(static_cast<size_t>(n));
  return out;
}

}  // namespace

using px::event::NATSTLSConfig;

bool SSL::Enabled() { return !FLAGS_disable_SSL; }

bool SSL::HasConfiguredCerts() {
  return IsReadableFile(FLAGS_tls_ca_crt) && IsReadableFile(FLAGS_client_tls_cert) &&
         IsReadableFile(FLAGS_client_tls_key);
}

std::shared_ptr<grpc::ServerCredentials> SSL::EphemeralSelfSignedServerCreds() {
  bssl::UniquePtr<EC_KEY> ec_key(EC_KEY_new_by_curve_name(NID_X9_62_prime256v1));
  if (ec_key == nullptr || EC_KEY_generate_key(ec_key.get()) != 1) {
    LOG(ERROR) << "Failed to generate ephemeral ECDSA P-256 key";
    return nullptr;
  }

  bssl::UniquePtr<EVP_PKEY> pkey(EVP_PKEY_new());
  if (pkey == nullptr || EVP_PKEY_assign_EC_KEY(pkey.get(), ec_key.get()) != 1) {
    LOG(ERROR) << "Failed to assign ephemeral ECDSA P-256 key to EVP_PKEY";
    return nullptr;
  }
  ec_key.release();

  bssl::UniquePtr<X509> x509(X509_new());
  if (x509 == nullptr || X509_set_version(x509.get(), 2) != 1 ||
      ASN1_INTEGER_set(X509_get_serialNumber(x509.get()), 1) != 1 ||
      X509_gmtime_adj(X509_getm_notBefore(x509.get()), -3600L) == nullptr ||
      X509_gmtime_adj(X509_getm_notAfter(x509.get()), 315360000L) == nullptr ||
      X509_set_pubkey(x509.get(), pkey.get()) != 1) {
    LOG(ERROR) << "Failed to initialize ephemeral self-signed X509 certificate";
    return nullptr;
  }

  X509_NAME* subject_name = X509_get_subject_name(x509.get());
  constexpr char kCommonName[] = "pixie-pem-direct";
  if (subject_name == nullptr ||
      X509_NAME_add_entry_by_txt(subject_name, "CN", MBSTRING_ASC,
                                 reinterpret_cast<const unsigned char*>(kCommonName), -1, -1,
                                 0) != 1 ||
      X509_set_issuer_name(x509.get(), subject_name) != 1) {
    LOG(ERROR) << "Failed to set subject/issuer on ephemeral self-signed X509 certificate";
    return nullptr;
  }

  std::string san_value = "DNS:localhost,IP:127.0.0.1";
  if (const char* host_ip = std::getenv("PL_HOST_IP"); host_ip != nullptr && host_ip[0] != '\0') {
    std::string hip(host_ip);
    if (hip != "127.0.0.1") {
      san_value += ",IP:" + hip;
    }
  }
  X509V3_CTX v3_ctx;
  X509V3_set_ctx_nodb(&v3_ctx);
  X509V3_set_ctx(&v3_ctx, x509.get(), x509.get(), nullptr, nullptr, 0);
  bssl::UniquePtr<X509_EXTENSION> san_ext(
      X509V3_EXT_nconf_nid(nullptr, &v3_ctx, NID_subject_alt_name, san_value.c_str()));
  if (san_ext != nullptr) {
    X509_add_ext(x509.get(), san_ext.get(), -1);
  }

  if (X509_sign(x509.get(), pkey.get(), EVP_sha256()) <= 0) {
    LOG(ERROR) << "Failed to sign ephemeral self-signed X509 certificate";
    return nullptr;
  }

  bssl::UniquePtr<BIO> key_bio(BIO_new(BIO_s_mem()));
  bssl::UniquePtr<BIO> cert_bio(BIO_new(BIO_s_mem()));
  if (key_bio == nullptr || cert_bio == nullptr ||
      PEM_write_bio_PrivateKey(key_bio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr) !=
          1 ||
      PEM_write_bio_X509(cert_bio.get(), x509.get()) != 1) {
    LOG(ERROR) << "Failed to encode ephemeral self-signed TLS credentials to PEM";
    return nullptr;
  }

  std::string pem_key = ReadBioToString(key_bio.get());
  std::string pem_cert = ReadBioToString(cert_bio.get());
  if (pem_key.empty() || pem_cert.empty()) {
    LOG(ERROR) << "Encoded ephemeral self-signed TLS PEM credentials are empty";
    return nullptr;
  }

  grpc::SslServerCredentialsOptions ssl_opts(GRPC_SSL_DONT_REQUEST_CLIENT_CERTIFICATE);
  ssl_opts.pem_key_cert_pairs.push_back({std::move(pem_key), std::move(pem_cert)});
  return grpc::SslServerCredentials(ssl_opts);
}

std::shared_ptr<grpc::ServerCredentials> SSL::DirectQueryServerCreds() {
  if (!SSL::Enabled()) {
    return grpc::InsecureServerCredentials();
  }
  if (SSL::HasConfiguredCerts()) {
    return SSL::DefaultGRPCServerCreds();
  }
  return SSL::EphemeralSelfSignedServerCreds();
}

grpc::SslCredentialsOptions SSL::DefaultGRPCClientCredsOpts() {
  grpc::SslCredentialsOptions ssl_opts;
  ssl_opts.pem_root_certs = px::FileContentsOrDie(FLAGS_tls_ca_crt);
  ssl_opts.pem_cert_chain = px::FileContentsOrDie(FLAGS_client_tls_cert);
  ssl_opts.pem_private_key = px::FileContentsOrDie(FLAGS_client_tls_key);
  return ssl_opts;
}

std::shared_ptr<grpc::ChannelCredentials> SSL::DefaultGRPCClientCreds() {
  if (!SSL::Enabled() || (FLAGS_standalone_pem && !SSL::HasConfiguredCerts())) {
    return grpc::InsecureChannelCredentials();
  }
  return grpc::SslCredentials(SSL::DefaultGRPCClientCredsOpts());
}

std::unique_ptr<NATSTLSConfig> SSL::DefaultNATSCreds() {
  auto tls_config = std::make_unique<NATSTLSConfig>();
  if (!SSL::Enabled()) {
    return tls_config;
  }
  tls_config->ca_cert = FLAGS_tls_ca_crt;
  tls_config->tls_cert = FLAGS_client_tls_cert;
  tls_config->tls_key = FLAGS_client_tls_key;
  return tls_config;
}

std::shared_ptr<grpc::ServerCredentials> SSL::DefaultGRPCServerCreds() {
  if (!SSL::Enabled()) {
    return grpc::InsecureServerCredentials();
  }
  grpc::SslServerCredentialsOptions ssl_opts;
  ssl_opts.pem_root_certs = px::FileContentsOrDie(FLAGS_tls_ca_crt);
  auto pem_key = px::FileContentsOrDie(FLAGS_client_tls_key);
  auto pem_cert = px::FileContentsOrDie(FLAGS_client_tls_cert);
  ssl_opts.pem_key_cert_pairs.push_back({pem_key, pem_cert});
  return grpc::SslServerCredentials(ssl_opts);
}

}  // namespace agent
}  // namespace vizier
}  // namespace px
