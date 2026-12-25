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

"""Writes the SBOM of the PEM image as CycloneDX 1.6, from what Bazel knows.

An image scanner finds next to nothing in the PEM: its libraries are compiled into one binary and the base image has
no package database. Bazel has the full list, with the address and checksum of every source.

  bazel --output_base=<empty folder> cquery <build flags> --notool_deps --output=label \\
      --experimental_repository_resolved_file=resolved.bzl 'deps(//src/vizier/services/agent/pem:pem_image)' > deps.txt
  ci/pem_direct_sbom.py --deps deps.txt --resolved resolved.bzl --image <name>@<digest> --version <v> --commit <sha>

The folder has to be empty: Bazel writes down only the sources it fetches while it answers. "bazel query //external:*"
is no way around that, it gives the last definition of a source in the WORKSPACE, and Bazel uses the first.

The packages of the runtime sysroot, which is the image's base, are in runtime_packages.json next to sysroots.bzl,
by the checksum of the sysroot. The script stops if the sysroot of the build is not in that file, and if it meets a
source it cannot describe, so that a new dependency cannot be missing from the SBOM unnoticed.
"""

import argparse
import json
import pathlib
import re
import sys
import urllib.parse
import uuid

REPO = pathlib.Path(__file__).resolve().parent.parent
SYSROOTS = REPO / "bazel/cc_toolchains/sysroots"

# Compilers, build rules and test libraries. They are not in the image; they are listed with the scope "excluded".
BUILD_ONLY = re.compile(
    r"^(clang-|cmake-|ninja_|rules_|io_bazel_rules_|com_google_googletest$|com_oracle_openjdk_18$"
    r"|com_envoyproxy_protoc_gen_validate$)")
# Parts of Bazel and generated repositories without a source of their own.
NOT_A_SOURCE = re.compile(
    r"^(platforms|bazel_tools|internal_platforms_do_not_use|docker_config|local_config_.*|local_xla|local_tsl"
    r"|gogo_grpc_proto|rules_foreign_cc_framework_.*|px)$")
# The base image of a build without a sysroot, and its packages: in the query's answer, but not in the image.
BASE_WITHOUT_SYSROOT = {"base_image", "libc6", "libelf1", "liblzma5", "libtinfo6", "libunwind8", "zlib1g"}


def read_resolved(path):
    """What Bazel fetched: name -> (rule, attributes). The file is a Starlark list of plain values."""
    scope = {}
    exec(pathlib.Path(path).read_text(encoding="utf-8"), {"__builtins__": {}}, scope)  # pylint: disable=exec-used
    out = {}
    for entry in scope["resolved"]:
        rule, attrs = entry["original_rule_class"].rsplit("%", 1)[-1], entry["original_attributes"]
        out[attrs["name"]] = (rule, attrs)
    return out


def version_of(url, strip_prefix):
    """The tag or commit in the address of an archive, or the version at the end of its folder's name."""
    for pattern in (r"/-/archive/([^/]+)/", r"/archive/(?:refs/tags/)?([^/]+?)\.(?:tar\.gz|zip|tgz)$",
                    r"/releases/download/([^/]+)/"):
        m = re.search(pattern, url)
        if m:
            return urllib.parse.unquote(m[1])
    for text in (strip_prefix, url.rsplit("/", 1)[-1]):
        m = re.search(r"[-_v](\d+(?:\.\d+)+[\w.+-]*?)(?:\.tar.*|\.zip|\.tgz|\.jar)?$", text or "")
        if m:
            return m[1]
    return ""


def component(name, version, purl, url="", sha256="", bazel="", scope="required", kind="library"):
    c = {"type": kind, "bom-ref": purl, "name": name, "scope": scope, "purl": purl}
    if version:
        c["version"] = version
    if sha256:
        c["hashes"] = [{"alg": "SHA-256", "content": sha256}]
    if url:
        c["externalReferences"] = [{"type": "distribution", "url": url}]
    if bazel:
        c["properties"] = [{"name": "pixie:bazel-repository", "value": bazel}]
    return c


def with_patches(c, attrs):
    """Sources that are changed before they are built say so, with the names of the patches."""
    if c and attrs.get("patches"):
        c.setdefault("properties", []).extend({"name": "pixie:patch", "value": p} for p in attrs["patches"])
    return c


