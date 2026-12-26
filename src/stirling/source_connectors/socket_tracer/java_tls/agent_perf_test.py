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

"""Measures what the Java TLS agent costs the application that it is loaded into.

The benchmark of the test app sends itself HTTPS requests back to back, on one connection per TLS
API of the JDK, and counts the requests that are answered in a fixed time. This test runs it in
pairs of JVMs, one without and one with the agent, so that a drift of the machine affects both.

Client and server are in the same JVM. A request passes the hooks of the agent on both sides, which
is four hand-offs per request; a JVM that is only the server or only the client has two.

No uprobe is attached, so the numbers show the cost of the agent alone: its hooks in the bytecode,
the calls into its native library and the copy of the plaintext that it makes for the tracer.

The app also has a server without TLS. The agent does not touch those requests, so their difference
shows how much the measurement varies by itself.

The agent is loaded when the JVM starts. Its hooks are the ones that it also puts in place when it
is loaded into a running JVM, which is what Stirling does.

The results go to stdout and, as JSON, to the undeclared outputs of the test. The test fails if a
benchmark fails or runs without the agent where it should have it. It checks the overhead only when
JAVA_TLS_AGENT_MAX_OVERHEAD_PCT is set: then it fails if the median overhead on any API is higher.

Environment variables, all optional:
  JAVA_TLS_AGENT_PERF_RUNS             pairs of JVMs to run (default 3)
  JAVA_TLS_AGENT_PERF_WARMUP_SECONDS   time per API before the measurement (default 3)
  JAVA_TLS_AGENT_PERF_MEASURE_SECONDS  measured time per API (default 5)
  JAVA_TLS_AGENT_PERF_BODY_BYTES       size of the response body (default 1024)
  JAVA_TLS_AGENT_MAX_OVERHEAD_PCT      see above
"""

import json
import os
import re
import statistics
import subprocess
import unittest

_DIR = "src/stirling/source_connectors/socket_tracer/java_tls"
_APP = os.path.join(_DIR, "testing", "tls_test_app")
_CERT = os.path.join(_DIR, "testing", "server.crt")
_KEY = os.path.join(_DIR, "testing", "server.key")
_JAR = os.path.join(_DIR, "coroot-java-tls-agent.jar")
_LIB = os.path.join(_DIR, "libcoroot_java_tls.so")

_RUNS = int(os.environ.get("JAVA_TLS_AGENT_PERF_RUNS", 3))
_WARMUP_SECONDS = int(os.environ.get("JAVA_TLS_AGENT_PERF_WARMUP_SECONDS", 3))
_MEASURE_SECONDS = int(os.environ.get("JAVA_TLS_AGENT_PERF_MEASURE_SECONDS", 5))
_BODY_BYTES = int(os.environ.get("JAVA_TLS_AGENT_PERF_BODY_BYTES", 1024))
_MAX_OVERHEAD_PCT = os.environ.get("JAVA_TLS_AGENT_MAX_OVERHEAD_PCT")

_BENCH_LINE = re.compile(r"^BENCH mode=(\S+) agent=(\S+) body_bytes=\d+ requests=(\d+) seconds=([\d.]+)$", re.M)


def run_benchmark(with_agent):
    """Runs the benchmark in a new JVM and returns its requests per second by TLS API."""
    cmd = [_APP]
    if with_agent:
        cmd.append("--jvm_flag=-javaagent:{}={}".format(os.path.abspath(_JAR), os.path.abspath(_LIB)))
    cmd += ["bench", _CERT, _KEY, str(_WARMUP_SECONDS), str(_MEASURE_SECONDS), str(_BODY_BYTES)]
    run = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
    if run.returncode != 0:
        raise AssertionError("{} failed:\n{}".format(" ".join(cmd), run.stdout))

    rates = {}
    for mode, agent, requests, seconds in _BENCH_LINE.findall(run.stdout):
        if agent != str(with_agent).lower():
            raise AssertionError("Expected agent={} in:\n{}".format(str(with_agent).lower(), run.stdout))
        rates[mode] = int(requests) / float(seconds)
    if not rates:
        raise AssertionError("No result in the output of {}:\n{}".format(" ".join(cmd), run.stdout))
    return rates


class AgentPerfTest(unittest.TestCase):
    def test_overhead_of_the_agent(self):
        # Requests per second of every run, by TLS API.
        without_agent = {}
        with_agent = {}
        for _ in range(_RUNS):
            for mode, rate in run_benchmark(with_agent=False).items():
                without_agent.setdefault(mode, []).append(rate)
            for mode, rate in run_benchmark(with_agent=True).items():
                with_agent.setdefault(mode, []).append(rate)

        results = []
        for mode in without_agent:
            base = statistics.median(without_agent[mode])
            agent = statistics.median(with_agent[mode])
            results.append({
                "mode": mode,
                "requests_per_second_without_agent": without_agent[mode],
                "requests_per_second_with_agent": with_agent[mode],
                "median_overhead_pct": (1 - agent / base) * 100,
                "median_added_microseconds_per_request": 1e6 / agent - 1e6 / base,
            })

        print("Java TLS agent: requests per second in {} runs of {} s, response body of {} bytes".format(
            _RUNS, _MEASURE_SECONDS, _BODY_BYTES))
        for r in results:
            print("  {:14} without agent: {}".format(
                r["mode"], " ".join("{:.0f}".format(x) for x in r["requests_per_second_without_agent"])))
            print("  {:14} with agent:    {}".format(
                "", " ".join("{:.0f}".format(x) for x in r["requests_per_second_with_agent"])))
            print("  {:14} median overhead: {:.1f} %, {:.2f} us per request".format(
                "", r["median_overhead_pct"], r["median_added_microseconds_per_request"]))

        outputs_dir = os.environ.get("TEST_UNDECLARED_OUTPUTS_DIR")
        if outputs_dir:
            with open(os.path.join(outputs_dir, "java_tls_agent_perf.json"), "w") as f:
                json.dump({
                    "warmup_seconds": _WARMUP_SECONDS,
                    "measure_seconds": _MEASURE_SECONDS,
                    "body_bytes": _BODY_BYTES,
                    "results": results,
                }, f, indent=2)

        if _MAX_OVERHEAD_PCT is not None:
            for r in results:
                self.assertLessEqual(r["median_overhead_pct"], float(_MAX_OVERHEAD_PCT), r["mode"])


if __name__ == "__main__":
    unittest.main()
