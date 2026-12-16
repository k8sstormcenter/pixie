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
"""Hygiene, out-of-tree, and upstream-extraction guards for Pixie release channels."""

from __future__ import annotations

import argparse
import hashlib
import ipaddress
import os
from pathlib import Path
import re
import subprocess
import sys


# Truncated SHA-256 digests (first 24 hex chars) of internal-only identifiers
# that must never appear in public mainline or upstream-bound commits/diffs.
DENYLIST_TOKEN_SHA256_PREFIXES = frozenset({
    "d20bcf177b60169a92529f6b",
    "0bb09d80600eec3eb9d7793a",
    "3c6e2b168e490cd6ce26c836",
    "a1866c4359fa3e8741f7290c",
    "fbcc4e1a830c7686e09d4d89",
    "d3a356593e3963166b66b2ab",
    "4633ef1c5f37c64cd9b7f409",
    "0c0bb7b2274ffd42d4af3f20",
    "955de2d2a56f87e4434b6ea6",
    "288e86c4a7800ca0512213ea",
    "795b104abe3e4134960ca245",
})

OUT_OF_TREE_MAIN_PREFIXES = (
    "src/vizier/services/adaptive_export/",
    "src/e2e_test/adaptive_export_loadtest/",
    "k8s/vizier/bootstrap/adaptive_export_",
    "src/vizier/services/agent/pem/direct_query_",
    "src/vizier/services/agent/pem/DIRECT_QUERY_",
    "private/",
)

FORK_ONLY_UPSTREAM_PREFIXES = OUT_OF_TREE_MAIN_PREFIXES + (
    ".github/workflows/compat_matrix.yaml",
    ".github/workflows/copybara_pixie_oss.yaml",
    ".github/workflows/e2e_calibrate_soc.yaml",
    ".github/workflows/go_protos.yaml",
    ".github/workflows/pem_kpi.yaml",
    ".github/workflows/perf_clickhouse.yaml",
    ".github/workflows/perf_soc_attack.yaml",
    ".github/workflows/release_channels.yaml",
    ".github/workflows/stirling_kernel_matrix.yaml",
    ".github/workflows/stirling_test.yaml",
    ".sops.yaml",
    "PLATFORM.md",
    "ci/private/",
    "tools/private/",
    "tools/pem-kpi/",
    "terraform/",
)

FORK_INFRA_HYGIENE_SKIP_PREFIXES = (
    ".github/",
    "ci/private/",
    "tools/pem-kpi/",
    "tools/private/",
)

TOKEN_RE = re.compile(r"[A-Za-z][A-Za-z0-9_-]{2,}")
IPV4_RE = re.compile(r"\b(?:\d{1,3}\.){3}\d{1,3}\b")
PRIVATE_KEY_RE = re.compile(r"BEGIN [A-Z0-9 ]*PRIVATE KEY")
INTERNAL_DNS_RE = re.compile(r"\b[a-z0-9-]+\.ts\.net\b", re.IGNORECASE)
CGNAT_NET = ipaddress.ip_network("1" + "00.64.0.0/10")


def run_git(args: list[str], cwd: Path, check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", *args],
        cwd=str(cwd),
        text=True,
        capture_output=True,
        check=check,
    )


def append_summary(markdown: str) -> None:
    step_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if step_summary:
        with Path(step_summary).open("a", encoding="utf-8") as fh:
            fh.write(markdown + "\n")


def scan_text_for_hygiene(label: str, text: str) -> list[str]:
    issues: list[str] = []
    if PRIVATE_KEY_RE.search(text):
        issues.append(f"{label}: contains private key material marker")
    if INTERNAL_DNS_RE.search(text):
        issues.append(f"{label}: contains internal mesh DNS hostname (*.ts.net)")

    for match in IPV4_RE.finditer(text):
        raw_ip = match.group(0)
        try:
            addr = ipaddress.ip_address(raw_ip)
        except ValueError:
            continue
        if addr in CGNAT_NET:
            issues.append(f"{label}: contains CGNAT overlay IPv4 address ({raw_ip})")

    seen_hashes: set[str] = set()
    for tok_match in TOKEN_RE.finditer(text):
        token = tok_match.group(0).lower()
        digest = hashlib.sha256(token.encode("utf-8")).hexdigest()[:24]
        if digest in DENYLIST_TOKEN_SHA256_PREFIXES and digest not in seen_hashes:
            seen_hashes.add(digest)
            issues.append(f"{label}: contains denylisted internal identifier (sha256:{digest[:10]})")
    return issues


