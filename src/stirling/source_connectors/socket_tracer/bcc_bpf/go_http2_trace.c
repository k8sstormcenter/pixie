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

#include "src/stirling/bpf_tools/bcc_bpf/utils.h"
#include "src/stirling/source_connectors/socket_tracer/bcc_bpf/go_trace_common.h"
#include "src/stirling/source_connectors/socket_tracer/bcc_bpf/macros.h"
#include "src/stirling/source_connectors/socket_tracer/bcc_bpf_intf/go_grpc_types.h"
#include "src/stirling/source_connectors/socket_tracer/bcc_bpf_intf/symaddrs.h"

#define MAX_HEADER_COUNT 58
// gRPC writes a compressed message in pieces of at most 248 bytes, and even the shortest one in 5.
// 72 pieces cover a full data frame (16 KiB). Older kernels limit the size of the program.
#define MAX_GRPC_DATA_SLICE_COUNT (BPF_LOOP_LIMIT > 41 ? 72 : 8)

BPF_PERF_OUTPUT(go_grpc_events);

// BPF programs are limited to a 512-byte stack. We store this value per CPU
// and use it as a heap allocated value.
BPF_PERCPU_ARRAY(data_event_buffer_heap, struct go_grpc_data_event_t, 1);
static __inline struct go_grpc_data_event_t* get_data_event() {
  uint32_t kZero = 0;
  return data_event_buffer_heap.lookup(&kZero);
}

BPF_PERCPU_ARRAY(header_event_buffer_heap, struct go_grpc_http2_header_event_t, 1);
static __inline struct go_grpc_http2_header_event_t* get_header_event() {
  uint32_t kZero = 0;
  return header_event_buffer_heap.lookup(&kZero);
}

// Maps that communicates the location of symbols within a binary.
//   Key: TGID
//   Value: Symbol addresses for the binary with that TGID.
BPF_HASH(http2_symaddrs_map, uint32_t, struct go_http2_symaddrs_t);

// This map is used to help extract HTTP2 headers from the net/http library.
// The tracing process requires multiple probes:
//  - The primary probe (writeFrame) collects context and updates this map entry.
//  - Dependent probes trace (*hpack.Encoder).WriteField called multiple times synchronously
//    within writeFrame; these read the map to join each header field with its stream/conn context.
//  - Keying by {tgid, encoder_ptr} prevents cross-process Go heap pointer collisions, and using
//    lru_hash bounds capacity without requiring a Go uretprobe.
//
// Key: {tgid, encoder instance pointer}
// Value: Header attributes (e.g. stream_id, fd)
BPF_TABLE("lru_hash", struct tgid_ptr_key_t, struct go_grpc_event_attr_t,
          active_write_headers_frame_map, 10240);

BPF_TABLE("lru_hash", struct tgid_goid_t, void*, active_read_frame_framer_map, 10240);

// Meaning of flag bits in FrameHeader flags.
// https://github.com/golang/net/blob/master/http2/frame.go
// TODO(oazizi): Use DWARF info to get these values.
const uint8_t kFlagDataEndStream = 0x1;
const uint8_t kFlagHeadersEndStream = 0x1;

// A golang array consists of a pointer, a length and a capacity.
// These could come from DWARF information, but are hard-coded,
// since an array is a pretty stable type.
const int kGoArrayPtrOffset = 0;
const int kGoArrayLenOffset = 8;
const int kGoArrayCapOffset = 16;

//-----------------------------------------------------------------------------
// FD extraction functions
//-----------------------------------------------------------------------------

static __inline int32_t get_fd_from_conn_intf(struct go_interface conn_intf) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_common_symaddrs_t* symaddrs = go_common_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  return get_fd_from_conn_intf_core(conn_intf, symaddrs);
}

static __inline int32_t get_fd_from_io_writer_intf(void* io_writer_intf_ptr) {
  // At this point, we have something like the following struct:
  // io.Writer(*crypto/tls.Conn)
  //
  // Note that it is an io.Writer interface, not a net.Conn interface.
  // In this case, it is implemented by tls.Conn, which could fit either io.Writer or net.Conn.
  // Since it is not a net.Conn interface, we need to perform an extra dereference to get
  // to a net.Conn interface that we can examine for the FD.
  // It may be possible that is implemented by some other Conn type,
  // but this code only works for tls.Conn.
  // Still have to figure out how golang figures this out dynamically, given that
  // we're not seeing the expected interface type.

  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_common_symaddrs_t* symaddrs = go_common_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  REQUIRE_SYMADDR(symaddrs->tlsConn_conn_offset, kInvalidFD);

  struct go_interface conn_intf;
  BPF_PROBE_READ_VAR(conn_intf, io_writer_intf_ptr + symaddrs->tlsConn_conn_offset);

  return get_fd_from_conn_intf_core(conn_intf, symaddrs);
}

// Returns the file descriptor from a http2.Framer object.
static __inline int32_t get_fd_from_http2_Framer(const void* framer_ptr,
                                                 const struct go_http2_symaddrs_t* symaddrs) {
  REQUIRE_SYMADDR(symaddrs->Framer_w_offset, kInvalidFD);
  REQUIRE_SYMADDR(symaddrs->bufWriter_conn_offset, kInvalidFD);

  struct go_interface io_writer_interface;
  BPF_PROBE_READ_VAR(io_writer_interface, framer_ptr + symaddrs->Framer_w_offset);

  // At this point, we have the following struct:
  // go.itab.*google.golang.org/grpc/internal/transport.bufWriter,io.Writer
  if (io_writer_interface.type != symaddrs->transport_bufWriter) {
    return kInvalidFD;
  }

  struct go_interface conn_intf;
  BPF_PROBE_READ_VAR(conn_intf, io_writer_interface.ptr + symaddrs->bufWriter_conn_offset);

  return get_fd_from_conn_intf(conn_intf);
}

// Returns the file descriptor from a http.http2Framer object.
// Essentially accesses framer_ptr.w.w.conn.
static __inline int32_t get_fd_from_http_http2Framer(const void* framer_ptr,
                                                     const struct go_http2_symaddrs_t* symaddrs) {
  REQUIRE_SYMADDR(symaddrs->http2Framer_w_offset, kInvalidFD);
  int32_t inner_intf_offset = symaddrs->http2bufferedWriter_w_offset;
  bool conn_intf = false;
  // Go 1.24 dropped the io.Writer w member from http2bufferedWriter,
  // in favor of a conn member (net.Conn interface).
  // Go 1.23 struct:
  // https://github.com/golang/go/blob/d375ae50633cdf1cd8536f2a199c382f9053b638/src/net/http/h2_bundle.go#L3552-L3556
  // Go 1.24 struct:
  // https://github.com/golang/go/blob/3901409b5d0fb7c85a3e6730a59943cc93b2835c/src/net/http/h2_bundle.go#L3733-L3739
  if (inner_intf_offset == -1) {
    inner_intf_offset = symaddrs->http2bufferedWriter_conn_offset;
    conn_intf = true;
  }
  REQUIRE_SYMADDR(inner_intf_offset, kInvalidFD);

  struct go_interface io_writer_interface;
  BPF_PROBE_READ_VAR(io_writer_interface, framer_ptr + symaddrs->http2Framer_w_offset);

  // At this point, we have the following struct:
  // go.itab.*net/http.http2bufferedWriter,io.Writer
  if (io_writer_interface.type != symaddrs->http_http2bufferedWriter) {
    return kInvalidFD;
  }

  struct go_interface inner_intf;
  BPF_PROBE_READ_VAR(inner_intf, io_writer_interface.ptr + inner_intf_offset);

  if (conn_intf) {
    return get_fd_from_conn_intf(inner_intf);
  }
  return get_fd_from_io_writer_intf(inner_intf.ptr);
}

