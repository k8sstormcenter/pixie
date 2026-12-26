/*
 * This code runs using bpf in the Linux kernel.
 * Copyright 2018- The Pixie Authors.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 * SPDX-License-Identifier: GPL-2.0
 */

// LINT_C_FILE: Do not remove this line. It ensures cpplint treats this as a C file.

// Traces the plaintext of the JDK's own TLS implementation (JSSE). An agent inside of the JVM calls
// the hand-off functions of its native library with the plaintext, and those carry the uprobes. See
// //third_party/coroot-node-agent/java-agent.

// The JVMs that run the agent. User space adds and removes them.
BPF_HASH(java_tls_tgids, uint32_t, uint8_t);

struct java_tls_key_t {
  uint64_t tgid;
  // The tag of a TLS record, or the id that the agent gives an SSLEngine.
  uint64_t id;
};

// An SSLEngine has no socket: the application reads TLS records from one and passes them to the
// engine. The agent hands off what comes out with the tag of the record that went in, and the same
// tag is taken from the data of the socket reads. Together they tell the socket of the engine.
BPF_TABLE("lru_hash", struct java_tls_key_t, int32_t, java_tls_record_fd_map, 10240);
BPF_TABLE("lru_hash", struct java_tls_key_t, int32_t, java_tls_engine_fd_map, 32768);

// The bytes at the start of a TLS record that its tag is made of. The agent uses the same.
#define JAVA_TLS_RECORD_TAG_SIZE 24

// Looks at the data that a JVM has read from a socket, before that data is processed.
static __inline void process_java_tls_record(uint64_t id, const struct data_args_t* args,
                                             ssize_t bytes_count) {
  uint32_t tgid = id >> 32;
  if (!ENABLE_JAVA_TLS_TRACING || bytes_count < TLS_RECORD_HEADER_SIZE) {
    return;
  }
  uint8_t* has_agent = java_tls_tgids.lookup(&tgid);
  if (has_agent == NULL) {
    return;
  }

  uint64_t word = 0;
  if (bpf_probe_read(&word, TLS_RECORD_HEADER_SIZE, args->buf) != 0 ||
      !is_tls_record_header(word, TLS_RECORD_HEADER_SIZE)) {
    return;
  }

  // From here on, only the hand-off functions provide data of this connection. Otherwise, the
  // protocol would be inferred from ciphertext. A connection with a known protocol carries
  // plaintext that happens to look like a TLS record.
  int32_t fd = args->fd;
  struct conn_info_t* conn_info = get_or_create_conn_info(tgid, fd);
  if (conn_info != NULL && !conn_info->ssl && conn_info->protocol == kProtocolUnknown) {
    conn_info->ssl = true;
    conn_info->ssl_source = kJavaTLSSource;
  }

  if (bytes_count < JAVA_TLS_RECORD_TAG_SIZE) {
    return;
  }
  struct java_tls_key_t record = {.tgid = tgid, .id = 0};
  bpf_probe_read(&word, sizeof(word), args->buf);
  record.id = word;
  bpf_probe_read(&word, sizeof(word), args->buf + 8);
  record.id ^= (word << 17) | (word >> 47);
  bpf_probe_read(&word, sizeof(word), args->buf + 16);
  record.id ^= (word << 31) | (word >> 33);
  java_tls_record_fd_map.update(&record, &fd);
}

static __inline void process_java_tls_data(struct pt_regs* ctx,
                                           const enum traffic_direction_t direction, int32_t fd,
                                           const char* buf, int bytes_count) {
  if (fd < 0) {
    return;
  }
  uint64_t id = bpf_get_current_pid_tgid();
  set_conn_as_ssl(id >> 32, fd, kJavaTLSSource);

  struct data_args_t args = {};
  args.source_fn = direction == kEgress ? kSSLWrite : kSSLRead;
  args.fd = fd;
  args.buf = buf;
  process_data(/* vecs */ false, ctx, id, direction, &args, bytes_count, /* ssl */ true);
}

// Function signature being probed:
// int coroot_java_tls_write_exit(const char* buf, int len, int fd);
int probe_entry_coroot_java_tls_write_exit(struct pt_regs* ctx) {
  process_java_tls_data(ctx, kEgress, (int32_t)PT_REGS_PARM3(ctx), (const char*)PT_REGS_PARM1(ctx),
                        (int)PT_REGS_PARM2(ctx));
  return 0;
}

// Function signature being probed:
// int coroot_java_tls_read_exit(const char* buf, int len, int fd);
int probe_entry_coroot_java_tls_read_exit(struct pt_regs* ctx) {
  process_java_tls_data(ctx, kIngress, (int32_t)PT_REGS_PARM3(ctx), (const char*)PT_REGS_PARM1(ctx),
                        (int)PT_REGS_PARM2(ctx));
  return 0;
}

// The argument of the hand-off functions for an SSLEngine, struct engine_io in the native library.
struct java_tls_engine_io_t {
  uint64_t engine;
  uint64_t record_tag;
  const char* buf;
  int64_t size;
};

// Function signature being probed:
// int coroot_java_tls_engine_write(const struct engine_io* io);
int probe_entry_coroot_java_tls_engine_write(struct pt_regs* ctx) {
  struct java_tls_engine_io_t io = {};
  if (bpf_probe_read(&io, sizeof(io), (const void*)PT_REGS_PARM1(ctx)) != 0) {
    return 0;
  }
  struct java_tls_key_t key = {.tgid = bpf_get_current_pid_tgid() >> 32, .id = io.engine};
  int32_t* fd = java_tls_engine_fd_map.lookup(&key);
  if (fd != NULL) {
    process_java_tls_data(ctx, kEgress, *fd, io.buf, io.size);
  }
  return 0;
}

// Function signature being probed:
// int coroot_java_tls_engine_read(const struct engine_io* io);
int probe_entry_coroot_java_tls_engine_read(struct pt_regs* ctx) {
  struct java_tls_engine_io_t io = {};
  if (bpf_probe_read(&io, sizeof(io), (const void*)PT_REGS_PARM1(ctx)) != 0) {
    return 0;
  }

  int32_t fd = kInvalidFD;
  struct java_tls_key_t key = {.tgid = bpf_get_current_pid_tgid() >> 32, .id = io.record_tag};
  int32_t* record_fd = java_tls_record_fd_map.lookup(&key);
  if (record_fd != NULL) {
    fd = *record_fd;
    java_tls_record_fd_map.delete(&key);
    key.id = io.engine;
    java_tls_engine_fd_map.update(&key, &fd);
  } else {
    key.id = io.engine;
    int32_t* engine_fd = java_tls_engine_fd_map.lookup(&key);
    if (engine_fd != NULL) {
      fd = *engine_fd;
    }
  }
  process_java_tls_data(ctx, kIngress, fd, io.buf, io.size);
  return 0;
}
