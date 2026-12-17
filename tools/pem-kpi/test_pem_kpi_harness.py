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
"""Unit tests for pem_kpi_harness.py using Python stdlib unittest only."""

from __future__ import annotations

import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock
import urllib.error
import uuid
import zipfile

_HERE = Path(__file__).resolve().parent
if str(_HERE) not in sys.path:
    sys.path.insert(0, str(_HERE))

import pem_kpi_harness as pkh  # noqa: E402


def _make_zip_bytes(files: dict[str, str]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for name, content in files.items():
            zf.writestr(name, content)
    return buf.getvalue()


class TestPemKpiHarness(unittest.TestCase):
    def test_01_skipped_probe_161_detection_and_gate_failure(self) -> None:
        log = (
            "Number of uprobes deployed = 4\n"
            "could not attach probe ssl_write_uprobe, skipping\n"
            "COULD NOT ATTACH PROBE foo_kprobe, SKIPPING\n"
        )
        metrics = pkh.parse_log_metrics(log)
        self.assertEqual(metrics["probesAttached"], 4)
        self.assertEqual(metrics["probesSkipped"], 2)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:tls_test PASSED in 1.5s\n",
                encoding="utf-8",
            )
            log_file = root / "bazel-testlogs" / "src" / "stirling" / "tls_test" / "test.log"
            log_file.parent.mkdir(parents=True, exist_ok=True)
            log_file.write_text(log, encoding="utf-8")

            pem_run, targets = pkh.score_artifact_dir(root)
            self.assertEqual(pem_run["probesSkipped"], 2)
            self.assertEqual(pem_run["gateStatus"], "FAIL")
            self.assertIn("probesSkipped=2", pem_run["failReason"])
            self.assertEqual(targets[0]["probesSkipped"], 2)

    def test_02_probe_status_attach_errors_vs_loss_gap_and_unparsed(self) -> None:
        log = (
            '[probe_status] tracepoint:[ssl_read] status:[9] error:[Unable to find offset for SSL_read]\n'
            '[probe_status] tracepoint:[loss] status:[0] error:[loss:gap] info:[{"dropped":26}]\n'
            '[probe_status] tracepoint:[loss] status:[0] error:[loss:unparsed] info:[{"reason":"loss:unparsed"}]\n'
            '[probe_status] tracepoint:[loss] status:[0] error:[loss:unparsed] '
            'info:[{"reason":"loss:unparsed","dropped":3}]\n'
        )
        metrics = pkh.parse_log_metrics(log)
        self.assertEqual(metrics["probesSkipped"], 1)
        self.assertEqual(metrics["eventsLost"], 29)
        self.assertEqual(metrics["parseErrors"], 2)

    def test_03_perf_buffer_loss_lines_and_max_events_lost_gate(self) -> None:
        log = (
            "Lost 12 samples\n"
            "perf buffer lost 5 events\n"
        )
        metrics = pkh.parse_log_metrics(log)
        self.assertEqual(metrics["eventsLost"], 17)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:http_test PASSED in 2.0s\n",
                encoding="utf-8",
            )
            lf = root / "bazel-testlogs" / "src" / "stirling" / "http_test" / "test.log"
            lf.parent.mkdir(parents=True, exist_ok=True)
            lf.write_text(log, encoding="utf-8")

            fail_run, _ = pkh.score_artifact_dir(root, max_events_lost=10)
            self.assertEqual(fail_run["ringbufEventsLost"], 17)
            self.assertEqual(fail_run["gateStatus"], "FAIL")
            self.assertIn("ringbufEventsLost=17>10", fail_run["failReason"])

            pass_run, _ = pkh.score_artifact_dir(root, max_events_lost=17)
            self.assertEqual(pass_run["ringbufEventsLost"], 17)
            self.assertEqual(pass_run["gateStatus"], "PASS")

    def test_04_kprobe_and_uprobe_leak_diff_detection_and_gate_failure(self) -> None:
        k_before = (
            "# comment line\n"
            "p:kprobes/p_existing sys_open\n"
            "p:kprobes/other_tool_probe sys_close\n"
        )
        k_after = (
            "p:kprobes/p_existing sys_open\n"
            "p:kprobes/other_tool_probe sys_close\n"
            "r:kprobes/r_leaked_sys_read sys_read\n"
        )
        u_before = "p:uprobes/__pixie__ssl_existing /usr/lib/libssl.so:0x10\n"
        u_after = (
            "p:uprobes/__pixie__ssl_existing /usr/lib/libssl.so:0x10\n"
            "p:uprobes/__pixie__ssl_leaked /usr/lib/libssl.so:0x20\n"
            "p:uprobes/non_pixie_probe /bin/app:0x30\n"
        )

        self.assertEqual(pkh.compute_probe_leaks(k_before, k_after), 1)
        self.assertEqual(pkh.compute_probe_leaks(u_before, u_after), 1)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:probe_cleaner_test PASSED in 1.0s\n",
                encoding="utf-8",
            )
            (root / "kprobe_events_before.txt").write_text(k_before, encoding="utf-8")
            (root / "kprobe_events_after.txt").write_text(k_after, encoding="utf-8")
            (root / "uprobe_events_before.txt").write_text(u_before, encoding="utf-8")
            (root / "uprobe_events_after.txt").write_text(u_after, encoding="utf-8")

            pem_run, _ = pkh.score_artifact_dir(root)
            self.assertEqual(pem_run["leakedKprobes"], 1)
            self.assertEqual(pem_run["leakedUprobes"], 1)
            self.assertEqual(pem_run["leakedTotal"], 2)
            self.assertEqual(pem_run["gateStatus"], "FAIL")
            self.assertIn("leakedKprobes=1", pem_run["failReason"])
            self.assertIn("leakedUprobes=1", pem_run["failReason"])

    def test_05_bpf_map_leak_137_log_and_failed_targets(self) -> None:
        log = "ERROR: 191 write entries left behind in map\n"
        self.assertEqual(pkh.parse_log_metrics(log)["leakedBpfMaps"], 191)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:bpf_map_leak_bpf_test FAILED in 1.0s\n"
                "qemu-bpf 6.8.12 //src/stirling:openssl_args_map_bpf_test FAILED in 1.0s\n",
                encoding="utf-8",
            )
            lf1 = root / "bazel-testlogs" / "src" / "stirling" / "bpf_map_leak_bpf_test" / "test.log"
            lf1.parent.mkdir(parents=True, exist_ok=True)
            lf1.write_text(log, encoding="utf-8")

            pem_run, _ = pkh.score_artifact_dir(root)
            # 191 from bpf_map_leak_bpf_test log + 1 inferred from failed openssl_args_map_bpf_test
            self.assertEqual(pem_run["leakedBpfMaps"], 192)
            self.assertEqual(pem_run["gateStatus"], "FAIL")
            self.assertIn("leakedBpfMaps=192", pem_run["failReason"])
            self.assertIn("targetsFailed=2", pem_run["failReason"])

    def test_06_stirling_wrapper_cpu_usage_pass_and_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            wlog = root / "stirling_wrapper_1.log"
            wlog.write_text(
                "CPU usage: 1.4% user, 3.2% system, 4.6% total\n",
                encoding="utf-8",
            )
            pass_run, targets = pkh.score_artifact_dir(root, max_cpu_pct=10.0)
            self.assertEqual(pass_run["suite"], "perf-loss")
            self.assertEqual(pass_run["pemCpuPct"], 4.6)
            self.assertEqual(pass_run["gateStatus"], "PASS")
            self.assertEqual(len(targets), 1)

            wlog.write_text(
                "CPU usage: 5.0% user, 7.5% system, 12.5% total\n",
                encoding="utf-8",
            )
            fail_run, _ = pkh.score_artifact_dir(root, max_cpu_pct=10.0)
            self.assertEqual(fail_run["pemCpuPct"], 12.5)
            self.assertEqual(fail_run["gateStatus"], "FAIL")
            self.assertIn("pemCpuPct=12.5>10.0", fail_run["failReason"])

    def test_07_classify_protocol_all_16_categories(self) -> None:
        cases = [
            ("//src/stirling/source_connectors/perf_profiler:bpftrace_test", "bpftrace"),
            ("//src/stirling/source_connectors/socket_tracer:dns_trace_test", "dns"),
            ("//src/stirling/source_connectors/socket_tracer:openssl_trace_test", "tls_openssl"),
            ("//src/stirling/source_connectors/socket_tracer:wolfssl_trace_test", "tls_wolfssl"),
            ("//src/stirling/source_connectors/socket_tracer:gotls_trace_test", "tls_gotls"),
            ("//src/stirling/source_connectors/socket_tracer:http_trace_test", "http"),
            ("//src/stirling/source_connectors/socket_tracer:http2_trace_test", "http2"),
            ("//src/stirling/source_connectors/socket_tracer:grpc_trace_test", "grpc"),
            ("//src/stirling/source_connectors/socket_tracer/protocols/websocket:ws_trace_test", "ws"),
            ("//src/stirling/source_connectors/socket_tracer:kafka_trace_test", "kafka"),
            ("//src/stirling/source_connectors/socket_tracer:postgres_trace_test", "pg"),
            ("//src/stirling/source_connectors/socket_tracer:redis_trace_test", "redis"),
            ("//src/stirling/source_connectors/socket_tracer:mysql_trace_test", "mysql"),
            ("//src/carnot/exec:chtls_test", "carnot_chtls"),
            ("//src/stirling/bpf_tools:uprobe_manager_test", "probe_lifecycle"),
            ("//src/common/base:status_test", "other"),
        ]
        seen = set()
        for target, expected in cases:
            actual = pkh.classify_protocol(target)
            self.assertEqual(actual, expected, f"target={target}")
            seen.add(actual)
        self.assertEqual(len(seen), 16)

    def test_08_multi_kernel_matrix_with_sharded_bazel_testlogs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            b1 = root / "testlogs-5.10.224-0"
            b1.mkdir()
            (b1 / "results.txt").write_text(
                "qemu-bpf 5.10.224 //src/stirling:http_test PASSED in 1.2s\n",
                encoding="utf-8",
            )

            b2 = root / "testlogs-6.8.12-1"
            b2.mkdir()
            (b2 / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:http_test PASSED in 2.3s\n",
                encoding="utf-8",
            )
            shard1 = b2 / "bazel-testlogs" / "src" / "stirling" / "http_test" / "shard_1_of_2"
            shard1.mkdir(parents=True)
            (shard1 / "test.xml").write_text(
                '<testsuite name="http" tests="1" failures="0" time="1.1"></testsuite>',
                encoding="utf-8",
            )
            (shard1 / "test.log").write_text(
                "Number of kprobes deployed = 5\n",
                encoding="utf-8",
            )

            pem_run, targets = pkh.score_artifact_dir(root)
            self.assertEqual(pem_run["suite"], "kernel-matrix")
            self.assertEqual(pem_run["kernel"], "matrix-2x")
            self.assertEqual(pem_run["targetsTotal"], 2)
            self.assertEqual(pem_run["targetsPassed"], 2)
            self.assertEqual(pem_run["probesAttached"], 5)
            self.assertEqual(pem_run["gateStatus"], "PASS")
            self.assertEqual({t["kernel"] for t in targets}, {"5.10.224", "6.8.12"})

    def test_09_pure_junit_xml_scoring_without_results_txt(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bt = root / "bazel-testlogs" / "src" / "stirling"
            d1 = bt / "dns_test"
            d1.mkdir(parents=True)
            (d1 / "test.xml").write_text(
                '<testsuites><testsuite name="dns" tests="1" failures="0" time="1.25">'
                "<testcase name=\"t1\"/></testsuite></testsuites>",
                encoding="utf-8",
            )
            d2 = bt / "mysql_test"
            d2.mkdir(parents=True)
            (d2 / "test.xml").write_text(
                '<testsuite name="mysql" tests="1" failures="1" time="0.75">'
                '<testcase name="t2"><failure message="boom">trace</failure></testcase>'
                "<system-out>Number of uprobes deployed = 3</system-out>"
                "</testsuite>",
                encoding="utf-8",
            )

            pem_run, targets = pkh.score_artifact_dir(root, default_kernel="6.8.12")
            self.assertEqual(pem_run["targetsTotal"], 2)
            self.assertEqual(pem_run["targetsPassed"], 1)
            self.assertEqual(pem_run["targetsFailed"], 1)
            self.assertEqual(pem_run["passRatePct"], 50.0)
            self.assertEqual(pem_run["probesAttached"], 3)
            self.assertEqual(pem_run["gateStatus"], "FAIL")
            self.assertIn("targetsFailed=1", pem_run["failReason"])
            by_target = {t["target"]: t for t in targets}
            self.assertEqual(by_target["//src/stirling:dns_test"]["status"], "PASSED")
            self.assertEqual(by_target["//src/stirling:mysql_test"]["status"], "FAILED")

    def test_10_cluster_telemetry_json_and_per_target_overrides(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:http_test PASSED in 1.0s\n",
                encoding="utf-8",
            )
            telemetry = {
                "suite": "k3s-live",
                "kernel": "k3s-6.8",
                "podAttributionPct": 94.5,
                "tlsEncryptedRows": 1280,
                "pemRssMib": 215.4,
                "targets": {
                    "//src/stirling:http_test": {
                        "capturePct": 99.1,
                        "podAttributionPct": 96.0,
                        "tlsEncryptedRows": 500,
                        "clientSideRows": 250,
                        "serverSideRows": 250,
                    }
                },
            }
            (root / "cluster_telemetry.json").write_text(
                json.dumps(telemetry), encoding="utf-8"
            )

            pem_run, targets = pkh.score_artifact_dir(root)
            self.assertEqual(pem_run["suite"], "k3s-live")
            self.assertEqual(pem_run["kernel"], "k3s-6.8")
            self.assertEqual(pem_run["podAttributionPct"], 94.5)
            self.assertEqual(pem_run["tlsEncryptedRows"], 1280)
            self.assertEqual(pem_run["pemRssMib"], 215.4)

            tm = targets[0]
            self.assertEqual(tm["capturePct"], 99.1)
            self.assertEqual(tm["podAttributionPct"], 96.0)
            self.assertEqual(tm["tlsEncryptedRows"], 500)
            self.assertEqual(tm["clientSideRows"], 250)
            self.assertEqual(tm["serverSideRows"], 250)

    def test_11_build_kg_instance_deterministic_uuidv5_and_jsonld(self) -> None:
        props = {
            "runId": "run-123",
            "targetsTotal": 5,
            "pemCpuPct": None,
            "tlsEncryptedRows": None,
        }
        iid1, doc1 = pkh.build_kg_instance("PemRun", "run-123", props, "ci-bot")
        iid2, _ = pkh.build_kg_instance("PemRun", "run-123", props, "ci-bot")
        self.assertEqual(iid1, iid2)
        self.assertEqual(iid1, str(uuid.uuid5(pkh.UUID_NS, "PemRun:run-123")))
        self.assertEqual(doc1["@type"], ["https://kg.agents.local/vocab/PemRun"])
        self.assertEqual(doc1[pkh.VOCAB + "author"], "ci-bot")
        self.assertEqual(doc1[pkh.VOCAB + "targetsTotal"], 5)
        self.assertNotIn(pkh.VOCAB + "pemCpuPct", doc1)
        self.assertNotIn(pkh.VOCAB + "tlsEncryptedRows", doc1)

        _, tm_doc = pkh.build_kg_instance(
            "PemTargetMetric",
            "run-123/6.8.12///src/stirling:http_test",
            {"target": "//src/stirling:http_test", "capturePct": None},
            "ci-bot",
        )
        self.assertEqual(tm_doc["@type"], ["https://kg.agents.local/vocab/PemTargetMetric"])
        self.assertNotIn(pkh.VOCAB + "capturePct", tm_doc)

    def test_12_metrics_sink_client_upsert_409_fallback_post_to_put(self) -> None:
        seen_requests: list[tuple[str, str]] = []

        class FakeResp:
            status = 200

            def __enter__(self) -> "FakeResp":
                return self

            def __exit__(self, *args: object) -> None:
                return None

            def read(self) -> bytes:
                return b'{"updated":true}'

        def fake_urlopen(req: object, timeout: int = 30) -> FakeResp:
            method = req.get_method()  # type: ignore[attr-defined]
            url = req.full_url  # type: ignore[attr-defined]
            seen_requests.append((method, url))
            if method == "POST":
                raise urllib.error.HTTPError(
                    url, 409, "Conflict", {}, io.BytesIO(b"already exists")  # type: ignore[arg-type]
                )
            return FakeResp()

        client = pkh.MetricsSinkClient(kg_url="http://kg.local", token="tok", space="agent-tok")
        with mock.patch("urllib.request.urlopen", side_effect=fake_urlopen):
            iid, st, body = client.upsert("PemRun", "r1", {"runId": "r1"})

        self.assertEqual(st, 200)
        self.assertIn("updated", body)
        self.assertEqual(len(seen_requests), 2)
        self.assertEqual(seen_requests[0][0], "POST")
        self.assertIn(f"/v3/instances/{iid}?space=agent-tok&returnPayload=false", seen_requests[0][1])
        self.assertEqual(seen_requests[1][0], "PUT")
        self.assertIn(f"/v3/instances/{iid}?returnPayload=false", seen_requests[1][1])

    def test_13_score_from_gh_run_mocked_zip_and_display_title_sha(self) -> None:
        zip_bytes = _make_zip_bytes(
            {"results.txt": "clang 6.8.12 //src/stirling:http_test PASSED in 1.0s\n"}
        )

        def fake_gh_api(endpoint: str) -> bytes:
            if endpoint.endswith("/actions/runs/999"):
                return json.dumps(
                    {
                        "head_sha": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                        "display_title": "clang deadbeef123456 nightly",
                        "head_branch": "main",
                        "created_at": "2026-12-16T00:00:00Z",
                        "name": "PEM CI",
                        "conclusion": "success",
                    }
                ).encode("utf-8")
            if "/jobs" in endpoint:
                return json.dumps({"jobs": [{"name": "test (6.8.12)"}]}).encode("utf-8")
            if "/artifacts?" in endpoint:
                return json.dumps(
                    {"artifacts": [{"id": 42, "name": "testlogs-6.8.12", "expired": False}]}
                ).encode("utf-8")
            if endpoint.endswith("/artifacts/42/zip"):
                return zip_bytes
            raise AssertionError(f"unexpected endpoint: {endpoint}")

        with mock.patch.object(pkh, "gh_api_bytes", side_effect=fake_gh_api):
            pem_run, targets = pkh.score_from_gh_run("999", repo="org/repo")

        self.assertEqual(pem_run["gitSha"], "deadbeef1234")
        self.assertEqual(pem_run["suite"], "clang")
        self.assertEqual(pem_run["workflowRunId"], "999")
        self.assertEqual(pem_run["gateStatus"], "PASS")
        self.assertEqual(len(targets), 1)

    def test_14_cli_main_json_markdown_and_enforce_gates_exit_codes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            pass_dir = root / "pass_art"
            pass_dir.mkdir()
            (pass_dir / "results.txt").write_text(
                "clang 6.8.12 //src/stirling:http_test PASSED in 1.0s\n",
                encoding="utf-8",
            )
            json_out = root / "out" / "summary.json"
            md_out = root / "out" / "summary.md"

            rc_pass = pkh.main(
                [
                    str(pass_dir),
                    "--json-out",
                    str(json_out),
                    "--markdown-out",
                    str(md_out),
                    "--enforce-gates",
                ]
            )
            self.assertEqual(rc_pass, 0)
            parsed = json.loads(json_out.read_text(encoding="utf-8"))
            self.assertEqual(parsed["run"]["gateStatus"], "PASS")
            self.assertEqual(len(parsed["targets"]), 1)
            self.assertIn("## PEM KPI Gate: **PASS**", md_out.read_text(encoding="utf-8"))

            fail_dir = root / "fail_art"
            fail_dir.mkdir()
            (fail_dir / "results.txt").write_text(
                "clang 6.8.12 //src/stirling:http_test FAILED in 1.0s\n",
                encoding="utf-8",
            )
            fail_md = root / "out" / "fail.md"
            rc_fail = pkh.main(
                [
                    str(fail_dir),
                    "--markdown-out",
                    str(fail_md),
                    "--enforce-gates",
                ]
            )
            self.assertEqual(rc_fail, 1)
            self.assertIn("**FAIL**", fail_md.read_text(encoding="utf-8"))

    def test_15_pem_kpi_kv_and_rss_parsing(self) -> None:
        log = (
            "Maximum resident set size (kbytes): 204800\n"
            "PEM_KPI: capture_pct=98.5 pod_attribution_pct=91.2 tls_encrypted_rows=42\n"
        )
        metrics = pkh.parse_log_metrics(log)
        self.assertEqual(metrics["pemRssMib"], 200.0)
        self.assertEqual(metrics["kv"]["capture_pct"], 98.5)
        self.assertEqual(metrics["kv"]["pod_attribution_pct"], 91.2)
        self.assertEqual(metrics["kv"]["tls_encrypted_rows"], 42)

    def test_16_metrics_sink_client_push_all_counts_ok_and_bad(self) -> None:
        client = pkh.MetricsSinkClient(kg_url="http://kg.local", token="tok")
        pem_run = {"runId": "r-1", "gateStatus": "PASS"}
        targets = [
            {"runId": "r-1", "kernel": "6.8.12", "target": "//a:b"},
            {"runId": "r-1", "kernel": "6.8.12", "target": "//a:c"},
        ]

        def fake_upsert(kind: str, key: str, props: dict[str, object]) -> tuple[str, int, str]:
            if key.endswith("//a:c"):
                return ("id-bad", 500, "err")
            return ("id-ok", 201, "ok")

        with mock.patch.object(client, "upsert", side_effect=fake_upsert):
            ok, bad = client.push_all(pem_run, targets)
        self.assertEqual(ok, 2)
        self.assertEqual(bad, 1)

    def test_17_uprobe_stress_suite_and_full_pem_kpi_kv_parsing(self) -> None:
        self.assertIn("uprobe-stress", pkh.VALID_SUITES)
        kpi_line = (
            "PEM_KPI: uprobe_detach_errors=0 leaked_perf_event_fds=0 "
            "uprobe_survival_pct=100.0 uprobe_duplicate_factor=1.0 churn_cycles=50 "
            "bpf_map_entries_delta=0 rss_delta_mib=1.2 open_fds_delta=0 "
            "split_header_queries_captured=25\n"
        )
        metrics = pkh.parse_log_metrics(kpi_line)
        self.assertEqual(metrics["uprobeDetachErrors"], 0)
        self.assertEqual(metrics["leakedPerfEventFds"], 0)
        self.assertEqual(metrics["uprobeSurvivalPct"], 100.0)
        self.assertEqual(metrics["uprobeDuplicateFactor"], 1.0)
        self.assertEqual(metrics["churnCyclesCompleted"], 50)
        self.assertEqual(metrics["bpfMapEntriesDelta"], 0)
        self.assertEqual(metrics["rssDeltaMib"], 1.2)
        self.assertEqual(metrics["openFdsDelta"], 0)
        self.assertEqual(metrics["splitHeaderQueriesCaptured"], 25)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target_label = "//src/stirling/source_connectors/socket_tracer:uprobe_manager_bpf_test"
            (root / "results.txt").write_text(
                f"qemu-bpf 6.8.12 {target_label} PASSED in 3.0s\n",
                encoding="utf-8",
            )
            lf = (
                root
                / "bazel-testlogs"
                / "src"
                / "stirling"
                / "source_connectors"
                / "socket_tracer"
                / "uprobe_manager_bpf_test"
                / "test.log"
            )
            lf.parent.mkdir(parents=True, exist_ok=True)
            lf.write_text(kpi_line, encoding="utf-8")

            pem_run, _ = pkh.score_artifact_dir(
                root,
                suite="uprobe-stress",
                min_churn_cycles=50,
            )
            self.assertEqual(pem_run["suite"], "uprobe-stress")
            self.assertEqual(pem_run["uprobeDetachErrors"], 0)
            self.assertEqual(pem_run["leakedPerfEventFds"], 0)
            self.assertEqual(pem_run["uprobeSurvivalPct"], 100.0)
            self.assertEqual(pem_run["uprobeDuplicateFactor"], 1.0)
            self.assertEqual(pem_run["churnCyclesCompleted"], 50)
            self.assertEqual(pem_run["bpfMapEntriesDelta"], 0)
            self.assertEqual(pem_run["rssDeltaMib"], 1.2)
            self.assertEqual(pem_run["openFdsDelta"], 0)
            self.assertEqual(pem_run["splitHeaderQueriesCaptured"], 25)
            self.assertEqual(pem_run["gateStatus"], "PASS")

    def test_18_uprobe_detach_errors_regex_kv_telemetry_and_gate(self) -> None:
        log_regex_only = (
            "Failed to detach uprobe p_ssl_write\n"
            "Unable to detach uprobe p_ssl_read\n"
            "Unable to detach kprobe p_sys_open\n"
            "failed to close perf event FDs for pid 42\n"
        )
        m1 = pkh.parse_log_metrics(log_regex_only)
        self.assertEqual(m1["uprobeDetachErrors"], 4)

        # Summary PEM_KPI matching regex count should not double-count
        m2 = pkh.parse_log_metrics(log_regex_only + "PEM_KPI: uprobe_detach_errors=4\n")
        self.assertEqual(m2["uprobeDetachErrors"], 4)

        # PEM_KPI reporting additional silent detach errors takes the max
        m3 = pkh.parse_log_metrics("PEM_KPI: uprobe_detach_errors=2\n")
        self.assertEqual(m3["uprobeDetachErrors"], 2)

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:uprobe_manager_bpf_test PASSED in 1.0s\n",
                encoding="utf-8",
            )
            lf = root / "bazel-testlogs" / "src" / "stirling" / "uprobe_manager_bpf_test" / "test.log"
            lf.parent.mkdir(parents=True, exist_ok=True)
            lf.write_text("Failed to detach uprobe p_go_tls\n", encoding="utf-8")

            fail_run, _ = pkh.score_artifact_dir(root)
            self.assertEqual(fail_run["uprobeDetachErrors"], 1)
            self.assertEqual(fail_run["gateStatus"], "FAIL")
            self.assertIn("uprobeDetachErrors=1", fail_run["failReason"])

            (root / "telemetry.json").write_text(
                json.dumps({"uprobeDetachErrors": 0}), encoding="utf-8"
            )
            override_run, _ = pkh.score_artifact_dir(root)
            self.assertEqual(override_run["uprobeDetachErrors"], 0)
            self.assertEqual(override_run["gateStatus"], "PASS")

    def test_19_pmu_leaked_perf_event_fds_on_modern_kernels(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:uprobe_manager_bpf_test PASSED in 1.5s\n",
                encoding="utf-8",
            )
            # On >= 4.17 kernels using PMU perf_event_open, debugfs uprobe_events stays empty
            (root / "uprobe_events_before.txt").write_text("", encoding="utf-8")
            (root / "uprobe_events_after.txt").write_text("", encoding="utf-8")
            lf = root / "bazel-testlogs" / "src" / "stirling" / "uprobe_manager_bpf_test" / "test.log"
            lf.parent.mkdir(parents=True, exist_ok=True)
            lf.write_text("PEM_KPI: leaked_perf_event_fds=3\n", encoding="utf-8")

            pem_run, _ = pkh.score_artifact_dir(root)
            self.assertEqual(pem_run["leakedUprobes"], 0)
            self.assertEqual(pem_run["leakedPerfEventFds"], 3)
            self.assertEqual(pem_run["leakedTotal"], 3)
            self.assertEqual(pem_run["gateStatus"], "FAIL")
            self.assertIn("leakedPerfEventFds=3", pem_run["failReason"])

    def test_20_uprobe_survival_pct_and_overlayfs_duplicate_factor_gates(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:t1 PASSED in 1.0s\n"
                "qemu-bpf 6.8.12 //src/stirling:t2 PASSED in 1.0s\n",
                encoding="utf-8",
            )
            lf1 = root / "bazel-testlogs" / "src" / "stirling" / "t1" / "test.log"
            lf2 = root / "bazel-testlogs" / "src" / "stirling" / "t2" / "test.log"
            lf1.parent.mkdir(parents=True, exist_ok=True)
            lf2.parent.mkdir(parents=True, exist_ok=True)

            # Default None when neither survival nor duplicate factor emitted
            lf1.write_text("Number of uprobes deployed = 2\n", encoding="utf-8")
            lf2.write_text("Number of uprobes deployed = 2\n", encoding="utf-8")
            base_run, _ = pkh.score_artifact_dir(root)
            self.assertIsNone(base_run["uprobeSurvivalPct"])
            self.assertIsNone(base_run["uprobeDuplicateFactor"])
            self.assertEqual(base_run["gateStatus"], "PASS")

            # 100.0% survival and 1.0x (within 1e-6) duplicate factor pass
            lf1.write_text(
                "PEM_KPI: uprobe_survival_pct=100.0 uprobe_duplicate_factor=1.0000001\n",
                encoding="utf-8",
            )
            pass_run, _ = pkh.score_artifact_dir(root)
            self.assertEqual(pass_run["gateStatus"], "PASS")

            # Worst-case aggregation across targets: min survival (85.0%) and max |dup - 1.0| (3.0x overlayfs)
            lf1.write_text(
                "PEM_KPI: uprobe_survival_pct=100.0 uprobe_duplicate_factor=1.0\n",
                encoding="utf-8",
            )
            lf2.write_text(
                "PEM_KPI: uprobe_survival_pct=85.0 uprobe_duplicate_factor=3.0\n",
                encoding="utf-8",
            )
            fail_run, _ = pkh.score_artifact_dir(root)
            self.assertEqual(fail_run["uprobeSurvivalPct"], 85.0)
            self.assertEqual(fail_run["uprobeDuplicateFactor"], 3.0)
            self.assertEqual(fail_run["gateStatus"], "FAIL")
            self.assertIn("uprobeSurvivalPct=85.0<100.0", fail_run["failReason"])
            self.assertIn("uprobeDuplicateFactor=3.0!=1.0", fail_run["failReason"])

    def test_21_churn_cycles_bpf_map_delta_open_fds_delta_and_rss_cap_gates(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:stress_test PASSED in 2.0s\n",
                encoding="utf-8",
            )
            lf = root / "bazel-testlogs" / "src" / "stirling" / "stress_test" / "test.log"
            lf.parent.mkdir(parents=True, exist_ok=True)
            lf.write_text(
                "RSS: 256.0 MiB\n"
                "PEM_KPI: churn_cycles=30 bpf_map_entries_delta=5 open_fds_delta=2\n",
                encoding="utf-8",
            )

            fail_run, _ = pkh.score_artifact_dir(
                root,
                min_churn_cycles=50,
                max_map_delta=0,
                max_rss_mib=200.0,
            )
            self.assertEqual(fail_run["gateStatus"], "FAIL")
            self.assertIn("churnCyclesCompleted=30<50", fail_run["failReason"])
            self.assertIn("bpfMapEntriesDelta=5>0", fail_run["failReason"])
            self.assertIn("openFdsDelta=2>0", fail_run["failReason"])
            self.assertIn("pemRssMib=256.0>200.0", fail_run["failReason"])

            pass_run, _ = pkh.score_artifact_dir(
                root,
                min_churn_cycles=30,
                max_map_delta=5,
                max_open_fds_delta=2,
                max_rss_mib=300.0,
            )
            self.assertEqual(pass_run["gateStatus"], "PASS")

    def test_22_multi_kernel_coverage_fields_and_min_kernels_passed_gate(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            clang_dir = root / "testlogs-clang"
            clang_dir.mkdir()
            (clang_dir / "results.txt").write_text(
                "clang host //src/stirling:parse_test PASSED in 0.5s\n",
                encoding="utf-8",
            )
            for idx, kern in enumerate(("4.14.254", "5.10.224", "6.1.106", "6.8.12")):
                b = root / f"testlogs-{kern}-{idx}"
                b.mkdir()
                (b / "results.txt").write_text(
                    f"qemu-bpf {kern} //src/stirling:uprobe_manager_bpf_test PASSED in 2.0s\n",
                    encoding="utf-8",
                )

            json_out = root / "summary.json"
            rc_ok = pkh.main(
                [
                    str(root),
                    "--suite",
                    "uprobe-stress",
                    "--min-kernels-passed",
                    "4",
                    "--json-out",
                    str(json_out),
                    "--enforce-gates",
                ]
            )
            self.assertEqual(rc_ok, 0)
            scored = json.loads(json_out.read_text(encoding="utf-8"))["run"]
            self.assertEqual(scored["kernel"], "matrix-4x")
            self.assertEqual(scored["kernelsTested"], 4)
            self.assertEqual(scored["kernelsPassed"], 4)
            self.assertEqual(scored["gateStatus"], "PASS")

            # Requiring 5 kernels when only 4 QEMU kernels ran (even with clang host present) must fail
            rc_missing = pkh.main(
                [
                    str(root),
                    "--suite",
                    "uprobe-stress",
                    "--min-kernels-passed",
                    "5",
                    "--enforce-gates",
                ]
            )
            self.assertEqual(rc_missing, 1)

            # Failing one kernel drops kernelsPassed from 4 to 3
            (root / "testlogs-4.14.254-0" / "results.txt").write_text(
                "qemu-bpf 4.14.254 //src/stirling:uprobe_manager_bpf_test FAILED in 2.0s\n",
                encoding="utf-8",
            )
            fail_run, _ = pkh.score_artifact_dir(root, min_kernels_passed=4)
            self.assertEqual(fail_run["kernelsTested"], 4)
            self.assertEqual(fail_run["kernelsPassed"], 3)
            self.assertEqual(fail_run["gateStatus"], "FAIL")
            self.assertIn("kernelsPassed=3<4", fail_run["failReason"])

    def test_23_probe_error_re_blind_spots_and_go_symaddr_warnings(self) -> None:
        err_lines = [
            "Unable to initialize BCC BPF program: -1",
            "Failed to attach gRPC-C probe fn to pid 101 and file /bin/app",
            "Failed to attach a data parser parse probe, pid=101.",
            "Unable to detach uprobe p_ssl_read",
            "Unable to detach kprobe p_sys_open",
        ]
        for line in err_lines:
            parsed = pkh.parse_log_metrics(line)
            self.assertEqual(parsed["probeErrors"], 1, f"missed probe error line: {line}")

        warn_log = (
            "W1217 00:00:00 uprobe_manager.cc:268] Cannot deploy Go uprobes on binary /app (stripped)\n"
            "W1217 00:00:01 uprobe_manager.cc:268] Cannot deploy Go uprobes on binary /srv (no pclntab)\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results.txt").write_text(
                "qemu-bpf 6.8.12 //src/stirling:uprobe_manager_bpf_test PASSED in 1.0s\n",
                encoding="utf-8",
            )
            lf = root / "bazel-testlogs" / "src" / "stirling" / "uprobe_manager_bpf_test" / "test.log"
            lf.parent.mkdir(parents=True, exist_ok=True)
            lf.write_text(warn_log, encoding="utf-8")

            pem_run, _ = pkh.score_artifact_dir(root)
            self.assertEqual(pem_run["goSymaddrWarnings"], 2)
            self.assertEqual(pem_run["probeErrors"], 0)
            self.assertEqual(pem_run["gateStatus"], "PASS")

    def test_24_injected_attach_failure_ignored_as_probe_error(self) -> None:
        injected = (
            "W20261217 16:34:54.999444    12 uprobe_manager.cc:1468] Failed to attach GoTLS "
            "Uprobes to /proc/5003/root/app/go_server: Internal : Injected attach failure on "
            "probe_fn probe_return_tls_conn_write\n"
        )
        self.assertEqual(pkh.parse_log_metrics(injected)["probeErrors"], 0)
        real_err = (
            "W20261217 16:34:55.000000    12 uprobe_manager.cc:1468] Failed to attach GoTLS "
            "Uprobes to /app/go_server: Internal : perf_event_open failed\n"
        )
        self.assertEqual(pkh.parse_log_metrics(real_err)["probeErrors"], 1)


if __name__ == "__main__":
    unittest.main()