//-----------------------------------------------------------------------------
// HTTP2 Header Tracing Functions
//-----------------------------------------------------------------------------

static __inline void copy_header_field(struct header_field_t* dst, struct gostring* src) {
  if (src->len <= 0) {
    dst->size = 0;
    return;
  }
  dst->size = min_int64_t(src->len, (int64_t)HEADER_FIELD_STR_SIZE);
  bpf_probe_read(dst->msg, dst->size, src->ptr);
}

static __inline void copy_header_value_field(struct header_value_field_t* dst,
                                             struct gostring* src) {
  if (src->len <= 0) {
    dst->size = 0;
    return;
  }
  dst->size = min_int64_t(src->len, (int64_t)HEADER_FIELD_VALUE_BUF_SIZE);
  bpf_probe_read(dst->msg, dst->size, src->ptr);
}

static __inline void fill_header_field(struct go_grpc_http2_header_event_t* event,
                                       const void* header_field_ptr,
                                       const struct go_http2_symaddrs_t* symaddrs) {
  struct gostring name;
  BPF_PROBE_READ_VAR(name, header_field_ptr + symaddrs->HeaderField_Name_offset);

  struct gostring value;
  BPF_PROBE_READ_VAR(value, header_field_ptr + symaddrs->HeaderField_Value_offset);

  copy_header_field(&event->name, &name);
  copy_header_value_field(&event->value, &value);
}

static __inline void fill_conn_attr(struct go_grpc_event_attr_t* attr,
                                    const struct conn_info_t* conn_info) {
  attr->conn_id = conn_info->conn_id;
  attr->ssl = conn_info->ssl;
  attr->ssl_source = conn_info->ssl_source;
}

static __inline void submit_headers(struct pt_regs* ctx, enum http2_probe_type_t probe_type,
                                    enum grpc_event_type_t type, int32_t fd, uint32_t stream_id,
                                    bool end_stream, void* fields_ptr, int64_t fields_len,
                                    const struct go_http2_symaddrs_t* symaddrs) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct conn_info_t* conn_info = get_or_create_conn_info(tgid, fd);
  if (conn_info == NULL) {
    return;
  }

  struct go_grpc_http2_header_event_t* event = get_header_event();
  if (event == NULL) {
    return;
  }

  event->attr.probe_type = probe_type;
  event->attr.event_type = type;
  event->attr.timestamp_ns = bpf_ktime_get_ns();
  fill_conn_attr(&event->attr, conn_info);
  event->attr.stream_id = stream_id;
  event->attr.end_stream = false;

  // TODO(oazizi): Replace this constant with information from DWARF.
  const int kSizeOfHeaderField = 40;
#pragma unroll
  for (unsigned int i = 0; i < MAX_HEADER_COUNT; ++i) {
    if (i < fields_len) {
      fill_header_field(event, fields_ptr + i * kSizeOfHeaderField, symaddrs);
      go_grpc_events.perf_submit(ctx, event, sizeof(*event));
    }
  }

  // If end of stream, send one extra empty header with end-stream flag set.
  if (end_stream) {
    event->name.size = 0;
    event->value.size = 0;
    event->attr.end_stream = true;
    go_grpc_events.perf_submit(ctx, event, sizeof(*event));
  }
}

static __inline void submit_header(struct pt_regs* ctx, enum http2_probe_type_t probe_type,
                                   enum grpc_event_type_t type, uint32_t tgid, void* encoder_ptr,
                                   struct gostring* name_ptr, struct gostring* value_ptr,
                                   const struct go_http2_symaddrs_t* symaddrs) {
  struct tgid_ptr_key_t key = {};
  key.tgid = tgid;
  key.pad = 0;
  key.ptr = encoder_ptr;
  struct go_grpc_event_attr_t* attr = active_write_headers_frame_map.lookup(&key);
  if (attr == NULL) {
    return;
  }

  struct go_grpc_http2_header_event_t* event = get_header_event();
  if (event == NULL) {
    return;
  }

  event->attr.probe_type = probe_type;
  event->attr.event_type = type;
  event->attr.timestamp_ns = bpf_ktime_get_ns();
  event->attr.conn_id = attr->conn_id;
  event->attr.ssl = attr->ssl;
  event->attr.ssl_source = attr->ssl_source;
  event->attr.stream_id = attr->stream_id;
  event->attr.end_stream = false;

  copy_header_field(&event->name, name_ptr);
  copy_header_value_field(&event->value, value_ptr);

  go_grpc_events.perf_submit(ctx, event, sizeof(*event));
}

// TODO(oazizi): Remove this struct; Use DWARF instead.
struct go_grpc_framer_t {
  void* writer;
  void* http2_framer;
};

static __inline int32_t get_fd_from_grpc_framer(const void* framer_ptr,
                                                const struct go_http2_symaddrs_t* symaddrs) {
  struct go_grpc_framer_t go_grpc_framer;
  BPF_PROBE_READ_VAR(go_grpc_framer, framer_ptr);

  return get_fd_from_http2_Framer(go_grpc_framer.http2_framer, symaddrs);
}