def check_range_hygiene(
    repo_root: Path,
    base_ref: str,
    head_ref: str,
    skip_fork_infra_diffs: bool = False,
) -> list[str]:
    issues: list[str] = []
    log_res = run_git(
        ["log", "--format=%h %s%n%b", f"{base_ref}..{head_ref}"],
        cwd=repo_root,
    )
    if log_res.stdout.strip():
        issues.extend(scan_text_for_hygiene(f"commit messages ({base_ref}..{head_ref})", log_res.stdout))

    diff_res = run_git(
        ["diff", "--unified=0", f"{base_ref}...{head_ref}"],
        cwd=repo_root,
    )
    added_lines: list[str] = []
    cur_file = ""
    for line in diff_res.stdout.splitlines():
        if line.startswith("+++ b/"):
            cur_file = line[6:]
            continue
        if line.startswith("+") and not line.startswith("+++"):
            if cur_file == "tools/private/copybara/channel_guard.py":
                continue
            if skip_fork_infra_diffs and any(
                cur_file.startswith(pref) for pref in FORK_INFRA_HYGIENE_SKIP_PREFIXES
            ):
                continue
            added_lines.append(line[1:])
    if added_lines:
        issues.extend(scan_text_for_hygiene(f"added diff lines ({base_ref}...{head_ref})", "\n".join(added_lines)))
    return issues


def cmd_hygiene(args: argparse.Namespace) -> int:
    repo_root = Path(args.repo_root).resolve()
    issues = check_range_hygiene(
        repo_root,
        args.base_ref,
        args.head_ref,
        skip_fork_infra_diffs=True,
    )
    if issues:
        for item in issues:
            print(f"error: {item}", file=sys.stderr)
        return 1
    print(f"ok: public hygiene check passed for {args.base_ref}..{args.head_ref}")
    return 0


def cmd_main_guard(args: argparse.Namespace) -> int:
    repo_root = Path(args.repo_root).resolve()
    diff_files = run_git(
        ["diff", "--name-only", "--diff-filter=ACMR", f"{args.base_ref}...{args.head_ref}"],
        cwd=repo_root,
    ).stdout.splitlines()

    oot_hits = [
        p for p in diff_files if any(p == pref or p.startswith(pref) for pref in OUT_OF_TREE_MAIN_PREFIXES)
    ]
    hygiene_issues = check_range_hygiene(
        repo_root,
        args.base_ref,
        args.head_ref,
        skip_fork_infra_diffs=True,
    )

    if oot_hits or hygiene_issues:
        for path in oot_hits:
            print(
                f"error: out-of-tree path '{path}' cannot be promoted via general-audience main channel",
                file=sys.stderr,
            )
        for issue in hygiene_issues:
            print(f"error: {issue}", file=sys.stderr)
        return 1

    print(
        f"ok: main promotion guard passed ({len(diff_files)} file(s) checked against {args.base_ref})"
    )
    return 0


def cmd_upstream_guard(args: argparse.Namespace) -> int:
    repo_root = Path(args.repo_root).resolve()
    upstream_url = f"https://github.com/{args.upstream_repo}.git"
    upstream_ref = "refs/remotes/_upstream_check/main"
    run_git(
        ["fetch", "--no-tags", "--depth=200", upstream_url, f"refs/heads/{args.upstream_branch}:{upstream_ref}"],
        cwd=repo_root,
    )

    mb_res = run_git(["merge-base", upstream_ref, args.branch_ref], cwd=repo_root, check=False)
    if mb_res.returncode != 0 or not mb_res.stdout.strip():
        print(
            f"error: {args.branch_ref} does not share history with {args.upstream_repo}:{args.upstream_branch}",
            file=sys.stderr,
        )
        return 1
    merge_base = mb_res.stdout.strip()

    diff_files = run_git(
        ["diff", "--name-only", f"{merge_base}...{args.branch_ref}"],
        cwd=repo_root,
    ).stdout.splitlines()
    fork_hits = [
        p for p in diff_files if any(p == pref or p.startswith(pref) for pref in FORK_ONLY_UPSTREAM_PREFIXES)
    ]

    trailers = run_git(
        ["log", "--grep=GitOrigin-RevId", "--oneline", f"{merge_base}..{args.branch_ref}"],
        cwd=repo_root,
    ).stdout.strip()
    hygiene_issues = check_range_hygiene(repo_root, merge_base, args.branch_ref)

    errors: list[str] = []
    for hit in fork_hits:
        errors.append(f"fork-only path present in upstream branch diff: {hit}")
    if trailers:
        errors.append("commits contain Copybara GitOrigin-RevId history (branch must be based on upstream main)")
    errors.extend(hygiene_issues)

    md_lines = [
        f"### Upstream Extraction Verification (`{args.branch_ref}`)",
        "",
        f"- **Upstream base (`{args.upstream_repo}:{args.upstream_branch}`) merge-base**: `{merge_base[:12]}`",
        f"- **Changed files**: `{len(diff_files)}`",
        f"- **Status**: `{'failed' if errors else 'passed'}`",
    ]
    if errors:
        md_lines.append("")
        for err in errors:
            md_lines.append(f"- Error: {err}")
            print(f"error: {err}", file=sys.stderr)
        append_summary("\n".join(md_lines) + "\n")
        return 1

    append_summary("\n".join(md_lines) + "\n")
    print(f"ok: upstream branch {args.branch_ref} is clean off {merge_base[:12]} ({len(diff_files)} file(s))")
    return 0


