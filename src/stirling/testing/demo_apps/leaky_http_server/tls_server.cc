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
#include <openssl/ssl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace {

volatile sig_atomic_t g_stop_requested = 0;
void HandleStopSignal(int /*sig*/) { g_stop_requested = 1; }

int SSLWriteAll(SSL* ssl, const std::string& data) {
  size_t offset = 0;
  while (offset < data.size()) {
    int n = SSL_write(ssl, data.data() + offset, static_cast<int>(data.size() - offset));
    if (n <= 0) {
      return -1;
    }
    offset += static_cast<size_t>(n);
  }
  return static_cast<int>(offset);
}

bool TryPopHTTPMessage(std::string* accum, std::string* first_line, std::string* body) {
  size_t hdr_end = accum->find("\r\n\r\n");
  if (hdr_end == std::string::npos) {
    return false;
  }
  size_t content_len = 0;
  std::string headers = accum->substr(0, hdr_end);
  size_t cl_pos = headers.find("Content-Length:");
  if (cl_pos != std::string::npos) {
    content_len = static_cast<size_t>(atoi(headers.c_str() + cl_pos + strlen("Content-Length:")));
  }
  size_t total_len = hdr_end + 4 + content_len;
  if (accum->size() < total_len) {
    return false;
  }
  size_t line_end = headers.find("\r\n");
  *first_line = headers.substr(0, line_end);
  *body = accum->substr(hdr_end + 4, content_len);
  accum->erase(0, total_len);
  return true;
}

struct Options {
  std::string mode = "server";
  std::string cert_path;
  std::string key_path;
  int port = 0;
  int num_conns = 1;
  int num_requests = 2;
  bool wait_for_signal = false;
  bool simple_leaky_mode = false;
};

Options ParseArgs(int argc, char** argv) {
  Options opts;
  if (argc == 3 && argv[1][0] != '-') {
    opts.cert_path = argv[1];
    opts.key_path = argv[2];
    opts.simple_leaky_mode = true;
    return opts;
  }
  for (int i = 1; i < argc; ++i) {
    std::string arg(argv[i]);
    auto val = [&](const char* prefix) -> const char* {
      size_t len = strlen(prefix);
      return arg.rfind(prefix, 0) == 0 ? arg.c_str() + len : nullptr;
    };
    if (const char* v = val("--mode=")) {
      opts.mode = v;
    } else if (const char* v = val("--cert=")) {
      opts.cert_path = v;
    } else if (const char* v = val("--key=")) {
      opts.key_path = v;
    } else if (const char* v = val("--port=")) {
      opts.port = atoi(v);
    } else if (const char* v = val("--num_conns=")) {
      opts.num_conns = atoi(v);
    } else if (const char* v = val("--num_requests=")) {
      opts.num_requests = atoi(v);
    } else if (arg == "--wait_for_signal") {
      opts.wait_for_signal = true;
    }
  }
  return opts;
}

int RunSimpleLeakyServer(const Options& opts) {
  int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd < 0) {
    return 1;
  }
  int reuse = 1;
  setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0 ||
      listen(listen_fd, 4) < 0) {
    close(listen_fd);
    return 1;
  }

  socklen_t addr_len = sizeof(addr);
  if (getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) < 0) {
    close(listen_fd);
    return 1;
  }

  SSL_library_init();
  SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
  if (ctx == nullptr ||
      SSL_CTX_use_certificate_file(ctx, opts.cert_path.c_str(), SSL_FILETYPE_PEM) != 1 ||
      SSL_CTX_use_PrivateKey_file(ctx, opts.key_path.c_str(), SSL_FILETYPE_PEM) != 1) {
    return 1;
  }

  printf("READY %d\n", ntohs(addr.sin_port));
  fflush(stdout);

  struct sockaddr_in peer = {};
  socklen_t peer_len = sizeof(peer);
  int conn_fd = accept(listen_fd, reinterpret_cast<struct sockaddr*>(&peer), &peer_len);
  if (conn_fd < 0) {
    return 1;
  }

  SSL* ssl = SSL_new(ctx);
  if (ssl == nullptr || SSL_set_fd(ssl, conn_fd) != 1 || SSL_accept(ssl) != 1) {
    return 1;
  }

  constexpr std::string_view kResp =
      "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\nok";
  for (int i = 0; i < 2; ++i) {
    char buf[512];
    int n = SSL_read(ssl, buf, sizeof(buf));
    if (n <= 0) {
      return 1;
    }
    if (SSL_write(ssl, kResp.data(), static_cast<int>(kResp.size())) <= 0) {
      return 1;
    }
  }

  SSL_free(ssl);
  close(conn_fd);
  close(listen_fd);
  SSL_CTX_free(ctx);
  return 0;
}