// Probes (*loopyWriter).writeHeader() inside gRPC-go, which writes HTTP2 headers to the server.
//
// Function signature:
//     func (l *loopyWriter) writeHeader(streamID uint32, endStream bool, hf []hpack.HeaderField,
//     onWrite func()) error
//
// Symbol:
//   google.golang.org/grpc/internal/transport.(*loopyWriter).writeHeader
int probe_loopy_writer_write_header(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->writeHeader_l_loc, 0);
  REQUIRE_LOCATION(symaddrs->writeHeader_streamID_loc, 0);
  REQUIRE_LOCATION(symaddrs->writeHeader_endStream_loc, 0);
  REQUIRE_LOCATION(symaddrs->writeHeader_hf_ptr_loc, 0);
  REQUIRE_LOCATION(symaddrs->writeHeader_hf_len_loc, 0);

  // Required member offsets.
  REQUIRE_SYMADDR(symaddrs->loopyWriter_framer_offset, 0);

  // ---------------------------------------------
  // Extract arguments
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* loopy_writer_ptr = NULL;
  assign_arg(&loopy_writer_ptr, sizeof(loopy_writer_ptr), symaddrs->writeHeader_l_loc, sp, regs);

  uint32_t stream_id = 0;
  assign_arg(&stream_id, sizeof(stream_id), symaddrs->writeHeader_streamID_loc, sp, regs);

  bool end_stream = false;
  assign_arg(&end_stream, sizeof(end_stream), symaddrs->writeHeader_endStream_loc, sp, regs);

  void* fields_ptr = NULL;
  assign_arg(&fields_ptr, sizeof(fields_ptr), symaddrs->writeHeader_hf_ptr_loc, sp, regs);

  int64_t fields_len = 0;
  assign_arg(&fields_len, sizeof(fields_len), symaddrs->writeHeader_hf_len_loc, sp, regs);

  // ---------------------------------------------
  // Extract members
  // ---------------------------------------------

  void* framer_ptr;
  BPF_PROBE_READ_VAR(framer_ptr, loopy_writer_ptr + symaddrs->loopyWriter_framer_offset);

  const int32_t fd = get_fd_from_grpc_framer(framer_ptr, symaddrs);
  if (fd == kInvalidFD) {
    return 0;
  }

  submit_headers(ctx, k_probe_loopy_writer_write_header, kHeaderEventWrite, fd, stream_id,
                 end_stream, fields_ptr, fields_len, symaddrs);

  return 0;
}

// Shared helper function for:
//   probe_http2_client_operate_headers()
//   probe_http2_server_operate_headers()
// The two probes are similar but the conn_intf location is specific to each struct.
// MetaHeadersFrame_ptr is of type: golang.org/x/net/http2.MetaHeadersFrame
static __inline void probe_http2_operate_headers(struct pt_regs* ctx,
                                                 enum http2_probe_type_t probe_type, int32_t fd,
                                                 const void* MetaHeadersFrame_ptr,
                                                 const struct go_http2_symaddrs_t* symaddrs) {
  // Required member offsets.
  REQUIRE_SYMADDR(symaddrs->MetaHeadersFrame_HeadersFrame_offset, /* none */);
  REQUIRE_SYMADDR(symaddrs->MetaHeadersFrame_Fields_offset, /* none */);
  REQUIRE_SYMADDR(symaddrs->HeadersFrame_FrameHeader_offset, /* none */);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_Flags_offset, /* none */);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_StreamID_offset, /* none */);

  // ------------------------------------------------------
  // Extract members of MetaHeadersFrame_ptr (HeadersFrame, Fields)
  // ------------------------------------------------------

  void* HeadersFrame_ptr;
  BPF_PROBE_READ_VAR(HeadersFrame_ptr,
                     MetaHeadersFrame_ptr + symaddrs->MetaHeadersFrame_HeadersFrame_offset);

  void* fields_ptr;
  BPF_PROBE_READ_VAR(fields_ptr, MetaHeadersFrame_ptr + symaddrs->MetaHeadersFrame_Fields_offset +
                                     kGoArrayPtrOffset);

  int64_t fields_len;
  BPF_PROBE_READ_VAR(fields_len, MetaHeadersFrame_ptr + symaddrs->MetaHeadersFrame_Fields_offset +
                                     kGoArrayLenOffset);

  int64_t fields_cap;
  BPF_PROBE_READ_VAR(fields_cap, MetaHeadersFrame_ptr + symaddrs->MetaHeadersFrame_Fields_offset +
                                     kGoArrayCapOffset);

  // ------------------------------------------------------
  // Extract members of HeadersFrame_ptr (HeadersFrame)
  // ------------------------------------------------------

  void* FrameHeader_ptr = HeadersFrame_ptr + symaddrs->HeadersFrame_FrameHeader_offset;

  // ------------------------------------------------------
  // Extract members of FrameHeader_ptr (stream_id, end_stream)
  // ------------------------------------------------------

  uint8_t flags;
  bpf_probe_read(&flags, sizeof(uint8_t), FrameHeader_ptr + symaddrs->FrameHeader_Flags_offset);
  const bool end_stream = flags & kFlagHeadersEndStream;

  uint32_t stream_id;
  bpf_probe_read(&stream_id, sizeof(uint32_t),
                 FrameHeader_ptr + symaddrs->FrameHeader_StreamID_offset);

  // ------------------------------------------------------
  // Submit
  // ------------------------------------------------------

  // TODO(yzhao): We saw some arbitrary large slices received by operateHeaders(), it's not clear
  // what conditions result into them.
  if (fields_len > 100 || fields_len <= 0 || fields_cap <= 0) {
    return;
  }

  submit_headers(ctx, probe_type, kHeaderEventRead, fd, stream_id, end_stream, fields_ptr,
                 fields_len, symaddrs);
}

// Probe for the golang.org/x/net/http2 library's header reader (client-side).
//
// Probes (*http2Client).operateHeaders(*http2.MetaHeadersFrame) inside gRPC-go, which processes
// HTTP2 headers of the received responses.
//
// Function signature:
//   func (t *http2Client) operateHeaders(frame *http2.MetaHeadersFrame)
//
// Symbol:
//   google.golang.org/grpc/internal/transport.(*http2Client).operateHeaders
int probe_http2_client_operate_headers(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->http2Client_operateHeaders_t_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2Client_operateHeaders_frame_loc, 0);

  // Required member offsets.
  REQUIRE_SYMADDR(symaddrs->http2Client_conn_offset, 0);

  // ---------------------------------------------
  // Extract arguments
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* http2_client_ptr = NULL;
  assign_arg(&http2_client_ptr, sizeof(http2_client_ptr),
             symaddrs->http2Client_operateHeaders_t_loc, sp, regs);

  void* frame_ptr = NULL;
  assign_arg(&frame_ptr, sizeof(frame_ptr), symaddrs->http2Client_operateHeaders_frame_loc, sp,
             regs);

  // ---------------------------------------------
  // Extract members
  // ---------------------------------------------

  struct go_interface conn_intf;
  bpf_probe_read(&conn_intf, sizeof(conn_intf),
                 http2_client_ptr + symaddrs->http2Client_conn_offset);

  const int32_t fd = get_fd_from_conn_intf(conn_intf);
  if (fd == kInvalidFD) {
    return 0;
  }

  probe_http2_operate_headers(ctx, k_probe_http2_client_operate_headers, fd, frame_ptr, symaddrs);

  return 0;
}

