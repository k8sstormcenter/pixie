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

// The Java TLS agent passes plaintext to the tracer by calling the hand-off functions of its
// native library, which do nothing themselves and exist to carry uprobes. This file defines the
// same functions, to print what they are called with. Preloaded into a JVM (LD_PRELOAD), these
// definitions are found before the ones in the native library, so that a test can check the
// arguments of the hand-off without a uprobe.

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#define MAX_HEADER_BYTES 128
#define MAX_PRINTED_BYTES 128

// Prints one line per call:
//   HANDOFF fn=<name> engine=<id> tag=<tag> len=<length> data=<the first bytes of the data>
// Bytes of the data that are not printable are shown as a dot.
static void print_handoff(const char* fn, uint64_t engine, uint64_t tag, const char* buf,
                          int64_t len) {
  const char* const fmt = "HANDOFF fn=%s engine=%" PRIu64 " tag=%" PRIu64 " len=%" PRId64 " data=";
  char line[MAX_HEADER_BYTES + MAX_PRINTED_BYTES + 1];
  int n = snprintf(line, MAX_HEADER_BYTES, fmt, fn, engine, tag, len);
  for (int64_t i = 0; i < len && i < MAX_PRINTED_BYTES; i++) {
    line[n++] = (buf[i] >= 0x20 && buf[i] < 0x7f) ? buf[i] : '.';
  }
  line[n++] = '\n';
  // One write call per line keeps the lines of different threads apart.
  if (write(STDERR_FILENO, line, n) != n) {
    _exit(1);
  }
}

int coroot_java_tls_write_enter(const char* buf, int len) {
  print_handoff("write_enter", 0, 0, buf, len);
  return len;
}

int coroot_java_tls_read_exit(const char* buf, int len) {
  print_handoff("read_exit", 0, 0, buf, len);
  return len;
}

// Has the layout of struct engine_io in the native library.
struct engine_io {
  uint64_t engine;
  uint64_t record_tag;
  const char* buf;
  int64_t size;
};

int coroot_java_tls_engine_write(const struct engine_io* io) {
  print_handoff("engine_write", io->engine, io->record_tag, io->buf, io->size);
  return 0;
}

int coroot_java_tls_engine_read(const struct engine_io* io) {
  print_handoff("engine_read", io->engine, io->record_tag, io->buf, io->size);
  return 0;
}