int RunServer(const Options& opts) {
  signal(SIGUSR1, HandleStopSignal);
  signal(SIGTERM, HandleStopSignal);

  int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd < 0) {
    return 1;
  }
  int reuse = 1;
  setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(static_cast<uint16_t>(opts.port));
  if (bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0 ||
      listen(listen_fd, 16) < 0) {
    close(listen_fd);
    return 1;
  }
  socklen_t addr_len = sizeof(addr);
  if (getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) < 0) {
    close(listen_fd);
    return 1;
  }

  SSL_library_init();
  SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
  if (ctx == nullptr ||
      (!opts.cert_path.empty() &&
       (SSL_CTX_use_certificate_file(ctx, opts.cert_path.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, opts.key_path.c_str(), SSL_FILETYPE_PEM) != 1))) {
    close(listen_fd);
    return 1;
  }

  printf("READY %d\n", ntohs(addr.sin_port));
  fflush(stdout);

  for (int c = 0; c < opts.num_conns; ++c) {
    struct sockaddr_in peer = {};
    socklen_t peer_len = sizeof(peer);
    int conn_fd = accept(listen_fd, reinterpret_cast<struct sockaddr*>(&peer), &peer_len);
    if (conn_fd < 0) {
      return 1;
    }

    SSL* ssl = SSL_new(ctx);
    if (ssl == nullptr || SSL_set_fd(ssl, conn_fd) != 1 || SSL_accept(ssl) != 1) {
      return 1;
    }

    std::string accum;
    std::vector<char> chunk(256);
    int handled = 0;
    while (handled < opts.num_requests) {
      std::string req_line;
      std::string req_body;
      if (!TryPopHTTPMessage(&accum, &req_line, &req_body)) {
        int n = SSL_read(ssl, chunk.data(), static_cast<int>(chunk.size()));
        if (n <= 0) {
          return 1;
        }
        accum.append(chunk.data(), static_cast<size_t>(n));
        continue;
      }

      std::string path = "/";
      size_t sp1 = req_line.find(' ');
      if (sp1 != std::string::npos) {
        size_t sp2 = req_line.find(' ', sp1 + 1);
        if (sp2 != std::string::npos) {
          path = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
        }
      }
      std::string resp_body = "tls_ok:" + path + ":" + req_body;
      std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " +
                         std::to_string(resp_body.size()) + "\r\n\r\n" + resp_body;
      if (SSLWriteAll(ssl, resp) < 0) {
        return 1;
      }
      ++handled;
    }

    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(conn_fd);
  }

  close(listen_fd);
  printf("CONN_DONE\n");
  fflush(stdout);

  if (opts.wait_for_signal) {
    while (!g_stop_requested) {
      usleep(20000);
    }
  }
  SSL_CTX_free(ctx);
  return 0;
}

int RunClient(const Options& opts) {
  SSL_library_init();
  SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
  if (ctx == nullptr) {
    return 1;
  }
  SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);

  int sock_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (sock_fd < 0) {
    return 1;
  }
  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(static_cast<uint16_t>(opts.port));
  if (connect(sock_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
    close(sock_fd);
    return 1;
  }

  SSL* ssl = SSL_new(ctx);
  if (ssl == nullptr || SSL_set_fd(ssl, sock_fd) != 1 || SSL_connect(ssl) != 1) {
    close(sock_fd);
    return 1;
  }

  std::string accum;
  std::vector<char> chunk(256);
  for (int i = 0; i < opts.num_requests; ++i) {
    std::string body = (i % 2 == 1) ? ("payload" + std::to_string(i)) : "";
    std::string method = body.empty() ? "GET" : "POST";
    std::string req =
        method + " /req" + std::to_string(i) +
        " HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\n\r\n" + body;
    if (SSLWriteAll(ssl, req) < 0) {
      return 1;
    }
    std::string status_line;
    std::string resp_body;
    while (!TryPopHTTPMessage(&accum, &status_line, &resp_body)) {
      int n = SSL_read(ssl, chunk.data(), static_cast<int>(chunk.size()));
      if (n <= 0) {
        return 1;
      }
      accum.append(chunk.data(), static_cast<size_t>(n));
    }
  }

  SSL_shutdown(ssl);
  SSL_free(ssl);
  close(sock_fd);
  SSL_CTX_free(ctx);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  Options opts = ParseArgs(argc, argv);
  if (opts.simple_leaky_mode) {
    return RunSimpleLeakyServer(opts);
  }
  if (opts.mode == "server") {
    return RunServer(opts);
  }
  return RunClient(opts);
}