// Probe for the golang.org/x/net/http2 library's header reader (server-side).
//
// Function signature:
//   func (t *http2Server) operateHeaders(frame *http2.MetaHeadersFrame, handle func(*Stream),
//                                        traceCtx func(context.Context, string) context.Context
//                                        (fatal bool)
// Symbol:
//   google.golang.org/grpc/internal/transport.(*http2Server).operateHeaders
int probe_http2_server_operate_headers(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->http2Server_operateHeaders_t_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2Server_operateHeaders_frame_loc, 0);

  // Required member offsets.
  REQUIRE_SYMADDR(symaddrs->http2Server_conn_offset, 0);

  // ---------------------------------------------
  // Extract arguments
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* http2_server_ptr = NULL;
  assign_arg(&http2_server_ptr, sizeof(http2_server_ptr),
             symaddrs->http2Server_operateHeaders_t_loc, sp, regs);

  void* frame_ptr = NULL;
  assign_arg(&frame_ptr, sizeof(frame_ptr), symaddrs->http2Server_operateHeaders_frame_loc, sp,
             regs);

  // ---------------------------------------------
  // Extract members
  // ---------------------------------------------

  struct go_interface conn_intf;
  bpf_probe_read(&conn_intf, sizeof(conn_intf),
                 http2_server_ptr + symaddrs->http2Server_conn_offset);

  const int32_t fd = get_fd_from_conn_intf(conn_intf);
  if (fd == kInvalidFD) {
    return 0;
  }

  probe_http2_operate_headers(ctx, k_probe_http2_server_operate_headers, fd, frame_ptr, symaddrs);

  return 0;
}

// Probe for the net/http library's header reader.
//
// Function signature:
//   func (sc *http2serverConn) processHeaders(f *http2MetaHeadersFrame) error
//
// Symbol:
//   net/http.(*http2serverConn).processHeaders
//
// Verified to be stable from go1.?? to go.1.24..
int probe_http_http2serverConn_processHeaders(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->processHeaders_sc_loc, 0);
  REQUIRE_LOCATION(symaddrs->processHeaders_f_loc, 0);

  // Required member offsets.
  REQUIRE_SYMADDR(symaddrs->http2MetaHeadersFrame_http2HeadersFrame_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2MetaHeadersFrame_Fields_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2HeadersFrame_http2FrameHeader_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2FrameHeader_Flags_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2FrameHeader_StreamID_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2serverConn_conn_offset, 0);

  // ---------------------------------------------
  // Extract arguments
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* http2serverConn_ptr = NULL;
  assign_arg(&http2serverConn_ptr, sizeof(http2serverConn_ptr), symaddrs->processHeaders_sc_loc, sp,
             regs);

  void* http2MetaHeadersFrame_ptr = NULL;
  assign_arg(&http2MetaHeadersFrame_ptr, sizeof(http2MetaHeadersFrame_ptr),
             symaddrs->processHeaders_f_loc, sp, regs);

  // ------------------------------------------------------
  // Extract members of http2MetaHeadersFrame_ptr (headers)
  // ------------------------------------------------------

  void* fields_ptr;
  bpf_probe_read(&fields_ptr, sizeof(void*),
                 http2MetaHeadersFrame_ptr + symaddrs->http2MetaHeadersFrame_Fields_offset +
                     kGoArrayPtrOffset);

  int64_t fields_len;
  bpf_probe_read(&fields_len, sizeof(int64_t),
                 http2MetaHeadersFrame_ptr + symaddrs->http2MetaHeadersFrame_Fields_offset +
                     kGoArrayLenOffset);

  void* http2HeadersFrame_ptr;
  bpf_probe_read(
      &http2HeadersFrame_ptr, sizeof(void*),
      http2MetaHeadersFrame_ptr + symaddrs->http2MetaHeadersFrame_http2HeadersFrame_offset);

  // ------------------------------------------------------
  // Extract members of http2HeadersFrame_ptr (stream_id, end_stream)
  // ------------------------------------------------------

  void* http2FrameHeader_ptr =
      http2HeadersFrame_ptr + symaddrs->http2HeadersFrame_http2FrameHeader_offset;

  uint8_t flags;
  bpf_probe_read(&flags, sizeof(uint8_t),
                 http2FrameHeader_ptr + symaddrs->http2FrameHeader_Flags_offset);
  const bool end_stream = flags & kFlagHeadersEndStream;

  uint32_t stream_id;
  bpf_probe_read(&stream_id, sizeof(uint32_t),
                 http2FrameHeader_ptr + symaddrs->http2FrameHeader_StreamID_offset);

  // ------------------------------------------------------
  // Extract members of http2serverConn_ptr (fd)
  // ------------------------------------------------------

  struct go_interface conn_intf;
  bpf_probe_read(&conn_intf, sizeof(conn_intf),
                 http2serverConn_ptr + symaddrs->http2serverConn_conn_offset);

  const int32_t fd = get_fd_from_conn_intf(conn_intf);
  if (fd == kInvalidFD) {
    return 0;
  }

  // ------------------------------------------------------
  // Wrap-ups
  // ------------------------------------------------------

  submit_headers(ctx, k_probe_http_http2serverConn_processHeaders, kHeaderEventRead, fd, stream_id,
                 end_stream, fields_ptr, fields_len, symaddrs);

  return 0;
}

// Probe for the hpack's header encoder.
//
// Function signature:
//   func (e *Encoder) WriteField(f HeaderField) error
//
// Symbol:
//   golang.org/x/net/http2/hpack.(*Encoder).WriteField
//
// Verified to be stable from at least go1.6 to go.1.24.
int probe_hpack_header_encoder(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->WriteField_e_loc, 0);
  REQUIRE_LOCATION(symaddrs->WriteField_f_name_loc, 0);
  REQUIRE_LOCATION(symaddrs->WriteField_f_value_loc, 0);

  // ---------------------------------------------
  // Extract arguments (on stack)
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* encoder_ptr = NULL;
  assign_arg(&encoder_ptr, sizeof(encoder_ptr), symaddrs->WriteField_e_loc, sp, regs);

  struct gostring name = {};
  assign_arg(&name, sizeof(struct gostring), symaddrs->WriteField_f_name_loc, sp, regs);

  struct gostring value = {};
  assign_arg(&value, sizeof(struct gostring), symaddrs->WriteField_f_value_loc, sp, regs);

  // ------------------------------------------------------
  // Process
  // ------------------------------------------------------

  submit_header(ctx, k_probe_hpack_header_encoder, kHeaderEventWrite, tgid, encoder_ptr, &name,
                &value, symaddrs);

  return 0;
}