def describe(name, rule, attrs):
    scope = "excluded" if BUILD_ONLY.match(name) else "required"
    if rule == "go_repository":
        path, version = attrs.get("replace") or attrs["importpath"], attrs.get("version") or attrs.get("commit")
        if not version:
            return None
        return component(path, version, f"pkg:golang/{path}@{version}", bazel=name, scope=scope)
    if rule == "go_download_sdk_rule":  # the Go standard library is linked into pem_k8s_sync
        v = attrs["version"]
        url = f"https://go.dev/dl/go{v}.linux-amd64.tar.gz"
        return component("stdlib", v, f"pkg:golang/stdlib@{v}", url=url, bazel=name)
    if rule == "clang_toolchain":  # the compiler: clang-<version>-<platform>
        v = name.split("-")[1]
        return component("clang", v, f"pkg:generic/clang@{v}", bazel=name, scope=scope)
    if "remote" in attrs:
        url, version, sha256 = re.sub(r"\.git$", "", attrs["remote"]), attrs["commit"], ""
    else:
        urls = attrs.get("urls") or attrs.get("url")
        if not urls:
            return None
        url = [urls] if isinstance(urls, str) else urls
        url = next((u for u in url if "github.com" in u and "mirror" not in u.split("github.com")[0]), url[-1])
        version, sha256 = version_of(url, attrs.get("strip_prefix", "")), attrs.get("sha256", "")
    if name.startswith("com_llvm_lib"):  # LLVM and libc++, built by the project from the release of this version
        v = re.search(r"llvm-(\d+\.\d+)", url)[1]
        return component("llvm-project", v, f"pkg:generic/llvm-project@{v}", url=url, sha256=sha256, bazel=name)
    m = re.match(r"https://github\.com/([^/]+)/([^/]+)", url)
    if m and m[2] != "dev-artifacts":
        purl = f"pkg:github/{m[1].lower()}/{m[2].lower()}@{urllib.parse.quote(version or sha256, safe='')}"
        return component(f"{m[1]}/{m[2]}", version, purl, url=url, sha256=sha256, bazel=name, scope=scope)
    query = urllib.parse.urlencode({**({"checksum": f"sha256:{sha256}"} if sha256 else {}), "download_url": url})
    version = version.split("/")[-1]
    at = f"@{urllib.parse.quote(version, safe='')}" if version else ""
    kind = "data" if "_model" in name or name.startswith(("timeconst", "linux_headers")) else "library"
    return component(name, version, f"pkg:generic/{name}{at}?{query}", url=url, sha256=sha256, bazel=name,
                     scope=scope, kind=kind)


def sysroot_packages(name):
    text = (SYSROOTS / "sysroots.bzl").read_text(encoding="utf-8")
    m = re.search(re.escape(name) + r" = dict\(\s*sha256 = \"([0-9a-f]{64})\"", text)
    if not m:
        sys.exit(f"sbom: {name} is not in sysroots.bzl")
    known = json.loads((SYSROOTS / "runtime_packages.json").read_text(encoding="utf-8"))
    if m[1] not in known:
        sys.exit(f"sbom: the packages of the sysroot {m[1]} are not in runtime_packages.json; add them")
    entry = known[m[1]]
    for p in entry["packages"]:
        version = urllib.parse.quote(p["version"], safe="")
        purl = f"pkg:deb/debian/{p['name']}@{version}?arch={entry['arch']}&distro={entry['distro']}"
        yield component(p["name"], p["version"], purl, sha256=p["sha256"], bazel=name)


def main():
    ap = argparse.ArgumentParser()
    for flag in ("--deps", "--resolved", "--image", "--version", "--commit"):
        ap.add_argument(flag, required=True)
    ap.add_argument("--timestamp", default="", help="UTC, as 2026-01-31T00:00:00Z")
    ap.add_argument("--out", default="-")
    args = ap.parse_args()

    fetched = read_resolved(args.resolved)
    used = sorted({m[1] for m in (re.match(r"@+([^/]+)//", line) for line in open(args.deps, encoding="utf-8")) if m})
    sysroot = next((r for r in used if re.match(r"sysroot_.*_runtime$", r)), None)
    if not sysroot:
        sys.exit("sbom: the build does not use a runtime sysroot; the base image of such a build is not described here")

    found, unknown = {}, []
    for c in sysroot_packages(sysroot):
        found[c["bom-ref"]] = c
    for name in used:
        if NOT_A_SOURCE.match(name) or name == sysroot or name in BASE_WITHOUT_SYSROOT:
            continue
        rule, attrs = fetched.get(name, ("", {}))
        c = with_patches(describe(name, rule, attrs), attrs)
        if c is None:
            unknown.append(name)
        elif c["bom-ref"] in found and found[c["bom-ref"]]["scope"] == "required":
            continue
        else:
            found[c["bom-ref"]] = c
    if unknown:
        sys.exit(f"sbom: no source known for {', '.join(unknown)}; describe them in ci/pem_direct_sbom.py")

    image, digest = args.image.split("@", 1)
    root = f"pkg:oci/{image.rsplit('/', 1)[-1]}@{urllib.parse.quote(digest, safe='')}?repository_url={image}"
    components = sorted(found.values(), key=lambda c: (c["scope"], c["name"].lower(), c.get("version", "")))
    bom = {
        "bomFormat": "CycloneDX", "specVersion": "1.6", "version": 1,
        "serialNumber": f"urn:uuid:{uuid.uuid5(uuid.NAMESPACE_URL, root)}",
        "metadata": {
            **({"timestamp": args.timestamp} if args.timestamp else {}),
            "tools": {"components": [{"type": "application", "name": "ci/pem_direct_sbom.py", "version": args.commit}]},
            "component": {
                "type": "container", "bom-ref": root, "name": image, "version": args.version, "purl": root,
                "hashes": [{"alg": "SHA-256", "content": digest.split(":", 1)[1]}],
                "licenses": [{"license": {"id": "Apache-2.0"}}],
                "externalReferences": [
                    {"type": "vcs", "url": f"https://github.com/k8sstormcenter/pixie/tree/{args.commit}"}],
            },
        },
        "components": components,
        "dependencies": [{"ref": root, "dependsOn": [c["bom-ref"] for c in components if c["scope"] == "required"]}],
    }
    text = json.dumps(bom, indent=2) + "\n"
    if args.out == "-":
        sys.stdout.write(text)
    else:
        pathlib.Path(args.out).write_text(text, encoding="utf-8")
    required = sum(c["scope"] == "required" for c in components)
    print(f"sbom: {required} components in the image, {len(components) - required} used to build it", file=sys.stderr)


if __name__ == "__main__":
    main()
