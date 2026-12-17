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
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#include <string_view>

// Minimal statically-linked BoringSSL server that completes one HTTPS request-response
// cycle and then blocks inside a second SSL_read() call without closing the socket,
// allowing tests to exercise SIGKILL mid-SSL_read() BPF map behavior.
int main(int argc, char** argv) {
  if (argc < 3) {
    fprintf(stderr, "Usage: %s <cert_pem> <key_pem>\n", argv[0]);
    return 1;
  }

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
  if (ctx == nullptr || SSL_CTX_use_certificate_file(ctx, argv[1], SSL_FILETYPE_PEM) != 1 ||
      SSL_CTX_use_PrivateKey_file(ctx, argv[2], SSL_FILETYPE_PEM) != 1) {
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