// Probe for the net/http library's header writer.
//
// Function signature:
//   func (w *http2writeResHeaders) writeFrame(ctx http2writeContext) error {
//
// Symbol:
//   net/http.(*http2writeResHeaders).writeFrame
//
// Verified to be stable from go1.?? to go.1.24.
int probe_http_http2writeResHeaders_write_frame(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->writeFrame_w_loc, 0);
  REQUIRE_LOCATION(symaddrs->writeFrame_ctx_loc, 0);

  // Required member offsets.
  REQUIRE_SYMADDR(symaddrs->http2serverConn_hpackEncoder_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2serverConn_conn_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2writeResHeaders_streamID_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2writeResHeaders_endStream_offset, 0);

  // ---------------------------------------------
  // Extract arguments
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* http2writeResHeaders_ptr = NULL;
  assign_arg(&http2writeResHeaders_ptr, sizeof(http2writeResHeaders_ptr),
             symaddrs->writeFrame_w_loc, sp, regs);

  struct go_interface http2writeContext = {};
  assign_arg(&http2writeContext, sizeof(http2writeContext), symaddrs->writeFrame_ctx_loc, sp, regs);

  void* http2serverConn_ptr = http2writeContext.ptr;

  // ------------------------------------------------------
  // Extract members of http2writeResHeaders_ptr (stream_id, end_stream)
  // ------------------------------------------------------

  uint32_t stream_id;
  bpf_probe_read(&stream_id, sizeof(uint32_t),
                 http2writeResHeaders_ptr + symaddrs->http2writeResHeaders_streamID_offset);

  bool end_stream;
  bpf_probe_read(&end_stream, sizeof(bool),
                 http2writeResHeaders_ptr + symaddrs->http2writeResHeaders_endStream_offset);

  // ------------------------------------------------------
  // Extract members of http2serverConn_ptr (encoder, fd)
  // ------------------------------------------------------

  void* henc_addr;
  bpf_probe_read(&henc_addr, sizeof(void*),
                 http2serverConn_ptr + symaddrs->http2serverConn_hpackEncoder_offset);

  struct go_interface conn_intf;
  bpf_probe_read(&conn_intf, sizeof(conn_intf),
                 http2serverConn_ptr + symaddrs->http2serverConn_conn_offset);

  const int32_t fd = get_fd_from_conn_intf(conn_intf);
  if (fd == kInvalidFD) {
    return 0;
  }

  // ------------------------------------------------------
  // Prepare to submit headers to perf buffer
  // ------------------------------------------------------

  struct conn_info_t* conn_info = get_or_create_conn_info(tgid, fd);
  if (conn_info == NULL) {
    return 0;
  }

  struct go_grpc_event_attr_t attr = {};
  fill_conn_attr(&attr, conn_info);
  attr.stream_id = stream_id;

  // We don't have the header values yet, and they are not easy to get from this probe,
  // so we just stash the information collected so far.
  // A separate probe on the hpack encoder monitors the headers being encoded,
  // and joins that information with the stashed information collected here.
  // Keyed by {tgid, encoder instance} in an lru_hash so multi-header frames retain context across
  // all synchronous WriteField calls while closed connections are bounded by LRU eviction.
  struct tgid_ptr_key_t key = {};
  key.tgid = tgid;
  key.pad = 0;
  key.ptr = henc_addr;
  active_write_headers_frame_map.update(&key, &attr);

  // TODO(oazizi): Content beyond this point needs to move to return probe of the same function.

  if (end_stream) {
    struct go_grpc_http2_header_event_t* event = get_header_event();
    if (event == NULL) {
      return 0;
    }

    event->attr.probe_type = k_probe_http_http2writeResHeaders_write_frame;
    event->attr.event_type = kHeaderEventWrite;
    event->attr.timestamp_ns = bpf_ktime_get_ns();
    fill_conn_attr(&event->attr, conn_info);
    event->attr.stream_id = stream_id;
    event->name.size = 0;
    event->value.size = 0;
    event->attr.end_stream = true;

    go_grpc_events.perf_submit(ctx, event, sizeof(*event));
  }

  return 0;
}

//-----------------------------------------------------------------------------
// HTTP2 Data Tracing Functions
//-----------------------------------------------------------------------------

static __inline void go_http2_submit_conn_data(struct pt_regs* ctx,
                                               enum http2_probe_type_t probe_type,
                                               struct conn_info_t* conn_info,
                                               enum grpc_event_type_t type, uint32_t stream_id,
                                               bool end_stream, char* data_ptr, int64_t data_len) {
  struct go_grpc_data_event_t* info = get_data_event();
  if (info == NULL) {
    return;
  }

  fill_conn_attr(&info->attr, conn_info);
  info->attr.timestamp_ns = bpf_ktime_get_ns();
  info->attr.probe_type = probe_type;
  info->attr.event_type = type;
  info->attr.stream_id = stream_id;
  info->attr.end_stream = end_stream;

  if (type == kDataFrameEventWrite) {
    info->data_attr.pos = conn_info->app_wr_bytes;
    conn_info->app_wr_bytes += data_len;
  } else if (type == kDataFrameEventRead) {
    info->data_attr.pos = conn_info->app_rd_bytes;
    conn_info->app_rd_bytes += data_len;
  }

  info->data_attr.data_size = data_len;

  uint32_t data_buf_size = min_uint32_t(data_len, MAX_DATA_SIZE);
  info->data_attr.data_buf_size = data_buf_size;

  if (data_buf_size == 0) {
    go_grpc_events.perf_submit(ctx, info, sizeof(info->attr) + sizeof(info->data_attr));
    return;
  }

  // Note that we have some black magic below with the string sizes.
  // This is to avoid passing a size of 0 to bpf_probe_read(),
  // which causes BPF verifier issues on kernel 4.14.
  // The black magic includes an asm volatile, because otherwise Clang
  // will optimize our magic away.
  size_t data_buf_size_minus_1 = data_buf_size - 1;
  asm volatile("" : "+r"(data_buf_size_minus_1) :);
  data_buf_size = data_buf_size_minus_1 + 1;

  if (data_buf_size_minus_1 < MAX_DATA_SIZE) {
    bpf_probe_read(info->data, data_buf_size, data_ptr);
    go_grpc_events.perf_submit(ctx, info,
                               sizeof(info->attr) + sizeof(info->data_attr) + data_buf_size);
  }
}

static __inline void go_http2_submit_data(struct pt_regs* ctx, enum http2_probe_type_t probe_type,
                                          uint32_t tgid, int32_t fd, enum grpc_event_type_t type,
                                          uint32_t stream_id, bool end_stream, char* data_ptr,
                                          int64_t data_len) {
  struct conn_info_t* conn_info = get_or_create_conn_info(tgid, fd);
  if (conn_info == NULL) {
    return;
  }

  go_http2_submit_conn_data(ctx, probe_type, conn_info, type, stream_id, end_stream, data_ptr,
                            data_len);
}

static __inline void go_http2_submit_data_slice(struct pt_regs* ctx,
                                                enum http2_probe_type_t probe_type, uint32_t tgid,
                                                int32_t fd, enum grpc_event_type_t type,
                                                uint32_t stream_id, bool end_stream,
                                                const void* slice_ptr) {
  char* data_ptr = NULL;
  bpf_probe_read(&data_ptr, sizeof(char*), slice_ptr + kGoArrayPtrOffset);

  int64_t data_len = 0;
  bpf_probe_read(&data_len, sizeof(int64_t), slice_ptr + kGoArrayLenOffset);

  go_http2_submit_data(ctx, probe_type, tgid, fd, type, stream_id, end_stream, data_ptr, data_len);
}

