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
  crane export <name>@<digest> - | tar -xf - var/lib/dpkg/status.d
  ci/pem_direct_sbom.py --deps deps.txt --resolved resolved.bzl --packages var/lib/dpkg/status.d \\
      --image <name>@<digest> --version <v> --commit <sha>

The folder has to be empty: Bazel writes down only the sources it fetches while it answers. "bazel query //external:*"
is no way around that, it gives the last definition of a source in the WORKSPACE, and Bazel uses the first.

The Debian packages are read from the image itself, where distroless and rules_docker leave their list. The script
stops if a package Bazel put in is not in that list, and if it meets a source it cannot describe, so that a new
dependency cannot be missing from the SBOM unnoticed.
"""

import argparse
import json
import pathlib
import re
import sys
import urllib.parse
import uuid

# Compilers, build rules and test libraries. They are not in the image; they are listed with the scope "excluded".
BUILD_ONLY = re.compile(
    r"^(clang-|cmake-|ninja_|rules_|io_bazel_rules_|com_google_googletest$|com_oracle_openjdk_18$"
    r"|com_envoyproxy_protoc_gen_validate$|bazel_jar_jar$)")
# Parts of Bazel and generated repositories without a source of their own.
NOT_A_SOURCE = re.compile(
    r"^(platforms|bazel_tools|internal_platforms_do_not_use|docker_config|local_config_.*|local_xla|local_tsl"
    r"|gogo_grpc_proto|rules_foreign_cc_framework_.*|rules_java_builtin|px)$")
# The base image and the packages on top of it (bazel/container_images.bzl): described by the image's package list.
BASE = "pem_distroless_base"
BASE_PACKAGE = re.compile(r"^debian13_")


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


def describe_maven(name, attrs, labels):
    """Maven jars fetched by rules_jvm_external (coursier_fetch / pinned_coursier_fetch)."""
    scope = "excluded" if BUILD_ONLY.match(name) else "required"
    repos = [json.loads(r)["repo_url"].rstrip("/") for r in attrs.get("repositories", [])]
    out = []
    for label in sorted(labels):
        m = re.match(r"^:?v1/(https?)/([^/]+/.+\.jar)$", label)
        if not m:
            continue
        url = f"{m[1]}://{m[2]}"
        rel = next((url[len(r) + 1:] for r in repos if url.startswith(r + "/")), m[2].split("/", 1)[-1])
        parts = rel.split("/")
        if len(parts) < 4:
            continue
        group, artifact, version = ".".join(parts[:-3]), parts[-3], parts[-2]
        purl = f"pkg:maven/{group}/{artifact}@{urllib.parse.quote(version, safe='')}"
        out.append(component(f"{group}:{artifact}", version, purl, url=url, bazel=name, scope=scope))
    if out:
        return out
    for raw in attrs.get("artifacts", []):
        art = json.loads(raw)
        g, a, v = art["group"], art["artifact"], art["version"]
        key = re.sub(r"[^A-Za-z0-9]", "_", f"{g}_{a}")
        if any(t.lstrip(":") == key for t in labels):
            purl = f"pkg:maven/{g}/{a}@{urllib.parse.quote(v, safe='')}"
            out.append(component(f"{g}:{a}", v, purl, bazel=name, scope=scope))
    return out


def read_packages(folder):
    """The Debian packages in the image: name -> fields of the control file."""
    out = {}
    for f in sorted(pathlib.Path(folder).iterdir()):
        if f.suffix != ".md5sums":
            fields = dict(re.findall(r"^(Package|Version|Architecture): (.*)$", f.read_text(encoding="utf-8"), re.M))
            out[fields["Package"]] = fields
    return out


def describe_packages(packages, fetched, used):
    """One component a package; those that Bazel put on the base come with address and checksum of the file."""
    files = {}
    for name in filter(BASE_PACKAGE.match, used):
        url = fetched[name][1]["urls"][0]
        package, version = urllib.parse.unquote(url.rsplit("/", 1)[-1]).split("_")[:2]
        # A file name has no epoch: zlib1g_1.3.1 for version 1:1.3.1.
        if package not in packages or packages[package]["Version"].split(":")[-1] != version:
            sys.exit(f"sbom: {package} {version} is not in the image's list of packages")
        files[package] = (url, fetched[name][1]["sha256"])
    for name, p in packages.items():
        url, sha256 = files.get(name, ("", ""))
        version = urllib.parse.quote(p["Version"], safe="")
        purl = f"pkg:deb/debian/{name}@{version}?arch={p['Architecture']}&distro=debian-13"
        yield component(name, p["Version"], purl, url=url, sha256=sha256)


def main():
    ap = argparse.ArgumentParser()
    for flag in ("--deps", "--resolved", "--packages", "--image", "--version", "--commit"):
        ap.add_argument(flag, required=True)
    ap.add_argument("--timestamp", default="", help="UTC, as 2026-01-31T00:00:00Z")
    ap.add_argument("--out", default="-")
    args = ap.parse_args()

    fetched = read_resolved(args.resolved)
    by_repo = {}
    for line in open(args.deps, encoding="utf-8"):
        m = re.match(r"@+([^/]+)//(\S*)", line)  # "@name//package:target (configuration)"
        if m:
            by_repo.setdefault(m[1], set()).add(m[2])
    used = sorted(by_repo)
    if BASE not in used:
        sys.exit(f"sbom: the image is not built on {BASE}; its base is not described here")

    found, unknown = {}, []
    for c in describe_packages(read_packages(args.packages), fetched, used):
        found[c["bom-ref"]] = c
    for name in used:
        if NOT_A_SOURCE.match(name) or name == BASE or BASE_PACKAGE.match(name):
            continue
        rule, attrs = fetched.get(name, ("", {}))
        items = (describe_maven(name, attrs, by_repo[name])
                 if rule in ("coursier_fetch", "pinned_coursier_fetch")
                 else [with_patches(describe(name, rule, attrs), attrs)])
        if not items or items == [None]:
            unknown.append(name)
            continue
        for c in items:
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