def resolve_ref_short(repo_root: Path, ref: str) -> str:
    res = run_git(["rev-parse", "--short=12", ref], cwd=repo_root, check=False)
    return res.stdout.strip() if res.returncode == 0 else "not-initialized"


def latest_tag_matching(repo_root: Path, pattern: str, exclude_hyphen: bool = False) -> str:
    res = run_git(["tag", "-l", pattern, "--sort=-creatordate"], cwd=repo_root, check=False)
    if res.returncode != 0:
        return "none"
    for line in res.stdout.splitlines():
        tag = line.strip()
        if not tag:
            continue
        ver = tag.rsplit("/", 1)[-1]
        if exclude_hyphen and "-" in ver:
            continue
        return tag
    return "none"


def cmd_dashboard(args: argparse.Namespace) -> int:
    repo_root = Path(args.repo_root).resolve()
    main_sha = resolve_ref_short(repo_root, "origin/main")
    beta_sha = resolve_ref_short(repo_root, "origin/channel/beta")
    alpha_sha = resolve_ref_short(repo_root, "origin/channel/alpha")

    vz_stable = latest_tag_matching(repo_root, "release/vizier/v*", exclude_hyphen=True)
    vz_beta = latest_tag_matching(repo_root, "release/vizier/v*-beta.*")
    vz_alpha = latest_tag_matching(repo_root, "release/vizier/v*-alpha.*")
    cl_stable = latest_tag_matching(repo_root, "release/cloud/v*", exclude_hyphen=True)
    cl_pre = latest_tag_matching(repo_root, "release/cloud/v*-*")

    lines = [
        "### Pixie Release Channel Topology",
        "",
        "| Channel | Branch | Current SHA | Latest Vizier Tag | Latest Cloud Tag | Audience |",
        "| --- | --- | --- | --- | --- | --- |",
        f"| **Stable** | `main` | `{main_sha}` | `{vz_stable}` | `{cl_stable}` | General audience |",
        f"| **Beta** | `channel/beta` | `{beta_sha}` | `{vz_beta}` | `{cl_pre}` | Burn-in & upstream review |",
        f"| **Alpha** | `channel/alpha` | `{alpha_sha}` | `{vz_alpha}` | `{cl_pre}` | Bleeding-edge validation |",
        "",
    ]
    md = "\n".join(lines)
    print(md)
    if args.summary:
        append_summary(md)
    return 0


def build_parser() -> argparse.ArgumentParser:
    default_repo_root = Path(__file__).resolve().parents[3]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-root", default=str(default_repo_root), help="Repository root")
    sub = parser.add_subparsers(dest="command", required=True)

    p_hyg = sub.add_parser("hygiene-check", help="Run public-repo hygiene scan on commit range")
    p_hyg.add_argument("--base-ref", required=True)
    p_hyg.add_argument("--head-ref", default="HEAD")
    p_hyg.set_defaults(func=cmd_hygiene)

    p_main = sub.add_parser("main-guard", help="Enforce out-of-tree and hygiene guards for main promotion")
    p_main.add_argument("--base-ref", default="origin/main")
    p_main.add_argument("--head-ref", required=True)
    p_main.set_defaults(func=cmd_main_guard)

    p_up = sub.add_parser("upstream-branch-guard", help="Verify upstream-pr/* branch cleanliness")
    p_up.add_argument("--branch-ref", required=True)
    p_up.add_argument("--upstream-repo", default="pixie-io/pixie")
    p_up.add_argument("--upstream-branch", default="main")
    p_up.set_defaults(func=cmd_upstream_guard)

    p_dash = sub.add_parser("dashboard", help="Render release channel topology summary")
    p_dash.add_argument("--summary", action="store_true")
    p_dash.set_defaults(func=cmd_dashboard)

    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