static __inline bool read_data_frame_header(const void* header_ptr, int32_t type_offset,
                                            int32_t flags_offset, int32_t stream_id_offset,
                                            uint32_t* stream_id, bool* end_stream) {
  uint8_t frame_type;
  bpf_probe_read(&frame_type, sizeof(uint8_t), header_ptr + type_offset);
  if (frame_type != 0) {
    return false;
  }

  uint8_t flags;
  bpf_probe_read(&flags, sizeof(uint8_t), header_ptr + flags_offset);
  *end_stream = flags & kFlagDataEndStream;

  bpf_probe_read(stream_id, sizeof(uint32_t), header_ptr + stream_id_offset);
  return true;
}

static __inline int submit_read_data_frame(struct pt_regs* ctx, enum http2_probe_type_t probe_type,
                                           uint32_t tgid, int32_t fd, void* frame_ptr,
                                           int32_t type_offset, int32_t flags_offset,
                                           int32_t stream_id_offset, int32_t data_offset) {
  if (frame_ptr == NULL) {
    return 0;
  }

  uint32_t stream_id;
  bool end_stream;
  if (!read_data_frame_header(frame_ptr, type_offset, flags_offset, stream_id_offset, &stream_id,
                              &end_stream)) {
    return 0;
  }

  go_http2_submit_data_slice(ctx, probe_type, tgid, fd, kDataFrameEventRead, stream_id, end_stream,
                             frame_ptr + data_offset);
  return 0;
}

static __inline const void* get_slice_from_mem_buffer(struct go_interface buffer_intf,
                                                      const struct go_http2_symaddrs_t* symaddrs) {
  const int kTypeKindOffset = 23;
  const uint8_t kKindMask = 0x1f;
  const uint8_t kKindPointer = 22;
  const uint8_t kKindSlice = 23;

  void* type_ptr = NULL;
  bpf_probe_read(&type_ptr, sizeof(type_ptr), (void*)(buffer_intf.type + kITabTypeOffset));

  uint8_t kind = 0;
  bpf_probe_read(&kind, sizeof(kind), type_ptr + kTypeKindOffset);
  kind &= kKindMask;

  if (kind == kKindSlice) {
    return buffer_intf.ptr;
  }
  if (kind == kKindPointer) {
    return buffer_intf.ptr + symaddrs->mem_buffer_data_offset;
  }
  return NULL;
}

static __inline int submit_grpc_handle_data(struct pt_regs* ctx, enum http2_probe_type_t probe_type,
                                            uint32_t tgid, struct location_t t_loc,
                                            struct location_t f_loc, int32_t conn_offset,
                                            const struct go_http2_symaddrs_t* symaddrs) {
  REQUIRE_LOCATION(t_loc, 0);
  REQUIRE_LOCATION(f_loc, 0);

  REQUIRE_SYMADDR(conn_offset, 0);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_Type_offset, 0);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_Flags_offset, 0);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_StreamID_offset, 0);
  REQUIRE_SYMADDR(symaddrs->parsedDataFrame_FrameHeader_offset, 0);
  REQUIRE_SYMADDR(symaddrs->parsedDataFrame_data_offset, 0);
  REQUIRE_SYMADDR(symaddrs->mem_buffer_data_offset, 0);

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* transport_ptr = NULL;
  assign_arg(&transport_ptr, sizeof(transport_ptr), t_loc, sp, regs);

  void* frame_ptr = NULL;
  assign_arg(&frame_ptr, sizeof(frame_ptr), f_loc, sp, regs);
  if (frame_ptr == NULL) {
    return 0;
  }

  struct go_interface conn_intf;
  bpf_probe_read(&conn_intf, sizeof(conn_intf), transport_ptr + conn_offset);

  const int32_t fd = get_fd_from_conn_intf(conn_intf);
  if (fd == kInvalidFD) {
    return 0;
  }

  uint32_t stream_id;
  bool end_stream;
  if (!read_data_frame_header(frame_ptr + symaddrs->parsedDataFrame_FrameHeader_offset,
                              symaddrs->FrameHeader_Type_offset, symaddrs->FrameHeader_Flags_offset,
                              symaddrs->FrameHeader_StreamID_offset, &stream_id, &end_stream)) {
    return 0;
  }

  struct go_interface buffer_intf = {};
  BPF_PROBE_READ_VAR(buffer_intf, frame_ptr + symaddrs->parsedDataFrame_data_offset);

  const void* slice_ptr = get_slice_from_mem_buffer(buffer_intf, symaddrs);
  if (slice_ptr == NULL) {
    return 0;
  }

  go_http2_submit_data_slice(ctx, probe_type, tgid, fd, kDataFrameEventRead, stream_id, end_stream,
                             slice_ptr);
  return 0;
}

int probe_http2_client_handle_data(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  return submit_grpc_handle_data(
      ctx, k_probe_http2_client_handle_data, tgid, symaddrs->http2Client_handleData_t_loc,
      symaddrs->http2Client_handleData_f_loc, symaddrs->http2Client_conn_offset, symaddrs);
}

int probe_http2_server_handle_data(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  return submit_grpc_handle_data(
      ctx, k_probe_http2_server_handle_data, tgid, symaddrs->http2Server_handleData_t_loc,
      symaddrs->http2Server_handleData_f_loc, symaddrs->http2Server_conn_offset, symaddrs);
}

int probe_grpc_framer_write_data(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  REQUIRE_LOCATION(symaddrs->framer_writeData_f_loc, 0);
  REQUIRE_LOCATION(symaddrs->framer_writeData_streamID_loc, 0);
  REQUIRE_LOCATION(symaddrs->framer_writeData_endStream_loc, 0);
  REQUIRE_LOCATION(symaddrs->framer_writeData_data_ptr_loc, 0);
  REQUIRE_LOCATION(symaddrs->framer_writeData_data_len_loc, 0);

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* framer_ptr = NULL;
  assign_arg(&framer_ptr, sizeof(framer_ptr), symaddrs->framer_writeData_f_loc, sp, regs);

  uint32_t stream_id = 0;
  assign_arg(&stream_id, sizeof(stream_id), symaddrs->framer_writeData_streamID_loc, sp, regs);

  bool end_stream = false;
  assign_arg(&end_stream, sizeof(end_stream), symaddrs->framer_writeData_endStream_loc, sp, regs);

  void* slices_ptr = NULL;
  assign_arg(&slices_ptr, sizeof(slices_ptr), symaddrs->framer_writeData_data_ptr_loc, sp, regs);

  int64_t slices_len = 0;
  assign_arg(&slices_len, sizeof(slices_len), symaddrs->framer_writeData_data_len_loc, sp, regs);

  const int32_t fd = get_fd_from_grpc_framer(framer_ptr, symaddrs);
  if (fd == kInvalidFD) {
    return 0;
  }

  if (slices_len <= 0) {
    go_http2_submit_data(ctx, k_probe_grpc_framer_write_data, tgid, fd, kDataFrameEventWrite,
                         stream_id, end_stream, NULL, 0);
    return 0;
  }

  struct conn_info_t* conn_info = get_or_create_conn_info(tgid, fd);
  if (conn_info == NULL) {
    return 0;
  }

  const int kSizeOfSlice = 24;
#pragma unroll
  for (unsigned int i = 0; i < MAX_GRPC_DATA_SLICE_COUNT; ++i) {
    if (i >= slices_len) {
      break;
    }
    const void* slice_ptr = slices_ptr + i * kSizeOfSlice;

    char* data_ptr = NULL;
    bpf_probe_read(&data_ptr, sizeof(data_ptr), slice_ptr + kGoArrayPtrOffset);

    int64_t data_len = 0;
    bpf_probe_read(&data_len, sizeof(data_len), slice_ptr + kGoArrayLenOffset);

    const bool last = i + 1 == slices_len || i + 1 == MAX_GRPC_DATA_SLICE_COUNT;
    go_http2_submit_conn_data(ctx, k_probe_grpc_framer_write_data, conn_info, kDataFrameEventWrite,
                              stream_id, end_stream && last, data_ptr, data_len);
  }

  return 0;
}

