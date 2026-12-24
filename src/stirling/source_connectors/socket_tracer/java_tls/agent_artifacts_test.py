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

import os
import unittest
import zipfile

_DIR = "src/stirling/source_connectors/socket_tracer/java_tls"
_JAR = os.path.join(_DIR, "coroot-java-tls-agent.jar")
_LIB = os.path.join(_DIR, "libcoroot_java_tls.so")

_HANDOFF_SYMBOLS = [
    b"coroot_java_tls_write_enter",
    b"coroot_java_tls_read_exit",
    b"coroot_java_tls_engine_write",
    b"coroot_java_tls_engine_read",
]


class AgentArtifactsTest(unittest.TestCase):
    def test_manifest_declares_agent(self):
        with zipfile.ZipFile(_JAR) as jar:
            manifest = jar.read("META-INF/MANIFEST.MF").decode()
        self.assertIn("Agent-Class: io.coroot.agent.TlsAgent", manifest)
        self.assertIn("Premain-Class: io.coroot.agent.TlsAgent", manifest)
        self.assertIn("Can-Retransform-Classes: true", manifest)
        self.assertIn("Boot-Class-Path: coroot-java-tls-agent.jar", manifest)

    def test_asm_is_relocated(self):
        with zipfile.ZipFile(_JAR) as jar:
            names = jar.namelist()
        self.assertIn("io/coroot/agent/TlsAgent.class", names)
        self.assertIn("io/coroot/agent/shaded/asm/ClassVisitor.class", names)
        self.assertEqual([n for n in names if n.startswith("org/objectweb/")], [])

    def test_agent_classes_target_java_8(self):
        with zipfile.ZipFile(_JAR) as jar:
            header = jar.read("io/coroot/agent/TlsAgent.class")[:8]
        self.assertEqual(header[:4], b"\xca\xfe\xba\xbe")
        self.assertEqual(int.from_bytes(header[6:8], "big"), 52)

    def test_native_library_exports_handoff_functions(self):
        with open(_LIB, "rb") as f:
            data = f.read()
        self.assertEqual(data[:4], b"\x7fELF")
        for symbol in _HANDOFF_SYMBOLS:
            self.assertIn(symbol + b"\x00", data)


if __name__ == "__main__":
    unittest.main()
