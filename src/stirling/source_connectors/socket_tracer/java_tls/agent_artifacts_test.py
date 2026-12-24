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

# Methods of java.nio.Buffer that ByteBuffer overrides since Java 9, to return a ByteBuffer.
_BUFFER_METHODS = ["clear", "flip", "limit", "mark", "position", "reset", "rewind"]

# Sizes of the entries in the constant pool of a class file, by tag. The entry with tag 1, a
# string, has a variable size.
_CONSTANT_SIZES = {3: 4, 4: 4, 5: 8, 6: 8, 7: 2, 8: 2, 9: 4, 10: 4, 11: 4, 12: 4, 15: 3, 16: 2, 17: 4, 18: 4,
                   19: 2, 20: 2}


def _u2(data, pos):
    return int.from_bytes(data[pos:pos + 2], "big")


def method_refs(class_file):
    """Returns (class, method, descriptor) of every method that a class file refers to."""
    count = _u2(class_file, 8)
    pool = [None] * count
    pos = 10
    index = 1
    while index < count:
        tag = class_file[pos]
        size = 2 + _u2(class_file, pos + 1) if tag == 1 else _CONSTANT_SIZES[tag]
        pool[index] = (tag, class_file[pos + 1:pos + 1 + size])
        pos += 1 + size
        # Long and double constants take two entries.
        index += 2 if tag in (5, 6) else 1

    def string(index):
        return pool[index][1][2:].decode()

    refs = []
    for entry in pool:
        if entry is not None and entry[0] in (10, 11):
            cls = pool[_u2(entry[1], 0)][1]
            name_and_type = pool[_u2(entry[1], 2)][1]
            refs.append((string(_u2(cls, 0)), string(_u2(name_and_type, 0)), string(_u2(name_and_type, 2))))
    return refs


def agent_classes(jar):
    """Returns the class files of the agent in the jar, without the relocated ASM."""
    return [jar.read(name) for name in jar.namelist()
            if name.startswith("io/coroot/agent/") and name.endswith(".class") and "/shaded/" not in name]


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
            classes = agent_classes(jar)
        self.assertGreater(len(classes), 0)
        for class_file in classes:
            self.assertEqual(class_file[:4], b"\xca\xfe\xba\xbe")
            self.assertEqual(_u2(class_file, 6), 52)

    def test_agent_classes_link_against_the_java_8_api(self):
        # A class that is compiled against the API of Java 9 or later calls ByteBuffer's own
        # versions of these methods, which a Java 8 JVM does not have.
        with zipfile.ZipFile(_JAR) as jar:
            classes = agent_classes(jar)
        for class_file in classes:
            for cls, method, descriptor in method_refs(class_file):
                if cls == "java/nio/ByteBuffer" and method in _BUFFER_METHODS:
                    self.assertFalse(descriptor.endswith(")Ljava/nio/ByteBuffer;"), (method, descriptor))

    def test_native_library_exports_handoff_functions(self):
        with open(_LIB, "rb") as f:
            data = f.read()
        self.assertEqual(data[:4], b"\x7fELF")
        for symbol in _HANDOFF_SYMBOLS:
            self.assertIn(symbol + b"\x00", data)


if __name__ == "__main__":
    unittest.main()