static __inline int stash_read_frame_framer(struct pt_regs* ctx, uint32_t tgid,
                                            struct location_t fr_loc) {
  uint64_t goid = get_goid(ctx);
  if (goid == 0) {
    return 0;
  }
  struct tgid_goid_t tgid_goid = {};
  tgid_goid.tgid = tgid;
  tgid_goid.goid = goid;

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* framer_ptr = NULL;
  assign_arg(&framer_ptr, sizeof(framer_ptr), fr_loc, sp, regs);
  active_read_frame_framer_map.update(&tgid_goid, &framer_ptr);
  return 0;
}

static __inline void* pop_read_frame_framer(struct pt_regs* ctx, uint32_t tgid) {
  uint64_t goid = get_goid(ctx);
  if (goid == 0) {
    return NULL;
  }
  struct tgid_goid_t tgid_goid = {};
  tgid_goid.tgid = tgid;
  tgid_goid.goid = goid;

  void** framer_ptr = active_read_frame_framer_map.lookup(&tgid_goid);
  if (framer_ptr == NULL) {
    return NULL;
  }
  void* result = *framer_ptr;
  active_read_frame_framer_map.delete(&tgid_goid);
  return result;
}

// Probes golang.org/x/net/http2.Framer for payload.
//
// As a proxy for the return probe on ReadFrame(), we currently probe checkFrameOrder,
// since return probes don't work for Go.
//
// Function signature:
//   func (fr *Framer) checkFrameOrder(f Frame) error
//
// Symbol:
//   golang.org/x/net/http2.(*Framer).checkFrameOrder
//
// Verified to be stable from at least go1.6 to go.1.24.
int probe_http2_framer_check_frame_order(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->http2_checkFrameOrder_fr_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2_checkFrameOrder_f_loc, 0);

  // Required member offsets.
  REQUIRE_SYMADDR(symaddrs->FrameHeader_Type_offset, 0);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_Flags_offset, 0);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_StreamID_offset, 0);
  REQUIRE_SYMADDR(symaddrs->DataFrame_data_offset, 0);

  // ---------------------------------------------
  // Extract arguments
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* framer_ptr = NULL;
  assign_arg(&framer_ptr, sizeof(framer_ptr), symaddrs->http2_checkFrameOrder_fr_loc, sp, regs);

  struct go_interface frame_interface = {};
  assign_arg(&frame_interface, sizeof(frame_interface), symaddrs->http2_checkFrameOrder_f_loc, sp,
             regs);

  // ------------------------------------------------------
  // Extract members of Framer (fd)
  // ------------------------------------------------------

  int32_t fd = get_fd_from_http2_Framer(framer_ptr, symaddrs);
  if (fd == kInvalidFD) {
    return 0;
  }

  return submit_read_data_frame(
      ctx, k_probe_http2_framer_check_frame_order, tgid, fd, frame_interface.ptr,
      symaddrs->FrameHeader_Type_offset, symaddrs->FrameHeader_Flags_offset,
      symaddrs->FrameHeader_StreamID_offset, symaddrs->DataFrame_data_offset);
}

// Probes net/http.http2Framer for HTTP2 payload.
//
// As a proxy for the return probe on ReadFrame(), we currently probe checkFrameOrder,
// since return probes don't work for Go.
//
// Function signature:
//   func (fr *http2Framer) checkFrameOrder(f http2Frame) error
//
// Symbol:
//   net/http.(*http2Framer).checkFrameOrder
//
// Verified to be stable from at least go1.?? to go.1.24.
int probe_http_http2framer_check_frame_order(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->http2Framer_checkFrameOrder_fr_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2Framer_checkFrameOrder_f_loc, 0);

  // Required member offsets.
  REQUIRE_SYMADDR(symaddrs->http2FrameHeader_Type_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2FrameHeader_Flags_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2FrameHeader_StreamID_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2DataFrame_data_offset, 0);

  // ---------------------------------------------
  // Extract arguments
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* framer_ptr = NULL;
  assign_arg(&framer_ptr, sizeof(framer_ptr), symaddrs->http2Framer_checkFrameOrder_fr_loc, sp,
             regs);

  struct go_interface frame_interface = {};
  assign_arg(&frame_interface, sizeof(frame_interface), symaddrs->http2Framer_checkFrameOrder_f_loc,
             sp, regs);

  // ------------------------------------------------------
  // Extract members of Framer (fd)
  // ------------------------------------------------------

  int32_t fd = get_fd_from_http_http2Framer(framer_ptr, symaddrs);
  if (fd == kInvalidFD) {
    return 0;
  }

  return submit_read_data_frame(
      ctx, k_probe_http_http2Framer_check_frame_order, tgid, fd, frame_interface.ptr,
      symaddrs->http2FrameHeader_Type_offset, symaddrs->http2FrameHeader_Flags_offset,
      symaddrs->http2FrameHeader_StreamID_offset, symaddrs->http2DataFrame_data_offset);
}

int probe_http2_framer_read_frame_for_header(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }
  REQUIRE_LOCATION(symaddrs->http2_ReadFrameForHeader_fr_loc, 0);
  return stash_read_frame_framer(ctx, tgid, symaddrs->http2_ReadFrameForHeader_fr_loc);
}

int probe_return_http2_framer_read_frame_for_header(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }
  REQUIRE_LOCATION(symaddrs->http2_ReadFrameForHeader_retval0_loc, 0);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_Type_offset, 0);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_Flags_offset, 0);
  REQUIRE_SYMADDR(symaddrs->FrameHeader_StreamID_offset, 0);
  REQUIRE_SYMADDR(symaddrs->DataFrame_data_offset, 0);

  void* framer_ptr = pop_read_frame_framer(ctx, tgid);
  if (framer_ptr == NULL) {
    return 0;
  }

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  struct go_interface frame_interface = {};
  assign_arg(&frame_interface, sizeof(frame_interface),
             symaddrs->http2_ReadFrameForHeader_retval0_loc, sp, regs);

  int32_t fd = get_fd_from_http2_Framer(framer_ptr, symaddrs);
  if (fd == kInvalidFD) {
    return 0;
  }

  return submit_read_data_frame(
      ctx, k_probe_http2_framer_read_frame_for_header, tgid, fd, frame_interface.ptr,
      symaddrs->FrameHeader_Type_offset, symaddrs->FrameHeader_Flags_offset,
      symaddrs->FrameHeader_StreamID_offset, symaddrs->DataFrame_data_offset);
}

