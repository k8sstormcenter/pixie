#!/usr/bin/env python3
# Copyright 2018- The Pixie Authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0
"""Explicit PEM Performance & Bug KPI Harness + Metrics Sink.

Parses Pixie Stirling / PEM Bazel test logs, JUnit XMLs, wrapper perf logs,
kprobe/uprobe debugfs snapshots, and optional cluster telemetry JSON — either
from a local CI artifact directory or directly from a GitHub Actions run
(`--from-gh-run <run_id>`) — evaluates regression gates, and optionally pushes
`PemRun` + `PemTargetMetric` instances to an external metrics sink.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request
import uuid
import xml.etree.ElementTree as ET
import zipfile
from typing import Any

DEFAULT_KG_URL = ""
DEFAULT_KG_TOKEN = ""
DEFAULT_REPO = "k8sstormcenter/pixie"
VOCAB = "https://kg.agents.local/vocab/"
INST_PREFIX = "https://kg.agents.local/api/instances/"
UUID_NS = uuid.UUID("6f1d4b2e-0000-4000-8000-000000000001")

VALID_SUITES = ("clang", "qemu-bpf", "kernel-matrix", "perf-loss", "k3s-live", "uprobe-stress")

RESULTS_RE = re.compile(
    r"^(?P<config>\S+)\s+(?P<kernel>\S+)\s+(?P<target>//\S+)\s+"
    r"(?P<status>PASSED|FAILED|FLAKY|TIMEOUT|NO STATUS|NO RESULT)"
    r"(?:.*?\bin\s+(?P<dur>[0-9.]+)s)?\s*$"
)
DEPLOYED_PROBES_RE = re.compile(r"Number of (?:kprobes|uprobes) deployed\s*=\s*(\d+)")
DEPLOYED_BANNER_RE = re.compile(
    r"Probes successfully deployed|Stack trace profiling sampling probe successfully deployed"
)
SKIPPED_PROBE_RE = re.compile(r"could not attach probe\b.*?\bskipping\b", re.IGNORECASE)
PROBE_STATUS_RE = re.compile(
    r"\[probe_status\].*?tracepoint:\[(?P<tp>[^\]]*)\]\s*status:\[(?P<status>-?\d+)\]"
    r"(?:\s*error:\[(?P<err>[^\]]*)\])?(?:\s*info:\[(?P<info>\{.*?\})\])?"
)
PROBE_ERROR_RE = re.compile(
    r"(?:bpf:\s*(?:Failed to load program|Argument list too long)|"
    r"Unable to initialize BCC BPF program|"
    r"Program too large \(\d+ insns\)|"
    r"Failed to load [A-Za-z0-9_]+:\s*-\d+|"
    r"Failed to attach (?:GoTLS|HTTP2|gRPC-C|OpenSSL|WolfSSL) [Uu]?[Pp]robes?|"
    r"Failed to attach gRPC-C probe|"
    r"Failed to attach a data parser parse probe|"
    r"Attaching .*? uprobes .*? failed|"
    r"Unable to detach (?:uprobe|kprobe)|"
    r"Wasn't able to remove all Stirling probes|"
    r"No kprobes deployed)"
)
UPROBE_DETACH_ERROR_RE = re.compile(
    r"(?:Failed to detach uprobe|Unable to detach (?:uprobe|kprobe)|failed to close perf event FDs)",
    re.IGNORECASE,
)
GO_SYMADDR_WARN_RE = re.compile(r"Cannot deploy Go uprobes on binary")
PERF_LOSS_LINE_RE = re.compile(
    r"(?:perf buffer lost|ringbuf[ _]events[ _]lost[:=]?|Lost)\s+(\d+)\s*(?:events|samples|records)?",
    re.IGNORECASE,
)
PARSE_ERR_LINE_RE = re.compile(
    r"(?:Failed to parse [A-Za-z0-9_-]+ (?:frame|message|packet)|parse_errors?\s*[:=]\s*(\d+))",
    re.IGNORECASE,
)
CPU_USAGE_RE = re.compile(
    r"CPU usage:\s*[0-9.]+%\s*user,\s*[0-9.]+%\s*system,\s*([0-9.]+)%\s*total"
)
RSS_MIB_RE = re.compile(r"\b(?:pem_rss_mib|rss_mib|RSS)\s*[:=]\s*([0-9.]+)\s*(?:MiB)?", re.IGNORECASE)
RSS_KB_RE = re.compile(r"Maximum resident set size \(kbytes\):\s*(\d+)")
MAP_LEAK_RE = re.compile(
    r"(?:(\d+)\s+(?:write|read|map|bpf)\s+entries\s+left\s+behind|leaked_bpf_maps\s*[:=]\s*(\d+))",
    re.IGNORECASE,
)
KPI_KV_RE = re.compile(r"PEM_KPI:\s*(.+)")
PIXIE_FTRACE_RE = re.compile(r"(?:__pixie__|(?:^|[:/])(?:p|r)_[A-Za-z0-9_]+)")
SHARD_SUFFIX_RE = re.compile(r"/(?:shard_\d+_of_\d+|test_attempts/attempt_\d+)$")
HEX_SHA_RE = re.compile(r"^[0-9a-f]{12,40}$")


def normalize_timestamp(ts: str | None = None) -> str:
    if not ts:
        return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    clean = ts.strip()
    if clean.endswith("Z"):
        clean = clean[:-1] + "+00:00"
    try:
        dt = datetime.fromisoformat(clean).astimezone(timezone.utc)
        return dt.strftime("%Y-%m-%dT%H:%M:%SZ")
    except ValueError:
        return clean[:19] + "Z" if len(clean) >= 19 else clean


def classify_protocol(target: str) -> str:
    t = target.lower()
    if any(x in t for x in ("carnot", "clickhouse", "chtls")):
        return "carnot_chtls"
    if any(x in t for x in ("bpftrace", "pxtrace", "dentry")):
        return "bpftrace"
    if any(
        x in t
        for x in (
            "uprobe_manager",
            "probe_cleaner",
            "kprobe_leak",
            "bpf_map_leak",
            "bcc_wrapper",
            "probe_lifecycle",
            "stirling_error",
            "probe_status",
        )
    ):
        return "probe_lifecycle"
    if "gotls" in t or "go_tls" in t:
        return "tls_gotls"
    if "wolfssl" in t:
        return "tls_wolfssl"
    if any(x in t for x in ("openssl", "tls_trace", "/tls:", "/ssl", ":tls_")):
        return "tls_openssl"
    if "grpc" in t:
        return "grpc"
    if "http2" in t or ":h2" in t or "/http2" in t:
        return "http2"
    if "mux" not in t and any(x in t for x in ("websocket", "/ws/", "/ws:", ":ws_", "_ws_")):
        return "ws"
    if "http" in t:
        return "http"
    if "dns" in t:
        return "dns"
    if "kafka" in t:
        return "kafka"
    if any(x in t for x in ("postgres", "pgsql", "/pg:", ":pg_", "_pg_")):
        return "pg"
    if "redis" in t:
        return "redis"
    if "mysql" in t:
        return "mysql"
    return "other"


def extract_pixie_ftrace_probes(text: str) -> set[str]:
    probes: set[str] = set()
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        ident = line.split()[0]
        if PIXIE_FTRACE_RE.search(ident):
            probes.add(ident)
    return probes


def compute_probe_leaks(before_text: str | None, after_text: str | None) -> int:
    if after_text is None:
        return 0
    after_set = extract_pixie_ftrace_probes(after_text)
    if before_text is None:
        return len(after_set)
    before_set = extract_pixie_ftrace_probes(before_text)
    return max(0, len(after_set - before_set))


def parse_log_metrics(text: str) -> dict[str, Any]:
    deployed_counts = [int(m.group(1)) for m in DEPLOYED_PROBES_RE.finditer(text)]
    probes_attached = (
        sum(deployed_counts)
        if deployed_counts
        else len(DEPLOYED_BANNER_RE.findall(text))
    )
    probes_skipped = len(SKIPPED_PROBE_RE.findall(text))
    probe_errors = 0
    uprobe_detach_err_regex = 0
    uprobe_detach_err_kv = 0
    leaked_perf_fds_kv = 0
    survival_pcts: list[float] = []
    dup_factors: list[float] = []
    churn_cycles_kv = 0
    map_deltas: list[int] = []
    fd_deltas: list[int] = []
    rss_deltas: list[float] = []
    split_header_queries_kv: list[int] = []
    go_symaddr_regex = 0
    go_symaddr_kv = 0
    events_lost = 0
    parse_errors = 0
    map_leaks = 0
    cpu_samples: list[float] = []
    rss_samples: list[float] = []
    kv_overrides: dict[str, float | int] = {}

    for line in text.splitlines():
        if "[probe_status]" in line:
            m = PROBE_STATUS_RE.search(line)
            if m:
                tp = m.group("tp")
                st = int(m.group("status"))
                err = m.group("err") or ""
                info_raw = m.group("info")
                info_obj: dict[str, Any] = {}
                if info_raw:
                    try:
                        info_obj = json.loads(info_raw)
                    except json.JSONDecodeError:
                        info_obj = {}
                if tp == "loss":
                    dropped = int(info_obj.get("dropped") or 0)
                    reason = str(info_obj.get("reason") or err)
                    if "unparsed" in reason:
                        parse_errors += 1
                        if dropped > 0:
                            events_lost += dropped
                    else:
                        if dropped > 0:
                            events_lost += dropped
                        else:
                            m_num = re.search(r"(?:lost|dropped)[:= ]+(\d+)", err, re.IGNORECASE)
                            events_lost += int(m_num.group(1)) if m_num else 1
                elif st != 0:
                    probes_skipped += 1
                continue

        if PROBE_ERROR_RE.search(line) and "Injected attach failure" not in line:
            probe_errors += 1

        if UPROBE_DETACH_ERROR_RE.search(line):
            uprobe_detach_err_regex += 1

        if GO_SYMADDR_WARN_RE.search(line):
            go_symaddr_regex += 1

        for m_loss in PERF_LOSS_LINE_RE.finditer(line):
            events_lost += int(m_loss.group(1))

        m_parse = PARSE_ERR_LINE_RE.search(line)
        if m_parse:
            parse_errors += int(m_parse.group(1)) if m_parse.group(1) else 1

        m_cpu = CPU_USAGE_RE.search(line)
        if m_cpu:
            cpu_samples.append(float(m_cpu.group(1)))

        m_rss = RSS_MIB_RE.search(line)
        if m_rss:
            rss_samples.append(float(m_rss.group(1)))
        else:
            m_kb = RSS_KB_RE.search(line)
            if m_kb:
                rss_samples.append(round(int(m_kb.group(1)) / 1024.0, 2))

        for m_leak in MAP_LEAK_RE.finditer(line):
            val = m_leak.group(1) or m_leak.group(2)
            if val:
                map_leaks += int(val)

        m_kv = KPI_KV_RE.search(line)
        if m_kv:
            for tok in m_kv.group(1).split():
                if "=" not in tok:
                    continue
                raw_k, raw_v = tok.split("=", 1)
                k = raw_k.strip()
                v_clean = raw_v.strip().rstrip(",;")
                try:
                    num_val: float | int = (
                        float(v_clean) if ("." in v_clean or "e" in v_clean.lower()) else int(v_clean)
                    )
                except ValueError:
                    continue
                kv_overrides[k] = num_val
                if k in ("uprobe_detach_errors", "uprobeDetachErrors"):
                    uprobe_detach_err_kv += int(num_val)
                elif k in ("leaked_perf_event_fds", "leakedPerfEventFds"):
                    leaked_perf_fds_kv += int(num_val)
                elif k in ("uprobe_survival_pct", "uprobeSurvivalPct"):
                    survival_pcts.append(float(num_val))
                elif k in ("uprobe_duplicate_factor", "uprobeDuplicateFactor"):
                    dup_factors.append(float(num_val))
                elif k in ("churn_cycles", "churn_cycles_completed", "churnCyclesCompleted"):
                    churn_cycles_kv += int(num_val)
                elif k in ("bpf_map_entries_delta", "bpfMapEntriesDelta"):
                    map_deltas.append(int(num_val))
                elif k in ("open_fds_delta", "openFdsDelta"):
                    fd_deltas.append(int(num_val))
                elif k in ("rss_delta_mib", "rssDeltaMib"):
                    rss_deltas.append(float(num_val))
                elif k in ("split_header_queries_captured", "splitHeaderQueriesCaptured"):
                    split_header_queries_kv.append(int(num_val))
                elif k in ("go_symaddr_warnings", "goSymaddrWarnings"):
                    go_symaddr_kv += int(num_val)

    return {
        "probesAttached": probes_attached,
        "probesSkipped": probes_skipped,
        "probeErrors": probe_errors,
        "uprobeDetachErrors": max(uprobe_detach_err_regex, uprobe_detach_err_kv),
        "leakedPerfEventFds": leaked_perf_fds_kv,
        "uprobeSurvivalPct": min(survival_pcts) if survival_pcts else None,
        "uprobeDuplicateFactor": (
            max(dup_factors, key=lambda x: abs(x - 1.0)) if dup_factors else None
        ),
        "churnCyclesCompleted": churn_cycles_kv,
        "bpfMapEntriesDelta": max(map_deltas) if map_deltas else None,
        "openFdsDelta": max(fd_deltas) if fd_deltas else None,
        "rssDeltaMib": max(rss_deltas) if rss_deltas else None,
        "splitHeaderQueriesCaptured": (
            sum(split_header_queries_kv) if split_header_queries_kv else None
        ),
        "goSymaddrWarnings": max(go_symaddr_regex, go_symaddr_kv),
        "eventsLost": events_lost,
        "parseErrors": parse_errors,
        "leakedBpfMaps": map_leaks,
        "pemCpuPct": max(cpu_samples) if cpu_samples else None,
        "pemRssMib": max(rss_samples) if rss_samples else None,
        "kv": kv_overrides,
    }


def parse_junit_xml(xml_path: Path) -> tuple[str, float, str]:
    try:
        root = ET.parse(xml_path).getroot()
    except ET.ParseError:
        return "FAILED", 0.0, ""

    suites = [root] if root.tag == "testsuite" else list(root.findall(".//testsuite"))
    dur = 0.0
    failed = False
    sys_outs: list[str] = []
    for s in suites:
        try:
            dur += float(s.attrib.get("time") or 0.0)
        except ValueError:
            pass
        if int(s.attrib.get("failures") or 0) > 0 or int(s.attrib.get("errors") or 0) > 0:
            failed = True
    for elem in root.iter():
        if elem.tag in ("failure", "error"):
            failed = True
        if elem.tag in ("system-out", "system-err") and elem.text:
            sys_outs.append(elem.text)
    return ("FAILED" if failed else "PASSED"), round(dur, 3), "\n".join(sys_outs)


def rel_testlog_to_target(rel_no_file: str) -> str:
    cleaned = rel_no_file.strip("/")
    while True:
        nxt = SHARD_SUFFIX_RE.sub("", cleaned)
        if nxt == cleaned:
            break
        cleaned = nxt
    if "/" in cleaned:
        pkg, name = cleaned.rsplit("/", 1)
        return f"//{pkg}:{name}"
    return f"//:{cleaned}"


def infer_kernel_from_path(path: Path, default_kernel: str) -> str:
    for part in reversed(path.parts):
        m = re.match(r"^testlogs-([0-9]+\.[0-9]+\.[0-9]+(?:-[A-Za-z0-9._-]+?)?)(?:-\d+)?$", part)
        if m:
            return m.group(1)
    return default_kernel


def discover_bundles(artifact_dir: Path) -> list[Path]:
    bundles: set[Path] = set()
    for r in artifact_dir.rglob("results.txt"):
        bundles.add(r.parent)
    for b in artifact_dir.rglob("bazel-testlogs"):
        if b.is_dir():
            bundles.add(b.parent)
    if not bundles:
        bundles.add(artifact_dir)
    return sorted(bundles)


def normalize_status(raw_status: str) -> str:
    s = raw_status.strip().upper()
    if s in ("PASSED", "FLAKY", "TIMEOUT"):
        return s
    return "FAILED"


def score_artifact_dir(
    artifact_dir: Path,
    *,
    run_id: str | None = None,
    measured_at: str | None = None,
    git_sha: str = "000000000000",
    branch: str = "local",
    workflow_run_id: str = "local",
    suite: str | None = None,
    default_kernel: str = "unknown",
    telemetry_path: Path | None = None,
    workflow_conclusion: str | None = None,
    max_events_lost: int = 0,
    max_cpu_pct: float = 10.0,
    max_rss_mib: float | None = None,
    min_kernels_passed: int = 0,
    min_churn_cycles: int = 0,
    max_map_delta: int = 0,
    max_open_fds_delta: int | None = None,
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    ts = normalize_timestamp(measured_at)
    sha12 = (git_sha or "000000000000")[:12]

    telemetry: dict[str, Any] = {}
    cand_telemetry = [telemetry_path] if telemetry_path else [
        artifact_dir / "cluster_telemetry.json",
        artifact_dir / "telemetry.json",
    ]
    for tp in cand_telemetry:
        if tp and tp.is_file():
            telemetry = json.loads(tp.read_text(encoding="utf-8"))
            break

    target_entries: dict[tuple[str, str], dict[str, Any]] = {}
    configs_seen: set[str] = set()
    kernels_seen: set[str] = set()

    for bundle in discover_bundles(artifact_dir):
        bundle_kernel = infer_kernel_from_path(bundle, default_kernel)
        results_file = bundle / "results.txt"
        if results_file.is_file():
            for line in results_file.read_text(encoding="utf-8", errors="replace").splitlines():
                m = RESULTS_RE.match(line.strip())
                if not m:
                    continue
                cfg = m.group("config")
                kern = m.group("kernel")
                tgt = m.group("target")
                st = normalize_status(m.group("status"))
                dur = float(m.group("dur")) if m.group("dur") else 0.0
                configs_seen.add(cfg)
                kernels_seen.add(kern)
                bundle_kernel = kern
                key = (kern, tgt)
                rec = target_entries.setdefault(
                    key,
                    {
                        "kernel": kern,
                        "target": tgt,
                        "status": st,
                        "durationSec": dur,
                        "logs": [],
                        "xml_dur": 0.0,
                        "has_results_status": True,
                    },
                )
                if st == "FAILED" or rec["status"] == "PASSED":
                    rec["status"] = st
                if dur > 0:
                    rec["durationSec"] = dur

        bt_root = bundle / "bazel-testlogs"
        if bt_root.is_dir():
            xml_files = sorted(bt_root.rglob("test.xml"))
            log_files = sorted(bt_root.rglob("test.log"))
            logged_dirs = {lf.parent for lf in log_files}

            for xf in xml_files:
                rel_dir = str(xf.parent.relative_to(bt_root))
                tgt = rel_testlog_to_target(rel_dir)
                xml_st, xml_dur, xml_out = parse_junit_xml(xf)
                kernels_seen.add(bundle_kernel)
                rec = target_entries.setdefault(
                    (bundle_kernel, tgt),
                    {
                        "kernel": bundle_kernel,
                        "target": tgt,
                        "status": xml_st,
                        "durationSec": 0.0,
                        "logs": [],
                        "xml_dur": 0.0,
                        "has_results_status": False,
                    },
                )
                rec["xml_dur"] += xml_dur
                if not rec["has_results_status"] and xml_st == "FAILED":
                    rec["status"] = "FAILED"
                if xf.parent not in logged_dirs and xml_out:
                    rec["logs"].append(xml_out)

            for lf in log_files:
                rel_dir = str(lf.parent.relative_to(bt_root))
                tgt = rel_testlog_to_target(rel_dir)
                kernels_seen.add(bundle_kernel)
                rec = target_entries.setdefault(
                    (bundle_kernel, tgt),
                    {
                        "kernel": bundle_kernel,
                        "target": tgt,
                        "status": "PASSED",
                        "durationSec": 0.0,
                        "logs": [],
                        "xml_dur": 0.0,
                        "has_results_status": False,
                    },
                )
                rec["logs"].append(lf.read_text(encoding="utf-8", errors="replace"))

    wrapper_logs: list[Path] = []
    for pat in ("stirling_wrapper*.log", "s.log"):
        for p in sorted(artifact_dir.rglob(pat)):
            if "bazel-testlogs" not in p.parts:
                wrapper_logs.append(p)

    non_host_seen = sorted(k for k in kernels_seen if k and k not in ("unknown", "host"))
    sorted_kernels = non_host_seen or sorted(k for k in kernels_seen if k and k != "unknown")
    if telemetry.get("kernel"):
        run_kernel = str(telemetry["kernel"])
    elif len(sorted_kernels) > 1:
        run_kernel = f"matrix-{len(sorted_kernels)}x"
    elif len(sorted_kernels) == 1:
        run_kernel = sorted_kernels[0]
    elif suite == "k3s-live" or telemetry.get("suite") == "k3s-live":
        run_kernel = "k3s"
    else:
        run_kernel = default_kernel

    if suite and suite in VALID_SUITES:
        run_suite = suite
    elif telemetry.get("suite") in VALID_SUITES:
        run_suite = str(telemetry["suite"])
    elif telemetry and not target_entries and not wrapper_logs:
        run_suite = "k3s-live"
    elif wrapper_logs and not target_entries:
        run_suite = "perf-loss"
    elif len(sorted_kernels) > 1:
        run_suite = "kernel-matrix"
    elif configs_seen == {"clang"}:
        run_suite = "clang"
    else:
        run_suite = "qemu-bpf"

    if not run_id:
        prefix = f"gh-{workflow_run_id}" if workflow_run_id != "local" else f"local-{sha12[:8]}"
        kern_slug = re.sub(r"[^A-Za-z0-9._-]+", "-", run_kernel)
        run_id = f"{prefix}-{kern_slug}"

    target_Overrides = telemetry.get("targets") or {}
    target_metrics: list[dict[str, Any]] = []

    total_probes_attached = 0
    total_probes_skipped = 0
    total_probe_errors = 0
    total_uprobe_detach_errors = 0
    total_leaked_perf_fds = 0
    total_churn_cycles = 0
    total_go_symaddr_warnings = 0
    total_events_lost = 0
    total_map_leaks = 0
    survival_values: list[float] = []
    dup_factor_values: list[float] = []
    map_delta_values: list[int] = []
    fd_delta_values: list[int] = []
    rss_delta_values: list[float] = []
    split_header_values: list[int] = []
    cpu_values: list[float] = []
    rss_values: list[float] = []
    run_kv: dict[str, float | int] = {}

    def accumulate_parsed(parsed_obj: dict[str, Any]) -> None:
        nonlocal total_probes_attached, total_probes_skipped, total_probe_errors
        nonlocal total_uprobe_detach_errors, total_leaked_perf_fds, total_churn_cycles
        nonlocal total_go_symaddr_warnings, total_events_lost
        total_probes_attached += parsed_obj["probesAttached"]
        total_probes_skipped += parsed_obj["probesSkipped"]
        total_probe_errors += parsed_obj["probeErrors"]
        total_uprobe_detach_errors += parsed_obj["uprobeDetachErrors"]
        total_leaked_perf_fds += parsed_obj["leakedPerfEventFds"]
        total_churn_cycles += parsed_obj["churnCyclesCompleted"]
        total_go_symaddr_warnings += parsed_obj["goSymaddrWarnings"]
        total_events_lost += parsed_obj["eventsLost"]
        if parsed_obj["uprobeSurvivalPct"] is not None:
            survival_values.append(float(parsed_obj["uprobeSurvivalPct"]))
        if parsed_obj["uprobeDuplicateFactor"] is not None:
            dup_factor_values.append(float(parsed_obj["uprobeDuplicateFactor"]))
        if parsed_obj["bpfMapEntriesDelta"] is not None:
            map_delta_values.append(int(parsed_obj["bpfMapEntriesDelta"]))
        if parsed_obj["openFdsDelta"] is not None:
            fd_delta_values.append(int(parsed_obj["openFdsDelta"]))
        if parsed_obj["rssDeltaMib"] is not None:
            rss_delta_values.append(float(parsed_obj["rssDeltaMib"]))
        if parsed_obj["splitHeaderQueriesCaptured"] is not None:
            split_header_values.append(int(parsed_obj["splitHeaderQueriesCaptured"]))
        if parsed_obj["pemCpuPct"] is not None:
            cpu_values.append(parsed_obj["pemCpuPct"])
        if parsed_obj["pemRssMib"] is not None:
            rss_values.append(parsed_obj["pemRssMib"])

    for (kern, tgt), rec in sorted(target_entries.items()):
        combined_log = "\n".join(rec["logs"])
        parsed = parse_log_metrics(combined_log)
        dur = rec["durationSec"] if rec["durationSec"] > 0 else round(rec["xml_dur"], 3)
        proto = classify_protocol(tgt)
        kv = parsed["kv"]
        run_kv.update(kv)
        accumulate_parsed(parsed)

        map_leak_cnt = parsed["leakedBpfMaps"]
        if (
            rec["status"] in ("FAILED", "TIMEOUT")
            and parsed["probeErrors"] == 0
            and ("map_leak" in tgt.lower() or "args_map" in tgt.lower())
        ):
            map_leak_cnt = max(1, map_leak_cnt)
        total_map_leaks += map_leak_cnt

        t_ovr = target_Overrides.get(tgt) or target_Overrides.get(proto) or {}
        capture_pct = t_ovr.get("capturePct", kv.get("capture_pct"))
        pod_attr_pct = t_ovr.get("podAttributionPct", kv.get("pod_attribution_pct"))
        tls_rows = t_ovr.get("tlsEncryptedRows", kv.get("tls_encrypted_rows"))
        client_rows = t_ovr.get("clientSideRows", kv.get("client_side_rows"))
        server_rows = t_ovr.get("serverSideRows", kv.get("server_side_rows"))

        target_metrics.append(
            {
                "runId": run_id,
                "measuredAt": ts,
                "gitSha": sha12,
                "branch": branch,
                "kernel": kern,
                "target": tgt,
                "protocol": proto,
                "status": rec["status"],
                "durationSec": round(float(dur), 3),
                "probesSkipped": int(parsed["probesSkipped"]),
                "eventsLost": int(parsed["eventsLost"]),
                "parseErrors": int(parsed["parseErrors"]),
                "capturePct": float(capture_pct) if capture_pct is not None else None,
                "podAttributionPct": float(pod_attr_pct) if pod_attr_pct is not None else None,
                "tlsEncryptedRows": int(tls_rows) if tls_rows is not None else None,
                "clientSideRows": int(client_rows) if client_rows is not None else None,
                "serverSideRows": int(server_rows) if server_rows is not None else None,
            }
        )

    for wl in wrapper_logs:
        w_parsed = parse_log_metrics(wl.read_text(encoding="utf-8", errors="replace"))
        accumulate_parsed(w_parsed)
        total_map_leaks += w_parsed["leakedBpfMaps"]
        run_kv.update(w_parsed["kv"])
        if not target_entries:
            label = f"//stirling/wrapper:{wl.parent.name if wl.parent != artifact_dir else wl.stem}"
            st = "FAILED" if (w_parsed["eventsLost"] > max_events_lost or w_parsed["probesSkipped"] > 0) else "PASSED"
            target_metrics.append(
                {
                    "runId": run_id,
                    "measuredAt": ts,
                    "gitSha": sha12,
                    "branch": branch,
                    "kernel": run_kernel,
                    "target": label,
                    "protocol": "http",
                    "status": st,
                    "durationSec": 0.0,
                    "probesSkipped": int(w_parsed["probesSkipped"]),
                    "eventsLost": int(w_parsed["eventsLost"]),
                    "parseErrors": int(w_parsed["parseErrors"]),
                    "capturePct": None,
                    "podAttributionPct": None,
                    "tlsEncryptedRows": None,
                    "clientSideRows": None,
                    "serverSideRows": None,
                }
            )

    def read_first(name: str) -> str | None:
        direct = artifact_dir / name
        if direct.is_file():
            return direct.read_text(encoding="utf-8", errors="replace")
        matches = sorted(artifact_dir.rglob(name))
        return matches[0].read_text(encoding="utf-8", errors="replace") if matches else None

    leaked_kprobes = compute_probe_leaks(
        read_first("kprobe_events_before.txt"),
        read_first("kprobe_events_after.txt"),
    )
    leaked_uprobes = compute_probe_leaks(
        read_first("uprobe_events_before.txt"),
        read_first("uprobe_events_after.txt"),
    )

    if "leakedKprobes" in telemetry:
        leaked_kprobes = int(telemetry["leakedKprobes"])
    if "leakedUprobes" in telemetry:
        leaked_uprobes = int(telemetry["leakedUprobes"])
    if "leakedBpfMaps" in telemetry:
        total_map_leaks = int(telemetry["leakedBpfMaps"])
    if "leakedPerfEventFds" in telemetry:
        total_leaked_perf_fds = int(telemetry["leakedPerfEventFds"])
    if "probesAttached" in telemetry:
        total_probes_attached = int(telemetry["probesAttached"])
    if "probesSkipped" in telemetry:
        total_probes_skipped = int(telemetry["probesSkipped"])
    if "probeErrors" in telemetry:
        total_probe_errors = int(telemetry["probeErrors"])
    if "uprobeDetachErrors" in telemetry:
        total_uprobe_detach_errors = int(telemetry["uprobeDetachErrors"])
    if "goSymaddrWarnings" in telemetry:
        total_go_symaddr_warnings = int(telemetry["goSymaddrWarnings"])
    if "ringbufEventsLost" in telemetry:
        total_events_lost = int(telemetry["ringbufEventsLost"])
    if "churnCyclesCompleted" in telemetry:
        total_churn_cycles = int(telemetry["churnCyclesCompleted"])
    elif "churnCycles" in telemetry:
        total_churn_cycles = int(telemetry["churnCycles"])

    uprobe_survival_pct = (
        float(telemetry["uprobeSurvivalPct"])
        if telemetry.get("uprobeSurvivalPct") is not None
        else (min(survival_values) if survival_values else None)
    )
    uprobe_duplicate_factor = (
        float(telemetry["uprobeDuplicateFactor"])
        if telemetry.get("uprobeDuplicateFactor") is not None
        else (max(dup_factor_values, key=lambda x: abs(x - 1.0)) if dup_factor_values else None)
    )
    bpf_map_entries_delta = (
        int(telemetry["bpfMapEntriesDelta"])
        if telemetry.get("bpfMapEntriesDelta") is not None
        else (max(map_delta_values) if map_delta_values else 0)
    )
    open_fds_delta_reported = telemetry.get("openFdsDelta") is not None or bool(fd_delta_values)
    open_fds_delta = (
        int(telemetry["openFdsDelta"])
        if telemetry.get("openFdsDelta") is not None
        else (max(fd_delta_values) if fd_delta_values else 0)
    )
    rss_delta_mib = (
        round(float(telemetry["rssDeltaMib"]), 2)
        if telemetry.get("rssDeltaMib") is not None
        else (round(max(rss_delta_values), 2) if rss_delta_values else None)
    )
    split_header_queries = (
        int(telemetry["splitHeaderQueriesCaptured"])
        if telemetry.get("splitHeaderQueriesCaptured") is not None
        else (sum(split_header_values) if split_header_values else None)
    )

    targets_total = len(target_metrics)
    targets_failed = sum(1 for m in target_metrics if m["status"] in ("FAILED", "TIMEOUT"))
    targets_passed = targets_total - targets_failed
    if targets_total > 0:
        pass_rate_pct = round(100.0 * targets_passed / targets_total, 2)
    else:
        pass_rate_pct = 0.0 if workflow_conclusion in ("failure", "cancelled", "timed_out") else 100.0

    per_kernel_statuses: dict[str, list[str]] = {}
    for tm in target_metrics:
        per_kernel_statuses.setdefault(tm["kernel"], []).append(tm["status"])
    real_target_kernels = [
        k for k in sorted(per_kernel_statuses) if k and k not in ("unknown", "host")
    ]
    non_unknown_kernels = [k for k in sorted(per_kernel_statuses) if k and k != "unknown"]
    if real_target_kernels:
        counted_kernels = real_target_kernels
    elif non_unknown_kernels:
        counted_kernels = non_unknown_kernels
    else:
        counted_kernels = sorted(per_kernel_statuses.keys())

    if counted_kernels:
        kernels_tested = len(counted_kernels)
        kernels_passed = sum(
            1
            for k in counted_kernels
            if per_kernel_statuses[k]
            and all(s not in ("FAILED", "TIMEOUT") for s in per_kernel_statuses[k])
        )
    elif telemetry and run_kernel not in ("", "unknown"):
        kernels_tested = 1
        kernels_passed = 0 if workflow_conclusion in ("failure", "cancelled", "timed_out") else 1
    else:
        kernels_tested = 0
        kernels_passed = 0

    if "kernelsTested" in telemetry:
        kernels_tested = int(telemetry["kernelsTested"])
    if "kernelsPassed" in telemetry:
        kernels_passed = int(telemetry["kernelsPassed"])

    pem_cpu_pct = (
        float(telemetry["pemCpuPct"])
        if telemetry.get("pemCpuPct") is not None
        else (max(cpu_values) if cpu_values else None)
    )
    pem_rss_mib = (
        float(telemetry["pemRssMib"])
        if telemetry.get("pemRssMib") is not None
        else (max(rss_values) if rss_values else None)
    )
    protocol_loss_pct = telemetry.get("protocolLossPct", run_kv.get("protocol_loss_pct"))
    pod_attr_pct = telemetry.get("podAttributionPct", run_kv.get("pod_attribution_pct"))
    tls_enc_rows = telemetry.get("tlsEncryptedRows", run_kv.get("tls_encrypted_rows"))

    pem_run: dict[str, Any] = {
        "runId": run_id,
        "measuredAt": ts,
        "gitSha": sha12,
        "branch": branch,
        "workflowRunId": str(workflow_run_id),
        "suite": run_suite,
        "kernel": run_kernel,
        "kernelsTested": kernels_tested,
        "kernelsPassed": kernels_passed,
        "targetsTotal": targets_total,
        "targetsPassed": targets_passed,
        "targetsFailed": targets_failed,
        "passRatePct": pass_rate_pct,
        "probesAttached": total_probes_attached,
        "probesSkipped": total_probes_skipped,
        "probeErrors": total_probe_errors,
        "uprobeDetachErrors": total_uprobe_detach_errors,
        "goSymaddrWarnings": total_go_symaddr_warnings,
        "leakedKprobes": leaked_kprobes,
        "leakedUprobes": leaked_uprobes,
        "leakedBpfMaps": total_map_leaks,
        "leakedPerfEventFds": total_leaked_perf_fds,
        "leakedTotal": leaked_kprobes + leaked_uprobes + total_map_leaks + total_leaked_perf_fds,
        "uprobeSurvivalPct": uprobe_survival_pct,
        "uprobeDuplicateFactor": uprobe_duplicate_factor,
        "churnCyclesCompleted": total_churn_cycles,
        "bpfMapEntriesDelta": bpf_map_entries_delta,
        "openFdsDelta": open_fds_delta,
        "rssDeltaMib": rss_delta_mib,
        "splitHeaderQueriesCaptured": split_header_queries,
        "ringbufEventsLost": total_events_lost,
        "pemCpuPct": round(float(pem_cpu_pct), 2) if pem_cpu_pct is not None else None,
        "pemRssMib": round(float(pem_rss_mib), 2) if pem_rss_mib is not None else None,
        "protocolLossPct": round(float(protocol_loss_pct), 2) if protocol_loss_pct is not None else None,
        "podAttributionPct": round(float(pod_attr_pct), 2) if pod_attr_pct is not None else None,
        "tlsEncryptedRows": int(tls_enc_rows) if tls_enc_rows is not None else None,
        "gateStatus": "PASS",
        "failReason": "-",
    }

    effective_max_open_fds = (
        0 if (max_open_fds_delta is None and open_fds_delta_reported) else max_open_fds_delta
    )
    gate_status, fail_reason = evaluate_gates(
        pem_run,
        max_events_lost=max_events_lost,
        max_cpu_pct=max_cpu_pct,
        max_rss_mib=max_rss_mib,
        min_kernels_passed=min_kernels_passed,
        min_churn_cycles=min_churn_cycles,
        max_map_delta=max_map_delta,
        max_open_fds_delta=effective_max_open_fds,
        workflow_conclusion=workflow_conclusion,
    )
    pem_run["gateStatus"] = gate_status
    pem_run["failReason"] = fail_reason
    return pem_run, target_metrics


def evaluate_gates(
    pem_run: dict[str, Any],
    *,
    max_events_lost: int = 0,
    max_cpu_pct: float = 10.0,
    max_rss_mib: float | None = None,
    min_kernels_passed: int = 0,
    min_churn_cycles: int = 0,
    max_map_delta: int = 0,
    max_open_fds_delta: int | None = None,
    workflow_conclusion: str | None = None,
) -> tuple[str, str]:
    reasons: list[str] = []
    if pem_run["targetsFailed"] > 0:
        reasons.append(f"targetsFailed={pem_run['targetsFailed']}")
    kernels_passed = pem_run.get("kernelsPassed", 0)
    if min_kernels_passed > 0 and kernels_passed < min_kernels_passed:
        reasons.append(f"kernelsPassed={kernels_passed}<{min_kernels_passed}")
    if pem_run["probesSkipped"] > 0:
        reasons.append(f"probesSkipped={pem_run['probesSkipped']}")
    if pem_run["probeErrors"] > 0:
        reasons.append(f"probeErrors={pem_run['probeErrors']}")
    uprobe_detach_errors = pem_run.get("uprobeDetachErrors", 0)
    if uprobe_detach_errors > 0:
        reasons.append(f"uprobeDetachErrors={uprobe_detach_errors}")
    if pem_run["leakedKprobes"] > 0:
        reasons.append(f"leakedKprobes={pem_run['leakedKprobes']}")
    if pem_run["leakedUprobes"] > 0:
        reasons.append(f"leakedUprobes={pem_run['leakedUprobes']}")
    if pem_run["leakedBpfMaps"] > 0:
        reasons.append(f"leakedBpfMaps={pem_run['leakedBpfMaps']}")
    leaked_perf_fds = pem_run.get("leakedPerfEventFds", 0)
    if leaked_perf_fds > 0:
        reasons.append(f"leakedPerfEventFds={leaked_perf_fds}")
    survival_pct = pem_run.get("uprobeSurvivalPct")
    if survival_pct is not None and survival_pct < 100.0:
        reasons.append(f"uprobeSurvivalPct={survival_pct}<100.0")
    dup_factor = pem_run.get("uprobeDuplicateFactor")
    if dup_factor is not None and abs(dup_factor - 1.0) > 1e-6:
        reasons.append(f"uprobeDuplicateFactor={dup_factor}!=1.0")
    churn_cycles = pem_run.get("churnCyclesCompleted", 0)
    if churn_cycles < min_churn_cycles:
        reasons.append(f"churnCyclesCompleted={churn_cycles}<{min_churn_cycles}")
    map_delta = pem_run.get("bpfMapEntriesDelta", 0)
    if map_delta > max_map_delta:
        reasons.append(f"bpfMapEntriesDelta={map_delta}>{max_map_delta}")
    open_fds_delta = pem_run.get("openFdsDelta", 0)
    effective_fd_limit = 0 if max_open_fds_delta is None else max_open_fds_delta
    if open_fds_delta > effective_fd_limit:
        reasons.append(f"openFdsDelta={open_fds_delta}>{effective_fd_limit}")
    if pem_run["ringbufEventsLost"] > max_events_lost:
        reasons.append(f"ringbufEventsLost={pem_run['ringbufEventsLost']}>{max_events_lost}")
    cpu = pem_run.get("pemCpuPct")
    if cpu is not None and cpu > max_cpu_pct:
        reasons.append(f"pemCpuPct={cpu}>{max_cpu_pct}")
    rss = pem_run.get("pemRssMib")
    if max_rss_mib is not None and rss is not None and rss > max_rss_mib:
        reasons.append(f"pemRssMib={rss}>{max_rss_mib}")
    if pem_run["targetsTotal"] == 0 and workflow_conclusion in ("failure", "cancelled", "timed_out"):
        reasons.append(f"workflow={workflow_conclusion}")
    if reasons:
        return "FAIL", "; ".join(reasons)
    return "PASS", "-"


def gh_api_bytes(endpoint: str) -> bytes:
    proc = subprocess.run(
        ["gh", "api", endpoint],
        capture_output=True,
        check=True,
    )
    return proc.stdout


def score_from_gh_run(
    gh_run_id: str,
    *,
    repo: str = DEFAULT_REPO,
    run_id: str | None = None,
    suite: str | None = None,
    max_events_lost: int = 0,
    max_cpu_pct: float = 10.0,
    max_rss_mib: float | None = None,
    min_kernels_passed: int = 0,
    min_churn_cycles: int = 0,
    max_map_delta: int = 0,
    max_open_fds_delta: int | None = None,
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    meta = json.loads(gh_api_bytes(f"repos/{repo}/actions/runs/{gh_run_id}").decode("utf-8"))
    jobs_meta = json.loads(
        gh_api_bytes(f"repos/{repo}/actions/runs/{gh_run_id}/jobs?per_page=100").decode("utf-8")
    )
    arts_meta = json.loads(
        gh_api_bytes(f"repos/{repo}/actions/runs/{gh_run_id}/artifacts?per_page=100").decode("utf-8")
    )

    head_sha = str(meta.get("head_sha") or "000000000000")
    display_title = str(meta.get("display_title") or "")
    for tok in display_title.split():
        if HEX_SHA_RE.match(tok):
            head_sha = tok
            break

    head_branch = str(meta.get("head_branch") or "unknown")
    created_at = str(meta.get("created_at") or "")
    wf_name = str(meta.get("name") or "").lower()
    conclusion = str(meta.get("conclusion") or "")

    inferred_suite = suite
    if not inferred_suite:
        lower_title = display_title.lower()
        if "uprobe-stress" in wf_name or "uprobe-stress" in lower_title:
            inferred_suite = "uprobe-stress"
        elif "matrix" in wf_name or "full-matrix" in lower_title:
            inferred_suite = "kernel-matrix"
        elif "loss" in wf_name or "perf" in wf_name:
            inferred_suite = "perf-loss"
        elif display_title.startswith("clang "):
            inferred_suite = "clang"

    default_kernel = "6.8.12"
    for job in jobs_meta.get("jobs") or []:
        jname = str(job.get("name") or "")
        m_k = re.search(r"\b([456]\.\d+\.\d+)\b", jname)
        if m_k:
            default_kernel = m_k.group(1)
            break

    live_arts = [a for a in (arts_meta.get("artifacts") or []) if not a.get("expired")]
    testlog_arts = [a for a in live_arts if str(a.get("name") or "").startswith("testlogs")]
    chosen_arts = testlog_arts if testlog_arts else live_arts

    with tempfile.TemporaryDirectory(prefix=f"pem-kpi-{gh_run_id}-") as tmp:
        tmp_path = Path(tmp)
        for art in chosen_arts:
            aid = art["id"]
            aname = re.sub(r"[^A-Za-z0-9._-]+", "_", str(art.get("name") or f"art-{aid}"))
            dest = tmp_path / aname
            dest.mkdir(parents=True, exist_ok=True)
            zbytes = gh_api_bytes(f"repos/{repo}/actions/artifacts/{aid}/zip")
            with zipfile.ZipFile(io.BytesIO(zbytes)) as zf:
                zf.extractall(dest)

        return score_artifact_dir(
            tmp_path,
            run_id=run_id,
            measured_at=created_at,
            git_sha=head_sha,
            branch=head_branch,
            workflow_run_id=str(gh_run_id),
            suite=inferred_suite,
            default_kernel=default_kernel,
            workflow_conclusion=conclusion,
            max_events_lost=max_events_lost,
            max_cpu_pct=max_cpu_pct,
            max_rss_mib=max_rss_mib,
            min_kernels_passed=min_kernels_passed,
            min_churn_cycles=min_churn_cycles,
            max_map_delta=max_map_delta,
            max_open_fds_delta=max_open_fds_delta,
        )


def build_kg_instance(kind: str, key: str, props: dict[str, Any], token: str) -> tuple[str, dict[str, Any]]:
    iid = str(uuid.uuid5(UUID_NS, f"{kind}:{key}"))
    doc: dict[str, Any] = {
        "@type": [VOCAB + kind],
        VOCAB + "author": token,
        VOCAB + "domain": {"@id": INST_PREFIX + str(uuid.uuid5(UUID_NS, "domain:architecture"))},
    }
    for k, v in props.items():
        if v is not None:
            doc[VOCAB + k] = v
    return iid, doc


class MetricsSinkClient:
    def __init__(self, kg_url: str = DEFAULT_KG_URL, token: str = DEFAULT_KG_TOKEN, space: str | None = None):
        self.kg_url = kg_url.rstrip("/")
        self.token = token
        self.space = space or f"agent-{token}"

    def _request(self, method: str, path: str, payload: dict[str, Any] | None = None) -> tuple[int, str]:
        data = json.dumps(payload).encode("utf-8") if payload is not None else None
        req = urllib.request.Request(self.kg_url + path, data=data, method=method)
        req.add_header("Authorization", f"Bearer {self.token}")
        req.add_header("Accept", "application/json")
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=30) as resp:
                return resp.status, resp.read().decode("utf-8", errors="replace")
        except urllib.error.HTTPError as exc:
            return exc.code, exc.read().decode("utf-8", errors="replace")[:400]

    def upsert(self, kind: str, key: str, props: dict[str, Any]) -> tuple[str, int, str]:
        iid, doc = build_kg_instance(kind, key, props, self.token)
        st, body = self._request("POST", f"/v3/instances/{iid}?space={self.space}&returnPayload=false", doc)
        if st == 409:
            st, body = self._request("PUT", f"/v3/instances/{iid}?returnPayload=false", doc)
        return iid, st, body

    def push_all(self, pem_run: dict[str, Any], target_metrics: list[dict[str, Any]]) -> tuple[int, int]:
        tasks: list[tuple[str, str, dict[str, Any]]] = [("PemRun", pem_run["runId"], pem_run)]
        for tm in target_metrics:
            tkey = f"{tm['runId']}/{tm['kernel']}/{tm['target']}"
            tasks.append(("PemTargetMetric", tkey, tm))

        ok = 0
        bad = 0
        with ThreadPoolExecutor(max_workers=8) as pool:
            futs = [pool.submit(self.upsert, kind, key, props) for kind, key, props in tasks]
            for (kind, key, _), fut in zip(tasks, futs):
                _, st, body = fut.result()
                if st in (200, 201):
                    ok += 1
                else:
                    bad += 1
                    print(f"kg error {kind} {key}: HTTP {st} {body}", file=sys.stderr)
        return ok, bad


def render_markdown_summary(pem_run: dict[str, Any], target_metrics: list[dict[str, Any]]) -> str:
    def fmt(v: Any, suf: str = "") -> str:
        return "-" if v is None else f"{v}{suf}"

    targets_val = f"`{pem_run['targetsPassed']} / {pem_run['targetsTotal']}` (`{pem_run['passRatePct']}%`)"
    kernels_val = f"`{pem_run.get('kernelsPassed', 0)} / {pem_run.get('kernelsTested', 0)}`"
    probes_val = f"`{pem_run['probesAttached']}` / `{pem_run['probesSkipped']}`"
    leaks_val = (
        f"`{pem_run['leakedKprobes']}` / `{pem_run['leakedUprobes']}` / "
        f"`{pem_run['leakedBpfMaps']}` / `{pem_run.get('leakedPerfEventFds', 0)}`"
    )
    uprobe_val = (
        f"`{pem_run.get('uprobeDetachErrors', 0)}` / "
        f"`{fmt(pem_run.get('uprobeSurvivalPct'), '%')}` / "
        f"`{fmt(pem_run.get('uprobeDuplicateFactor'), 'x')}`"
    )
    churn_delta_val = (
        f"`{pem_run.get('churnCyclesCompleted', 0)}` / "
        f"`{pem_run.get('bpfMapEntriesDelta', 0)}` / "
        f"`{pem_run.get('openFdsDelta', 0)}`"
    )
    cpu_rss_val = f"`{fmt(pem_run['pemCpuPct'], '%')}` / `{fmt(pem_run['pemRssMib'], ' MiB')}`"
    pod_tls_val = f"`{fmt(pem_run['podAttributionPct'], '%')}` / `{fmt(pem_run['tlsEncryptedRows'])}`"
    err_warn_val = f"`{pem_run['probeErrors']}` / `{pem_run.get('goSymaddrWarnings', 0)}`"
    lines = [
        f"## PEM KPI Gate: **{pem_run['gateStatus']}** (`{pem_run['runId']}`)",
        "",
        "| Metric | Value | Gate |",
        "|---|---:|---|",
        f"| Suite / Kernel | `{pem_run['suite']}` / `{pem_run['kernel']}` | info |",
        f"| Branch / SHA | `{pem_run['branch']}` @ `{pem_run['gitSha']}` | info |",
        f"| Kernels Passed / Tested | {kernels_val} | `>= min_kernels_passed` |",
        f"| Targets Passed / Total | {targets_val} | `targetsFailed == 0` |",
        f"| Probes Attached / Skipped (`#161`) | {probes_val} | `probesSkipped == 0` |",
        f"| Probe Errors / Go Symaddr Warns | {err_warn_val} | `probeErrors == 0` |",
        f"| Uprobe Detach Errs / Survival / Dup Factor | {uprobe_val} | `0` / `100%` / `1.0x` |",
        f"| Leaked Kprobes / Uprobes / Maps / PMU FDs | {leaks_val} | `all == 0` |",
        f"| Churn Cycles / Map Delta / Open FDs Delta | {churn_delta_val} | `churn & delta gates` |",
        f"| Ringbuf Events Lost | `{pem_run['ringbufEventsLost']}` | `<= max_events_lost` |",
        f"| PEM CPU % / RSS MiB | {cpu_rss_val} | `CPU & RSS caps` |",
        f"| Pod Attribution % (`#80`) / TLS Rows | {pod_tls_val} | correlation |",
        f"| Gate Fail Reason | `{pem_run['failReason']}` | - |",
        "",
    ]
    if target_metrics:
        lines.extend(
            [
                "### Target Breakdown",
                "",
                "| Kernel | Protocol | Target | Status | Duration (s) | Skipped | Lost | Parse Errs |",
                "|---|---|---|---|---:|---:|---:|---:|",
            ]
        )
        for tm in target_metrics:
            lines.append(
                f"| `{tm['kernel']}` | `{tm['protocol']}` | `{tm['target']}` | **{tm['status']}** | "
                f"{tm['durationSec']:.1f} | {tm['probesSkipped']} | {tm['eventsLost']} | {tm['parseErrors']} |"
            )
        lines.append("")
    return "\n".join(lines)


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Pixie PEM Performance & Bug KPI Harness")
    p.add_argument("artifact_dir", nargs="?", help="Local CI artifact directory to score")
    p.add_argument("--artifact-dir", dest="artifact_dir_flag", help="Local CI artifact directory to score")
    p.add_argument("--from-gh-run", help="GitHub Actions workflow run ID to fetch and score")
    p.add_argument("--repo", default=DEFAULT_REPO, help=f"GitHub repo (default: {DEFAULT_REPO})")
    p.add_argument("--run-id", help="Explicit PemRun runId override")
    p.add_argument("--measured-at", help="ISO-8601 UTC timestamp override")
    p.add_argument("--git-sha", default=os.environ.get("GITHUB_SHA", "000000000000"))
    p.add_argument("--branch", default=os.environ.get("GITHUB_REF_NAME", "local"))
    p.add_argument("--workflow-run-id", default=os.environ.get("GITHUB_RUN_ID", "local"))
    p.add_argument("--suite", choices=VALID_SUITES, help="Explicit suite name")
    p.add_argument("--kernel", default="6.8.12", help="Default kernel version when not in results.txt")
    p.add_argument("--telemetry-json", help="Optional cluster JSON telemetry path")
    p.add_argument("--max-events-lost", type=int, default=0, help="Max allowed ringbuf events lost (default: 0)")
    p.add_argument("--max-cpu-pct", type=float, default=10.0, help="Max allowed PEM CPU %% (default: 10.0)")
    p.add_argument("--max-rss-mib", type=float, default=None, help="Optional max allowed PEM RSS MiB")
    p.add_argument("--min-kernels-passed", type=int, default=0, help="Min required passed kernels (default: 0)")
    p.add_argument("--min-churn-cycles", type=int, default=0, help="Min required process churn cycles (default: 0)")
    p.add_argument("--max-map-delta", type=int, default=0, help="Max allowed BPF map entries delta (default: 0)")
    p.add_argument(
        "--max-open-fds-delta",
        type=int,
        default=None,
        help="Max allowed open FDs delta (default: 0 when reported)",
    )
    p.add_argument("--json-out", help="Write scored summary JSON to file")
    p.add_argument("--markdown-out", help="Write Markdown table summary to file (e.g. $GITHUB_STEP_SUMMARY)")
    p.add_argument("--push-kg", action="store_true", help="Push PemRun and PemTargetMetric to PEM metrics sink")
    p.add_argument(
        "--kg-url",
        default=os.environ.get("PEM_METRICS_URL") or os.environ.get("KG_URL", DEFAULT_KG_URL),
    )
    p.add_argument(
        "--kg-token",
        default=os.environ.get("PEM_METRICS_TOKEN") or os.environ.get("KG_TOKEN", DEFAULT_KG_TOKEN),
    )
    p.add_argument(
        "--kg-space",
        default=os.environ.get("PEM_METRICS_DATASET") or os.environ.get("KG_SPACE"),
    )
    p.add_argument("--enforce-gates", action="store_true", help="Exit non-zero if regression gates FAIL")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    art_dir = args.artifact_dir_flag or args.artifact_dir

    if args.from_gh_run:
        pem_run, target_metrics = score_from_gh_run(
            args.from_gh_run,
            repo=args.repo,
            run_id=args.run_id,
            suite=args.suite,
            max_events_lost=args.max_events_lost,
            max_cpu_pct=args.max_cpu_pct,
            max_rss_mib=args.max_rss_mib,
            min_kernels_passed=args.min_kernels_passed,
            min_churn_cycles=args.min_churn_cycles,
            max_map_delta=args.max_map_delta,
            max_open_fds_delta=args.max_open_fds_delta,
        )
    elif art_dir:
        pem_run, target_metrics = score_artifact_dir(
            Path(art_dir),
            run_id=args.run_id,
            measured_at=args.measured_at,
            git_sha=args.git_sha,
            branch=args.branch,
            workflow_run_id=args.workflow_run_id,
            suite=args.suite,
            default_kernel=args.kernel,
            telemetry_path=Path(args.telemetry_json) if args.telemetry_json else None,
            max_events_lost=args.max_events_lost,
            max_cpu_pct=args.max_cpu_pct,
            max_rss_mib=args.max_rss_mib,
            min_kernels_passed=args.min_kernels_passed,
            min_churn_cycles=args.min_churn_cycles,
            max_map_delta=args.max_map_delta,
            max_open_fds_delta=args.max_open_fds_delta,
        )
    else:
        print("error: specify either an artifact directory or --from-gh-run <run_id>", file=sys.stderr)
        return 2

    summary = {"run": pem_run, "targets": target_metrics}
    if args.json_out:
        out_path = Path(args.json_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")

    md = render_markdown_summary(pem_run, target_metrics)
    if args.markdown_out:
        md_path = Path(args.markdown_out)
        md_path.parent.mkdir(parents=True, exist_ok=True)
        with md_path.open("a", encoding="utf-8") as f:
            f.write(md + "\n")
    else:
        print(md)

    if args.push_kg and args.kg_url:
        client = MetricsSinkClient(kg_url=args.kg_url, token=args.kg_token, space=args.kg_space)
        ok, bad = client.push_all(pem_run, target_metrics)
        print(f"kg: pushed {ok}/{ok + bad} instances to {client.space}")
        if bad > 0:
            return 1

    if args.enforce_gates and pem_run["gateStatus"] != "PASS":
        print(f"GATE FAILED: {pem_run['failReason']}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
