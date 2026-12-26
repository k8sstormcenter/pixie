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

import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import pem_direct_sbom as sbom  # noqa: E402


class PemDirectSbomTest(unittest.TestCase):
    def test_describe_maven_from_jar_label(self):
        attrs = {
            "repositories": [json.dumps({"repo_url": "https://repo1.maven.org/maven2"})],
            "artifacts": [
                json.dumps({"group": "org.antlr", "artifact": "antlr4", "version": "4.11.1"}),
                json.dumps({"group": "org.ow2.asm", "artifact": "asm", "version": "9.11.1"}),
            ],
        }
        labels = {
            ":org_ow2_asm_asm",
            ":v1/https/repo1.maven.org/maven2/org/ow2/asm/asm/9.11.1/asm-9.11.1.jar",
        }
        items = sbom.describe_maven("px_deps", attrs, labels)
        self.assertEqual(len(items), 1)
        c = items[0]
        self.assertEqual(c["name"], "org.ow2.asm:asm")
        self.assertEqual(c["version"], "9.11.1")
        self.assertEqual(c["purl"], "pkg:maven/org.ow2.asm/asm@9.11.1")
        self.assertEqual(c["scope"], "required")
        self.assertEqual(
            c["externalReferences"],
            [{"type": "distribution", "url": "https://repo1.maven.org/maven2/org/ow2/asm/asm/9.11.1/asm-9.11.1.jar"}],
        )

    def test_describe_maven_fallback_to_artifact_key(self):
        attrs = {
            "repositories": [json.dumps({"repo_url": "https://repo1.maven.org/maven2"})],
            "artifacts": [
                json.dumps({"group": "org.antlr", "artifact": "antlr4", "version": "4.11.1"}),
                json.dumps({"group": "org.ow2.asm", "artifact": "asm", "version": "9.11.1"}),
            ],
        }
        items = sbom.describe_maven("px_deps", attrs, {":org_ow2_asm_asm"})
        self.assertEqual(len(items), 1)
        self.assertEqual(items[0]["purl"], "pkg:maven/org.ow2.asm/asm@9.11.1")
        self.assertEqual(items[0]["scope"], "required")

    def test_describe_maven_unknown_when_no_match(self):
        attrs = {
            "repositories": [json.dumps({"repo_url": "https://repo1.maven.org/maven2"})],
            "artifacts": [json.dumps({"group": "org.ow2.asm", "artifact": "asm", "version": "9.11.1"})],
        }
        self.assertEqual(sbom.describe_maven("px_deps", attrs, {":something_else"}), [])

    def test_end_to_end_maven_and_ignores(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            deps = root / "deps.txt"
            # cquery puts the configuration behind each label.
            deps.write_text(
                "\n".join([
                    "@pem_distroless_base//image:image (9f87702)",
                    "@rules_java_builtin//:all (9f87702)",
                    "@px_deps//:org_ow2_asm_asm (9f87702)",
                    "@px_deps//:v1/https/repo1.maven.org/maven2/org/ow2/asm/asm/9.11.1/asm-9.11.1.jar (null)",
                    "@bazel_jar_jar//:jar_jar (9f87702)",
                ]) + "\n",
                encoding="utf-8",
            )
            resolved = root / "resolved.bzl"
            resolved.write_text(
                "resolved = " + repr([
                    {
                        "original_rule_class": "@@rules_jvm_external//private/rules:coursier.bzl%coursier_fetch",
                        "original_attributes": {
                            "name": "px_deps",
                            "repositories": [json.dumps({"repo_url": "https://repo1.maven.org/maven2"})],
                            "artifacts": [
                                json.dumps({"group": "org.antlr", "artifact": "antlr4", "version": "4.11.1"}),
                                json.dumps({"group": "org.ow2.asm", "artifact": "asm", "version": "9.11.1"}),
                            ],
                        },
                    },
                    {
                        "original_rule_class": "@bazel_tools//tools/build_defs/repo:http.bzl%http_archive",
                        "original_attributes": {
                            "name": "bazel_jar_jar",
                            "urls": ["https://github.com/bazeltools/bazel_jar_jar/archive/refs/tags/v0.1.15.tar.gz"],
                            "sha256": "0" * 64,
                            "strip_prefix": "bazel_jar_jar-0.1.15",
                        },
                    },
                ]) + "\n",
                encoding="utf-8",
            )
            pkgs = root / "status.d"
            pkgs.mkdir()
            (pkgs / "libc6").write_text("Package: libc6\nVersion: 2.41-1\nArchitecture: amd64\n", encoding="utf-8")
            out = root / "bom.json"
            script = pathlib.Path(__file__).resolve().parent / "pem_direct_sbom.py"
            res = subprocess.run(
                [
                    sys.executable, str(script),
                    "--deps", str(deps),
                    "--resolved", str(resolved),
                    "--packages", str(pkgs),
                    "--image", "ghcr.io/k8sstormcenter/pem-direct@sha256:" + "a" * 64,
                    "--version", "0.1.0",
                    "--commit", "0123456",
                    "--out", str(out),
                ],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("2 components in the image, 1 used to build it", res.stderr)
            bom = json.loads(out.read_text(encoding="utf-8"))
            self.assertEqual(bom["specVersion"], "1.6")
            by_purl = {c["purl"]: c for c in bom["components"]}
            self.assertEqual(by_purl["pkg:maven/org.ow2.asm/asm@9.11.1"]["scope"], "required")
            self.assertNotIn("pkg:maven/org.antlr/antlr4@4.11.1", by_purl)
            self.assertEqual(by_purl["pkg:github/bazeltools/bazel_jar_jar@v0.1.15"]["scope"], "excluded")


if __name__ == "__main__":
    unittest.main()