int probe_http_http2framer_read_frame_for_header(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }
  REQUIRE_LOCATION(symaddrs->http2Framer_ReadFrameForHeader_fr_loc, 0);
  return stash_read_frame_framer(ctx, tgid, symaddrs->http2Framer_ReadFrameForHeader_fr_loc);
}

int probe_return_http_http2framer_read_frame_for_header(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }
  REQUIRE_LOCATION(symaddrs->http2Framer_ReadFrameForHeader_retval0_loc, 0);
  REQUIRE_SYMADDR(symaddrs->http2FrameHeader_Type_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2FrameHeader_Flags_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2FrameHeader_StreamID_offset, 0);
  REQUIRE_SYMADDR(symaddrs->http2DataFrame_data_offset, 0);

  void* framer_ptr = pop_read_frame_framer(ctx, tgid);
  if (framer_ptr == NULL) {
    return 0;
  }

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  struct go_interface frame_interface = {};
  assign_arg(&frame_interface, sizeof(frame_interface),
             symaddrs->http2Framer_ReadFrameForHeader_retval0_loc, sp, regs);

  int32_t fd = get_fd_from_http_http2Framer(framer_ptr, symaddrs);
  if (fd == kInvalidFD) {
    return 0;
  }

  return submit_read_data_frame(
      ctx, k_probe_http_http2Framer_read_frame_for_header, tgid, fd, frame_interface.ptr,
      symaddrs->http2FrameHeader_Type_offset, symaddrs->http2FrameHeader_Flags_offset,
      symaddrs->http2FrameHeader_StreamID_offset, symaddrs->http2DataFrame_data_offset);
}

// Probe for the golang.org/x/net/http2 library's frame writer.
//
// Function signature:
//   func (f *Framer) WriteDataPadded(streamID uint32, endStream bool, data, pad []byte) error
//
// Symbol:
//   golang.org/x/net/http2.(*Framer).WriteDataPadded
//
// Verified to be stable from go1.7 to go.1.24.
int probe_http2_framer_write_data(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->http2_WriteDataPadded_f_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2_WriteDataPadded_streamID_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2_WriteDataPadded_endStream_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2_WriteDataPadded_data_ptr_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2_WriteDataPadded_data_len_loc, 0);

  // ---------------------------------------------
  // Extract arguments
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* framer_ptr = NULL;
  assign_arg(&framer_ptr, sizeof(framer_ptr), symaddrs->http2_WriteDataPadded_f_loc, sp, regs);

  uint32_t stream_id = 0;
  assign_arg(&stream_id, sizeof(stream_id), symaddrs->http2_WriteDataPadded_streamID_loc, sp, regs);

  bool end_stream = 0;
  assign_arg(&end_stream, sizeof(end_stream), symaddrs->http2_WriteDataPadded_endStream_loc, sp,
             regs);

  char* data_ptr = NULL;
  assign_arg(&data_ptr, sizeof(data_ptr), symaddrs->http2_WriteDataPadded_data_ptr_loc, sp, regs);

  int64_t data_len = 0;
  assign_arg(&data_len, sizeof(data_len), symaddrs->http2_WriteDataPadded_data_len_loc, sp, regs);

  // ------------------------------------------------------
  // Extract members of Framer (fd)
  // ------------------------------------------------------

  int32_t fd = get_fd_from_http2_Framer(framer_ptr, symaddrs);
  if (fd == kInvalidFD) {
    return 0;
  }

  // ---------------------------------------------
  // Submit
  // ---------------------------------------------

  go_http2_submit_data(ctx, k_probe_http2_framer_write_data, tgid, fd, kDataFrameEventWrite,
                       stream_id, end_stream, data_ptr, data_len);

  return 0;
}

// Probe for the net/http library's frame writer.
//
// Function signature:
//   func (f *http2Framer) WriteDataPadded(streamID uint32, endStream bool, data, pad []byte) error
//
// Symbol:
//   net/http.(*http2Framer).WriteDataPadded
//
// Verified to be stable from go1.?? to go.1.24.
int probe_http_http2framer_write_data(struct pt_regs* ctx) {
  uint32_t tgid = bpf_get_current_pid_tgid() >> 32;
  struct go_http2_symaddrs_t* symaddrs = http2_symaddrs_map.lookup(&tgid);
  if (symaddrs == NULL) {
    return 0;
  }

  // Required argument offsets.
  REQUIRE_LOCATION(symaddrs->http2Framer_WriteDataPadded_f_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2Framer_WriteDataPadded_streamID_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2Framer_WriteDataPadded_endStream_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2Framer_WriteDataPadded_data_ptr_loc, 0);
  REQUIRE_LOCATION(symaddrs->http2Framer_WriteDataPadded_data_len_loc, 0);

  // ---------------------------------------------
  // Extract arguments
  // ---------------------------------------------

  const void* sp = (const void*)ctx->sp;
  uint64_t* regs = go_regabi_regs(ctx);
  if (regs == NULL) {
    return 0;
  }

  void* framer_ptr = NULL;
  assign_arg(&framer_ptr, sizeof(framer_ptr), symaddrs->http2Framer_WriteDataPadded_f_loc, sp,
             regs);

  uint32_t stream_id = 0;
  assign_arg(&stream_id, sizeof(stream_id), symaddrs->http2Framer_WriteDataPadded_streamID_loc, sp,
             regs);

  bool end_stream = 0;
  assign_arg(&end_stream, sizeof(end_stream), symaddrs->http2Framer_WriteDataPadded_endStream_loc,
             sp, regs);

  char* data_ptr = NULL;
  assign_arg(&data_ptr, sizeof(data_ptr), symaddrs->http2Framer_WriteDataPadded_data_ptr_loc, sp,
             regs);

  int64_t data_len = 0;
  assign_arg(&data_len, sizeof(data_len), symaddrs->http2Framer_WriteDataPadded_data_len_loc, sp,
             regs);

  // ------------------------------------------------------
  // Extract members of Framer (fd)
  // ------------------------------------------------------

  int32_t fd = get_fd_from_http_http2Framer(framer_ptr, symaddrs);
  if (fd == kInvalidFD) {
    return 0;
  }

  // ---------------------------------------------
  // Submit
  // ---------------------------------------------

  go_http2_submit_data(ctx, k_probe_http_http2Framer_write_data, tgid, fd, kDataFrameEventWrite,
                       stream_id, end_stream, data_ptr, data_len);
  return 0;
}
