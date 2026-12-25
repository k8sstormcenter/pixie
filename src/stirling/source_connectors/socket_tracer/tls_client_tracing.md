# TLS Client Tracing

This document describes when Stirling traces client-side (`trace_role = 1`) HTTP/TLS
connections in Kubernetes clusters and which TLS client stacks produce application-level
`http_events` versus handshake/connection metadata only (`tls_events` and `conn_stats`).

## When Client-Side Tracing Is Active

By default, Stirling traces server-side (`trace_role = 2`) traffic for HTTP and HTTP/2 and
disables client-side (`trace_role = 1`) tracing when the remote IP falls inside the cluster's
`PodCIDRs` or `ServiceCIDR`. Client-side tracing **is** active when any of the following hold:

1. **External endpoints**: The remote IP is outside both `PodCIDRs` and `ServiceCIDR` (and is not
   loopback when `--treat_loopback_as_in_cluster` is enabled).
2. **Node-hosted endpoints outside `PodCIDRs`**: Host-network pods (`PodIP == HostIP`) are
   excluded from `PodCIDRs` in the metadata controller, so node IPs are not merged into
   `PodCIDRs`. Client calls from pods to node endpoints such as kubelet (`nodeIP:10250`) or
   a host-network API server (`nodeIP:6443`) remain traced as client rows.
3. **Control-plane IP exemptions (`control_plane_ips`)**: The metadata controller collects the
   `default/kubernetes` Service `ClusterIP` (e.g. `10.43.0.1`) and `default/kubernetes`
   Endpoints IPs (even when `NodeName` is empty) and propagates them to agents in
   `HeartbeatAck.update_info.control_plane_ips`. Agents treat matching `/32` or `/128` CIDR
   blocks as exempted from in-cluster client suppression so client calls to `10.43.0.1:443`
   remain traced.
4. **Explicit override**: `--stirling_conn_trace_client_side_in_cluster=true` traces all
   in-cluster client connections regardless of CIDR membership.

## Distinguishing Client and Server Rows with `trace_role`

On clusters with a self-hosted API server where both the client pod and the API server pod are
traced by Stirling, both sides emit records to `http_events`. Consumers can distinguish them
using the `trace_role` column:

| `trace_role` | Enum value | Meaning |
| --- | --- | --- |
| `1` | `kRoleClient` | Client-side observation (e.g. pod calling `default/kubernetes` Service IP or `nodeIP:6443` / `nodeIP:10250`). |
| `2` | `kRoleServer` | Server-side observation (e.g. self-hosted API server accepting connections on `:6443`). |

## TLS Client Readability Matrix

| Client TLS stack / runtime | Probe mechanism | HTTP/1.1 in `http_events` | HTTP/2 in `http_events` | Notes |
| --- | --- | --- | --- | --- |
| Go `crypto/tls` + `net/http` / `golang.org/x/net/http2` (e.g. `kubectl`, `client-go`; DWARF and stripped binaries via `pclntab` + `offsetgen`) | `go_tls_trace.c` + `go_http2_trace.c` uprobes | Yes | Yes | Full plaintext HTTP/1.1 and HTTP/2 request/response capture. |
| OpenSSL 1.1.x & OpenSSL 3.x (`libssl.so.1.1`, `libssl.so.3`, static OpenSSL binaries, Node.js) | `openssl_trace.c` uprobes on `SSL_read` / `SSL_write` | Yes | No | HTTP/2 (`curl` default ALPN `h2` against HTTPS/API servers) is **not** parsed into `http_events` because binary HTTP/2 framing and HPACK over OpenSSL uprobes are not decoded. These connections still emit `tls_events` (SNI/ALPN handshake) and `conn_stats`. |
| Static musl / `busybox wget https://` (`ssl_client`), GnuTLS, NSS, Rustls, WolfSSL, and general BoringSSL binaries (outside `libnetty_tcnative`) | No plaintext uprobe support | No | No | Emits `tls_events` (TLS handshake SNI/ALPN) and `conn_stats` only; no `http_events` payload is captured. |
