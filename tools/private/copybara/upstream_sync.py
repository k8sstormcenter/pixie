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
"""Automated upstream mirror bootstrap, 3-way merge, and release-channel sync."""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
from typing import Any, Dict, List, Mapping, Optional, Sequence, Set, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import channel_guard  # noqa: E402

CONFLICT_LABEL = "upstream-conflict"
CONFLICT_LABEL_COLOR = "d93f0b"
CONFLICT_LABEL_DESC = "Upstream or channel merge conflict"
DEFAULT_UPSTREAM_URL = "https://github.com/pixie-io/pixie.git"
DEFAULT_UPSTREAM_BRANCH = "main"
DEFAULT_SEED_REV = "1d024d972e7bc1ad7a27d76c997325eebe5e72a1"
DEFAULT_MIRROR_BRANCH = "upstream/main"
DEFAULT_TARGET_BRANCH = "main"
DEFAULT_CHANNEL_BETA = "channel/beta"
DEFAULT_CHANNEL_ALPHA = "channel/alpha"
DEFAULT_CI_TIMEOUT_SEC = 14400.0
MIN_STIRLING_GATE_TARGETS: Tuple[str, ...] = (
    "//src/vizier/services/agent/pem:pem",
    "//src/vizier/services/agent/kelvin:kelvin",
    "//src/shared/k8sauth:k8sauth_test",
    "//src/shared/p2filter:p2filter_test",
    "//src/shared/services/authcontext:authcontext_test",
    "//src/vizier/services/query_broker/controllers:controllers_test",
    "//src/vizier/services/agent/pem:tracepoint_manager_test",
    "//src/vizier/services/agent/pem:direct_query_server_test",
)
FALLBACK_ALL_SRC_TARGETS: Tuple[str, ...] = ("//src/...", "-//src/experimental/...")
DEFAULT_MAX_DERIVED_TESTS = 64
_POISON_BUILD_FILES: Tuple[str, ...] = (
    "WORKSPACE",
    ".bazelrc",
    "BUILD.bazel",
    "go.mod",
    "go.sum",
    "go_deps.bzl",
    "docker.properties",
)


def run_bazel(
    args: List[str],
    cwd: Path,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["bazel", *args],
        cwd=str(cwd),
        text=True,
        capture_output=True,
        check=False,
    )


def resolve_bazel_test_targets(
    repo_root: Path,
    base_ref: str = "origin/main",
    head_ref: str = "HEAD",
    max_targets: int = DEFAULT_MAX_DERIVED_TESTS,
) -> List[str]:
    mb_res = run_git(["merge-base", base_ref, head_ref], cwd=repo_root, check=False)
    if mb_res.returncode != 0 or not mb_res.stdout.strip():
        print(
            f"warning: git merge-base {base_ref} {head_ref} failed, falling back to //src/...",
            file=sys.stderr,
        )
        return list(FALLBACK_ALL_SRC_TARGETS)

    diff_res = run_git(
        ["diff", "--name-only", mb_res.stdout.strip(), head_ref],
        cwd=repo_root,
        check=False,
    )
    if diff_res.returncode != 0:
        print("warning: git diff failed, falling back to //src/...", file=sys.stderr)
        return list(FALLBACK_ALL_SRC_TARGETS)

    changed = [p.strip() for p in diff_res.stdout.splitlines() if p.strip()]
    for path in changed:
        if path in _POISON_BUILD_FILES or path.startswith("bazel/"):
            return list(FALLBACK_ALL_SRC_TARGETS)

    def _nearest_bazel_pkg(rel_path: str) -> Optional[str]:
        cur = Path(rel_path).parent
        while cur.as_posix() not in ("", "."):
            top = cur.parts[0] if cur.parts else ""
            if top not in ("src", "third_party"):
                break
            if (repo_root / cur / "BUILD.bazel").is_file():
                return f"//{cur.as_posix()}:all"
            if cur.parent == cur:
                break
            cur = cur.parent
        return None

    seeds: Set[str] = set()
    for p in changed:
        if not (p.startswith("src/") or p.startswith("third_party/")):
            continue
        name = Path(p).name
        if p.endswith(".md") or name == "OWNERS" or name.startswith("LICENSE"):
            continue
        fp = repo_root / p
        if p.endswith("/BUILD.bazel") or p.endswith(".bzl") or not fp.is_file():
            pkg = _nearest_bazel_pkg(p)
            if pkg:
                seeds.add(pkg)
        else:
            q_file = run_bazel(["query", "--noshow_progress", p], cwd=repo_root)
            if q_file.returncode == 0:
                seeds.add(p)
            else:
                combined_err = (q_file.stderr or "") + (q_file.stdout or "")
                is_untracked_file = (
                    "not declared in package" in combined_err or "no such target" in combined_err
                )
                has_pkg_error = "contains errors" in combined_err or "syntax error" in combined_err
                if is_untracked_file and not has_pkg_error:
                    continue
                print(f"warning: bazel query failed on {p}, falling back to //src/...", file=sys.stderr)
                return list(FALLBACK_ALL_SRC_TARGETS)

    if not seeds:
        return list(MIN_STIRLING_GATE_TARGETS)

    seed_expr = " ".join(sorted(seeds))
    query_expr = (
        f"kind('.*_test rule', rdeps(//src/..., set({seed_expr}))) "
        "except attr('tags', 'requires_bpf|requires_root|manual|disabled_flaky_test', //src/...)"
    )
    rdeps_res = run_bazel(["query", "--noshow_progress", query_expr], cwd=repo_root)
    if rdeps_res.returncode != 0:
        print("warning: bazel rdeps query failed, falling back to //src/...", file=sys.stderr)
        return list(FALLBACK_ALL_SRC_TARGETS)

    derived = sorted({line.strip() for line in rdeps_res.stdout.splitlines() if line.strip().startswith("//")})
    cap = max(max_targets, len(MIN_STIRLING_GATE_TARGETS))
    merged = list(MIN_STIRLING_GATE_TARGETS)
    seen = set(merged)
    extra = [t for t in derived if t not in seen]
    allowed_extra = cap - len(merged)
    dropped = max(0, len(extra) - allowed_extra)
    for target in extra[:allowed_extra]:
        merged.append(target)
        seen.add(target)
    if dropped > 0:
        cap_msg = f"- **Bazel rdeps cap**: selected `{len(merged)}` test targets (`{dropped}` additional capped)"
        print(cap_msg, file=sys.stderr)
        append_summary(cap_msg)
    return merged


def run_git(
    args: List[str],
    cwd: Path,
    check: bool = True,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", *args],
        cwd=str(cwd),
        text=True,
        capture_output=True,
        check=check,
    )


def _gh_env() -> Dict[str, str]:
    env = dict(os.environ)
    token = env.get("GITHUB_TOKEN", "")
    if token:
        env["GH_TOKEN"] = token
        env["GITHUB_TOKEN"] = token
    return env


def run_gh(
    args: List[str],
    cwd: Path,
    check: bool = False,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["gh", *args],
        cwd=str(cwd),
        env=_gh_env(),
        text=True,
        capture_output=True,
        check=check,
    )


def append_summary(markdown: str) -> None:
    step_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if step_summary:
        with Path(step_summary).open("a", encoding="utf-8") as fh:
            fh.write(markdown + "\n")


def emit_summary(markdown: str, use_summary: bool) -> None:
    print(markdown)
    if use_summary:
        append_summary(markdown)


def ref_exists(repo_root: Path, ref: str) -> bool:
    res = run_git(["rev-parse", "--verify", "--quiet", ref], cwd=repo_root, check=False)
    return res.returncode == 0


def is_ancestor(repo_root: Path, ancestor: str, descendant: str) -> bool:
    res = run_git(["merge-base", "--is-ancestor", ancestor, descendant], cwd=repo_root, check=False)
    return res.returncode == 0


def latest_git_origin_rev_id(repo_root: Path, ref: str) -> Optional[str]:
    if not ref_exists(repo_root, ref):
        return None
    res = run_git(
        ["log", "-n", "1", "--grep=^GitOrigin-RevId:", "--format=%B", ref],
        cwd=repo_root,
        check=False,
    )
    if res.returncode != 0:
        return None
    pattern = re.compile(r"^GitOrigin-RevId:\s*([0-9a-fA-F]{7,40})\s*$")
    for line in reversed(res.stdout.splitlines()):
        match = pattern.match(line)
        if match:
            return match.group(1).lower()
    return None


def infer_repo_slug(repo_root: Path, remote: str = "origin") -> Optional[str]:
    env_slug = os.environ.get("GITHUB_REPOSITORY", "").strip()
    if "/" in env_slug:
        return env_slug
    res = run_git(["remote", "get-url", remote], cwd=repo_root, check=False)
    if res.returncode != 0:
        return None
    url = res.stdout.strip()
    https_match = re.match(r"^https?://github\.com/([^/]+/[^/]+?)(?:\.git)?/?$", url)
    if https_match:
        return https_match.group(1)
    ssh_match = re.match(r"^git@github\.com:([^/]+/[^/]+?)(?:\.git)?$", url)
    if ssh_match:
        return ssh_match.group(1)
    return None


def _extract_pr_number(pr_url_or_ref: str, repo_root: Path) -> Optional[str]:
    if pr_url_or_ref.isdigit():
        return pr_url_or_ref
    match = re.search(r"/pull/(\d+)$", pr_url_or_ref)
    if match:
        return match.group(1)
    res = run_gh(["pr", "view", pr_url_or_ref, "--json", "number"], cwd=repo_root, check=False)
    if res.returncode == 0 and res.stdout.strip():
        try:
            data = json.loads(res.stdout)
            if data.get("number") is not None:
                return str(data["number"])
        except (json.JSONDecodeError, TypeError):
            pass
    return None


def select_ci_workflows(
    head_branch: str,
    head_sha: str,
    base_branch: str,
    pr_number: Optional[str],
    changed_files: List[str],
) -> List[Tuple[str, List[str]]]:
    touches_stirling = any(p.startswith("src/stirling/") for p in changed_files)
    pem_suite = "uprobe-stress" if touches_stirling else "smoke"
    pem_args = [
        "workflow",
        "run",
        "pem_kpi.yaml",
        "--ref",
        head_branch,
        "-f",
        f"ref={head_sha}",
        "-f",
        f"suite={pem_suite}",
    ]
    if touches_stirling:
        pem_args.extend(["-f", "kernels=6.8.12"])
    workflows: List[Tuple[str, List[str]]] = [
        (
            "filename_linter.yaml",
            ["workflow", "run", "filename_linter.yaml", "--ref", head_branch, "-f", f"base_ref={base_branch}"],
        ),
    ]
    if pr_number:
        workflows.append((
            "pr_description_linter.yaml",
            ["workflow", "run", "pr_description_linter.yaml", "--ref", head_branch, "-f", f"pr_number={pr_number}"],
        ))
    workflows.extend([
        (
            "pr_linter.yml",
            ["workflow", "run", "pr_linter.yml", "--ref", head_branch, "-f", f"base_ref={base_branch}"],
        ),
        (
            "pr_genfiles.yml",
            ["workflow", "run", "pr_genfiles.yml", "--ref", head_branch, "-f", f"base_ref={base_branch}"],
        ),
        (
            "trivy_fs.yaml",
            ["workflow", "run", "trivy_fs.yaml", "--ref", head_branch],
        ),
        (
            "stirling_test.yaml",
            [
                "workflow",
                "run",
                "stirling_test.yaml",
                "--ref",
                head_branch,
                "-f",
                f"ref={head_sha}",
                "-f",
                "config=clang",
                "-f",
                "targets=auto",
                "-f",
                f"base_ref={base_branch}",
            ],
        ),
        (
            "pem_kpi.yaml",
            pem_args,
        ),
    ])
    return workflows


def _record_gate_failure_signal(
    repo_root: Path,
    pr_ref: str,
    head_branch: str,
    base_branch: str,
    head_sha: str,
    reason: str,
) -> None:
    ensure_label(repo_root, CONFLICT_LABEL)
    run_gh(["pr", "edit", pr_ref, "--add-label", CONFLICT_LABEL], cwd=repo_root, check=False)
    issue_body = "\n".join([
        f"PR: {pr_ref}",
        f"Head: `{head_branch}` (`{head_sha[:12]}`) -> `{base_branch}`",
        f"Reason: {reason}",
    ])
    upsert_issue(
        repo_root,
        f"chore(ci): merge gate blocked for {head_branch} into {base_branch}",
        issue_body,
        label=CONFLICT_LABEL,
    )


def _parse_iso8601_utc(ts_str: str) -> float:
    if not ts_str:
        return 0.0
    for fmt in ("%Y-%m-%dT%H:%M:%S.%fZ", "%Y-%m-%dT%H:%M:%SZ"):
        try:
            dt = datetime.strptime(ts_str, fmt).replace(tzinfo=timezone.utc)
            return dt.timestamp()
        except ValueError:
            continue
    return 0.0


def _review_user_dict(review: Mapping[str, Any]) -> Optional[Mapping[str, Any]]:
    for key in ("user", "author"):
        val = review.get(key)
        if isinstance(val, Mapping):
            return val
    return None


def _is_bot_reviewer(review: Mapping[str, Any]) -> bool:
    author = _review_user_dict(review)
    if author is None:
        return True
    login = str(author.get("login") or "").strip().lower()
    if not login:
        return True
    if bool(author.get("is_bot")):
        return True
    typename = str(author.get("__typename") or author.get("type") or "").strip().lower()
    if typename == "bot":
        return True
    if login.endswith("[bot]") or login in ("github-actions", "dependabot", "renovate"):
        return True
    return False


def _parse_approver_allowlist(raw: Optional[str] = None) -> Set[str]:
    source = os.environ.get("UPSTREAM_SYNC_APPROVERS", "") if raw is None else raw
    allowed: Set[str] = set()
    for token in re.split(r"[,\s]+", source):
        cleaned = token.strip().lstrip("@").lower()
        if cleaned and not cleaned.endswith("[bot]"):
            allowed.add(cleaned)
    return allowed


def _parse_paginated_reviews_json(raw_text: str) -> Optional[List[Dict[str, Any]]]:
    """Parse gh api --paginate output (single JSON array or concatenated page arrays)."""
    text = raw_text.strip()
    if not text:
        return []
    decoder = json.JSONDecoder()
    idx = 0
    n = len(text)
    out: List[Dict[str, Any]] = []
    while idx < n:
        while idx < n and text[idx].isspace():
            idx += 1
        if idx >= n:
            break
        try:
            chunk, end_idx = decoder.raw_decode(text, idx)
        except json.JSONDecodeError:
            return None
        idx = end_idx
        if not isinstance(chunk, list):
            return None
        for item in chunk:
            if isinstance(item, list):
                for sub in item:
                    if isinstance(sub, dict):
                        out.append(sub)
            elif isinstance(item, dict):
                out.append(item)
    return out


def _check_pr_approval(
    pr_info: Mapping[str, Any],
    reviews: Sequence[Mapping[str, Any]],
    head_sha: str,
    approvers_raw: Optional[str] = None,
) -> Tuple[bool, str]:
    """Verify explicit allowlisted human approval pinned to exact head_sha.

    Requires:
    1. Non-empty reviewDecision (if present) == "APPROVED" (veto when non-empty).
    2. Zero active CHANGES_REQUESTED reviews across all reviewers.
    3. Explicit non-empty UPSTREAM_SYNC_APPROVERS allowlist (fail-closed when unset).
    4. >= 1 non-bot allowlisted reviewer whose latest actionable review is APPROVED
       with commit_id == head_sha (prevents stale approvals across force-pushes).
    """
    review_decision = str(pr_info.get("reviewDecision") or "").strip()
    if review_decision and review_decision != "APPROVED":
        return (False, review_decision)

    latest_by_user: Dict[str, Mapping[str, Any]] = {}
    for rev in reviews:
        if not isinstance(rev, Mapping):
            continue
        author = _review_user_dict(rev)
        if author is None:
            continue
        login = str(author.get("login") or "").strip().lower()
        if not login:
            continue
        state = str(rev.get("state") or "").strip().upper()
        if state in ("APPROVED", "CHANGES_REQUESTED", "DISMISSED"):
            latest_by_user[login] = rev

    for rev in latest_by_user.values():
        if str(rev.get("state") or "").strip().upper() == "CHANGES_REQUESTED":
            return (False, "CHANGES_REQUESTED")

    allowlist = _parse_approver_allowlist(approvers_raw)
    if not allowlist:
        return (False, "UNAPPROVED: UPSTREAM_SYNC_APPROVERS unset")

    expected_oid = head_sha.strip().lower()
    if not expected_oid:
        return (False, "UNAPPROVED: empty head SHA")

    saw_stale = False
    for login, rev in latest_by_user.items():
        if str(rev.get("state") or "").strip().upper() != "APPROVED":
            continue
        if _is_bot_reviewer(rev) or login not in allowlist:
            continue
        commit_oid = str(rev.get("commit_id") or "").strip().lower()
        if not commit_oid:
            commit_obj = rev.get("commit")
            if isinstance(commit_obj, Mapping):
                commit_oid = str(commit_obj.get("oid") or "").strip().lower()
        if commit_oid == expected_oid:
            return (True, "APPROVED")
        saw_stale = True

    if saw_stale:
        return (False, "STALE_APPROVAL")
    return (False, review_decision or "UNREVIEWED")


def _reuse_existing_merge_head(
    repo_root: Path,
    remote: str,
    branch_name: str,
    parent_a: str,
    parent_b: str,
    candidate_head: str,
) -> Optional[str]:
    """Return existing remote branch SHA if it already cleanly represents candidate_head."""
    remote_ref = f"refs/remotes/{remote}/{branch_name}"
    if not ref_exists(repo_root, remote_ref):
        return None
    existing_sha = run_git(["rev-parse", f"{remote_ref}^{{commit}}"], cwd=repo_root).stdout.strip()
    if not (
        is_ancestor(repo_root, parent_a, existing_sha)
        and is_ancestor(repo_root, parent_b, existing_sha)
    ):
        return None
    diff_res = run_git(["diff", "--quiet", candidate_head, existing_sha], cwd=repo_root, check=False)
    if diff_res.returncode != 0:
        return None
    return existing_sha


def _first_line(res: subprocess.CompletedProcess[str]) -> str:
    text = (res.stderr or res.stdout).strip()
    return text.splitlines()[0] if text else f"exit {res.returncode}"


def dispatch_and_gate_pr(
    repo_root: Path,
    remote: str,
    head_branch: str,
    head_sha: str,
    base_branch: str,
    pr_ref: str,
    pr_number: Optional[str],
    changed_files: List[str],
    wait_for_ci: bool = True,
    ci_timeout_sec: float = DEFAULT_CI_TIMEOUT_SEC,
    ci_poll_sec: float = 20.0,
    dispatch_cascade_on_merge: bool = True,
) -> Tuple[str, bool]:
    """Dispatch workflow_dispatch CI, poll to green, merge PR, and optionally cascade."""
    dispatched_epoch = time.time()
    workflows = select_ci_workflows(head_branch, head_sha, base_branch, pr_number, changed_files)

    for wf_name, cmd_args in workflows:
        res = run_gh(cmd_args, cwd=repo_root, check=False)
        if res.returncode != 0:
            err_line = _first_line(res)
            print(f"::warning::Failed to dispatch {wf_name} on {head_branch}: {err_line}")
            _record_gate_failure_signal(
                repo_root,
                pr_ref,
                head_branch,
                base_branch,
                head_sha,
                f"CI dispatch failed for `{wf_name}` ({err_line})",
            )
            return (f"CI dispatch failed for `{wf_name}`; left PR open", False)

    if not wait_for_ci:
        auto_res = run_gh(["pr", "merge", pr_ref, "--auto", "--merge"], cwd=repo_root, check=False)
        if auto_res.returncode != 0:
            print(f"::notice::Auto-merge not enabled on PR {pr_ref}: {_first_line(auto_res)}")
        return (f"dispatched {len(workflows)} CI workflow(s)", False)

    repo_slug = infer_repo_slug(repo_root, remote)
    if repo_slug is None:
        return (f"dispatched {len(workflows)} CI workflow(s) (no GitHub slug to poll)", False)

    wf_names = [wf_name for wf_name, _ in workflows]
    first_iter = True
    while True:
        if ci_poll_sec > 0:
            time.sleep(min(ci_poll_sec, 5.0) if first_iter else ci_poll_sec)
        first_iter = False

        runs_res = run_gh(
            [
                "api",
                f"repos/{repo_slug}/actions/runs?head_sha={head_sha}&event=workflow_dispatch&per_page=100",
            ],
            cwd=repo_root,
            check=False,
        )
        if runs_res.returncode != 0 or not runs_res.stdout.strip():
            if time.time() - dispatched_epoch >= ci_timeout_sec:
                break
            continue
        try:
            runs_data = json.loads(runs_res.stdout)
            workflow_runs = runs_data.get("workflow_runs", [])
        except (json.JSONDecodeError, TypeError, AttributeError):
            if time.time() - dispatched_epoch >= ci_timeout_sec:
                break
            continue

        matched_runs: Dict[str, Dict[str, object]] = {}
        for wf_name in wf_names:
            candidates: List[Tuple[float, Dict[str, object]]] = []
            for run in workflow_runs:
                if not isinstance(run, dict):
                    continue
                path = str(run.get("path") or "")
                if not (path == wf_name or path.endswith(f"/{wf_name}")):
                    continue
                created_at = str(run.get("created_at") or "")
                created_epoch = _parse_iso8601_utc(created_at)
                if created_at and created_epoch < dispatched_epoch - 30.0:
                    continue
                candidates.append((created_epoch, run))
            if candidates:
                candidates.sort(key=lambda item: item[0], reverse=True)
                matched_runs[wf_name] = candidates[0][1]

        if len(matched_runs) < len(wf_names):
            if time.time() - dispatched_epoch >= ci_timeout_sec:
                break
            continue
        if any(str(r.get("status") or "") != "completed" for r in matched_runs.values()):
            if time.time() - dispatched_epoch >= ci_timeout_sec:
                break
            continue

        failed = [
            f"{wf_name}({r.get('conclusion')})"
            for wf_name, r in matched_runs.items()
            if str(r.get("conclusion") or "") != "success"
        ]
        if failed:
            failed_str = ", ".join(failed)
            print(f"::warning::CI failed on PR {pr_ref}: {failed_str}; leaving PR unmerged.")
            _record_gate_failure_signal(
                repo_root,
                pr_ref,
                head_branch,
                base_branch,
                head_sha,
                f"CI failed ({failed_str})",
            )
            return (f"CI failed ({failed_str}); PR left open", False)

        checks_res = run_gh(
            ["api", f"repos/{repo_slug}/commits/{head_sha}/check-runs?per_page=100"],
            cwd=repo_root,
            check=False,
        )
        if checks_res.returncode == 0 and checks_res.stdout.strip():
            try:
                checks_data = json.loads(checks_res.stdout)
                check_runs = checks_data.get("check_runs", [])
            except (json.JSONDecodeError, TypeError, AttributeError):
                check_runs = []
            latest_by_name: Dict[str, Dict[str, object]] = {}
            for idx_cr, c in enumerate(check_runs):
                if not isinstance(c, dict):
                    continue
                cr_name = str(c.get("name") or f"check-{idx_cr}")
                cr_id = c.get("id")
                prev = latest_by_name.get(cr_name)
                if prev is None:
                    latest_by_name[cr_name] = c
                else:
                    prev_id = prev.get("id")
                    if isinstance(cr_id, int) and isinstance(prev_id, int):
                        if cr_id >= prev_id:
                            latest_by_name[cr_name] = c
                    else:
                        latest_by_name[cr_name] = c
            deduped_checks = list(latest_by_name.values())
            pending_checks = [
                c for c in deduped_checks if str(c.get("status") or "") != "completed"
            ]
            if pending_checks:
                if time.time() - dispatched_epoch >= ci_timeout_sec:
                    break
                continue
            bad_checks = [
                c
                for c in deduped_checks
                if str(c.get("conclusion") or "") not in ("success", "neutral", "skipped")
            ]
            if bad_checks:
                name = str(bad_checks[0].get("name") or "unknown")
                conclusion = str(bad_checks[0].get("conclusion") or "unknown")
                print(f"::warning::check-run '{name}' failed ({conclusion}) on PR {pr_ref}; leaving PR unmerged.")
                _record_gate_failure_signal(
                    repo_root,
                    pr_ref,
                    head_branch,
                    base_branch,
                    head_sha,
                    f"check-run `{name}`={conclusion}",
                )
                return (f"check-run `{name}`={conclusion}; PR left open", False)

        view_res = run_gh(
            [
                "pr",
                "view",
                pr_ref,
                "--json",
                "number,state,isDraft,reviewDecision,headRefOid",
            ],
            cwd=repo_root,
            check=False,
        )
        if view_res.returncode == 0 and view_res.stdout.strip():
            try:
                pr_info = json.loads(view_res.stdout)
            except (json.JSONDecodeError, TypeError):
                pr_info = None
            if isinstance(pr_info, dict):
                state = str(pr_info.get("state") or "")
                is_draft = bool(pr_info.get("isDraft"))
                head_oid = str(pr_info.get("headRefOid") or "")
                resolved_num = pr_number or (
                    str(pr_info["number"]) if pr_info.get("number") is not None else None
                )
                if state != "OPEN" or is_draft:
                    return (f"CI green; PR not mergeable (state={state}, draft={is_draft})", False)
                if head_oid and head_oid != head_sha:
                    return ("PR head changed during CI; skipped merge", False)
                if not resolved_num:
                    return ("CI green; unable to determine PR number for review check", False)
                revs_res = run_gh(
                    [
                        "api",
                        "--paginate",
                        f"repos/{repo_slug}/pulls/{resolved_num}/reviews?per_page=100",
                    ],
                    cwd=repo_root,
                    check=False,
                )
                if revs_res.returncode != 0 or not revs_res.stdout.strip():
                    return ("CI green; unable to query PR reviews", False)
                reviews_list = _parse_paginated_reviews_json(revs_res.stdout)
                if reviews_list is None:
                    return ("CI green; unable to parse PR reviews", False)
                approved, review_status = _check_pr_approval(pr_info, reviews_list, head_sha)
                if not approved:
                    return (
                        f"CI green; awaiting review ({review_status})",
                        False,
                    )
            else:
                return ("CI green; unable to parse PR review metadata", False)
        else:
            return ("CI green; unable to query PR review metadata", False)

        merge_res = run_gh(["pr", "merge", pr_ref, "--merge"], cwd=repo_root, check=False)
        if merge_res.returncode == 0:
            run_git(["fetch", remote, "--prune"], cwd=repo_root, check=False)
            if dispatch_cascade_on_merge:
                run_gh(
                    ["workflow", "run", "release_channels.yaml", "-f", "action=cascade"],
                    cwd=repo_root,
                    check=False,
                )
            return (f"CI green ({len(workflows)} workflow(s)); merged into `{base_branch}`", True)

        first_line = _first_line(merge_res)
        run_gh(["pr", "merge", pr_ref, "--auto", "--merge"], cwd=repo_root, check=False)
        print(f"::warning::CI green on PR {pr_ref}, but merge was blocked: {first_line}")
        return (f"CI green; merge blocked ({first_line})", False)

    print(f"::warning::Timed out waiting for CI on PR {pr_ref}; leaving PR open.")
    _record_gate_failure_signal(
        repo_root,
        pr_ref,
        head_branch,
        base_branch,
        head_sha,
        f"CI poll timed out after {ci_timeout_sec}s",
    )
    return ("CI poll timed out; PR left open", False)


def gpg_signing_enabled(repo_root: Path) -> bool:
    res = run_git(["config", "--get", "commit.gpgsign"], cwd=repo_root, check=False)
    return res.returncode == 0 and res.stdout.strip().lower() == "true"


def ensure_label(repo_root: Path, label: str = CONFLICT_LABEL) -> None:
    res = run_gh(
        [
            "label",
            "create",
            label,
            "--color",
            CONFLICT_LABEL_COLOR,
            "--description",
            CONFLICT_LABEL_DESC,
            "--force",
        ],
        cwd=repo_root,
        check=False,
    )
    if res.returncode != 0:
        detail = (res.stderr or res.stdout).strip().splitlines()[:1]
        msg = detail[0] if detail else f"exit {res.returncode}"
        print(f"::notice::Could not ensure label '{label}': {msg}")


def upsert_issue(
    repo_root: Path,
    title: str,
    body: str,
    label: str = CONFLICT_LABEL,
) -> Optional[str]:
    ensure_label(repo_root, label)
    list_res = run_gh(
        [
            "issue",
            "list",
            "--state",
            "open",
            "--label",
            label,
            "--json",
            "number,title,url",
        ],
        cwd=repo_root,
        check=False,
    )
    if list_res.returncode == 0 and list_res.stdout.strip():
        try:
            issues = json.loads(list_res.stdout)
            for issue in issues:
                if issue.get("title") == title:
                    num = issue.get("number")
                    url = issue.get("url") or f"#{num}"
                    if num is not None:
                        run_gh(
                            ["issue", "edit", str(num), "--body", body],
                            cwd=repo_root,
                            check=False,
                        )
                    print(f"::notice::Reusing existing open issue {url} for '{title}'.")
                    return str(url)
        except json.JSONDecodeError:
            pass

    create_res = run_gh(
        [
            "issue",
            "create",
            "--label",
            label,
            "--title",
            title,
            "--body",
            body,
        ],
        cwd=repo_root,
        check=False,
    )
    if create_res.returncode == 0:
        url = create_res.stdout.strip()
        print(f"Opened issue: {url}")
        return url or title

    err = (create_res.stderr or create_res.stdout).strip()
    print(f"::warning::Failed to create issue '{title}': {err}")
    return None


def _is_actions_pr_disabled(stderr_text: str) -> bool:
    lowered = stderr_text.lower()
    return (
        "not permitted to create or approve pull requests" in lowered
        or "github actions is not permitted" in lowered
    )


def open_or_update_pr(
    repo_root: Path,
    head_branch: str,
    base_branch: str,
    title: str,
    body: str,
    *,
    draft: bool = False,
    label: Optional[str] = None,
    auto_merge: bool = False,
    fallback_issue_label: str = CONFLICT_LABEL,
    head_sha: Optional[str] = None,
    changed_files: Optional[List[str]] = None,
    dispatch_ci: bool = False,
    wait_for_ci: bool = True,
    ci_timeout_sec: float = DEFAULT_CI_TIMEOUT_SEC,
    ci_poll_sec: float = 20.0,
    remote: str = "origin",
    dispatch_cascade_on_merge: bool = True,
) -> Tuple[Optional[str], bool]:
    """Open or update a PR using GITHUB_TOKEN.

    Returns (url_or_ref, used_issue_fallback).
    """
    if label:
        ensure_label(repo_root, label)

    list_res = run_gh(
        [
            "pr",
            "list",
            "--state",
            "open",
            "--head",
            head_branch,
            "--base",
            base_branch,
            "--json",
            "number,url",
        ],
        cwd=repo_root,
        check=False,
    )
    existing_num: Optional[str] = None
    existing_url: Optional[str] = None
    if list_res.returncode == 0 and list_res.stdout.strip():
        try:
            prs = json.loads(list_res.stdout)
            if prs:
                existing_num = str(prs[0]["number"])
                existing_url = str(prs[0].get("url") or f"#{existing_num}")
        except (json.JSONDecodeError, KeyError, TypeError):
            pass

    if existing_num:
        edit_args = ["pr", "edit", existing_num, "--title", title, "--body", body]
        if label:
            edit_args.extend(["--add-label", label])
        run_gh(edit_args, cwd=repo_root, check=False)
        pr_ref = existing_num
        pr_url = existing_url
    else:
        create_args = [
            "pr",
            "create",
            "--base",
            base_branch,
            "--head",
            head_branch,
            "--title",
            title,
            "--body",
            body,
        ]
        if draft:
            create_args.append("--draft")
        if label:
            create_args.extend(["--label", label])
        create_res = run_gh(create_args, cwd=repo_root, check=False)
        if create_res.returncode != 0:
            err_text = (create_res.stderr or create_res.stdout).strip()
            if _is_actions_pr_disabled(err_text):
                print(
                    "::warning::Allow GitHub Actions to create and approve pull requests is "
                    "disabled in repository settings; falling back to deduplicated issue."
                )
            else:
                first_line = err_text.splitlines()[0] if err_text else f"exit {create_res.returncode}"
                print(
                    f"::warning::gh pr create failed for {head_branch} -> {base_branch} "
                    f"({first_line}); falling back to deduplicated issue."
                )
            issue_body = (
                f"{body}\n\n"
                f"Branch: `{head_branch}` -> `{base_branch}`\n"
                f"Note: PR creation failed ({err_text or 'unknown error'})."
            )
            issue_url = upsert_issue(repo_root, title, issue_body, label=fallback_issue_label)
            return issue_url, True
        pr_url = create_res.stdout.strip()
        pr_ref = pr_url or head_branch

    if not draft and dispatch_ci and head_sha:
        pr_num = existing_num or _extract_pr_number(pr_ref, repo_root)
        gate_msg, _merged = dispatch_and_gate_pr(
            repo_root,
            remote=remote,
            head_branch=head_branch,
            head_sha=head_sha,
            base_branch=base_branch,
            pr_ref=pr_ref,
            pr_number=pr_num,
            changed_files=changed_files or [],
            wait_for_ci=wait_for_ci,
            ci_timeout_sec=ci_timeout_sec,
            ci_poll_sec=ci_poll_sec,
            dispatch_cascade_on_merge=dispatch_cascade_on_merge,
        )
        print(f"PR gate status ({pr_ref}): {gate_msg}")
    elif auto_merge and not draft:
        merge_res = run_gh(["pr", "merge", pr_ref, "--auto", "--merge"], cwd=repo_root, check=False)
        if merge_res.returncode != 0:
            err_text = (merge_res.stderr or merge_res.stdout).strip()
            first_line = err_text.splitlines()[0] if err_text else f"exit {merge_res.returncode}"
            print(f"::notice::Auto-merge not enabled on PR {pr_ref}: {first_line}")

    return pr_url, False


def check_main_guard(repo_root: Path, base_ref: str, head_ref: str) -> List[str]:
    diff_files = run_git(
        ["diff", "--name-only", "--diff-filter=ACMR", f"{base_ref}...{head_ref}"],
        cwd=repo_root,
    ).stdout.splitlines()
    errors: List[str] = []
    for path in diff_files:
        if any(path == pref or path.startswith(pref) for pref in channel_guard.OUT_OF_TREE_MAIN_PREFIXES):
            errors.append(
                f"out-of-tree path '{path}' cannot be promoted via general-audience main channel"
            )
    errors.extend(channel_guard.check_range_hygiene(repo_root, base_ref, head_ref))
    return errors


def _format_conflict_body(
    header: str,
    conflict_branch: str,
    base_branch: str,
    conflicts: List[str],
    source_sha: str,
) -> str:
    lines = [
        f"Summary: {header}",
        "",
        "```text",
        f"- Source commit: {source_sha[:12]}",
        f"- Target branch: {base_branch}",
        f"- Conflict branch: {conflict_branch}",
    ]
    if conflicts:
        lines.append("Conflicting files:")
        for path in conflicts:
            lines.append(f"- {path}")
    else:
        lines.append("Conflicting files: (unable to enumerate; inspect branch diff)")
    lines.extend([
        "```",
        "",
        "Relevant Issues: N/A",
        "",
        "Type of change: /kind cleanup",
        "",
        f"Test Plan: Resolve conflicts on `{conflict_branch}` against `{base_branch}` and run CI.",
    ])
    return "\n".join(lines)


def cmd_bootstrap(args: argparse.Namespace) -> int:
    repo_root = Path(args.repo_root).resolve()
    remote = args.remote
    mirror_branch = args.mirror_branch
    target_branch = args.target_branch
    dry_run = bool(args.dry_run)
    use_summary = bool(args.summary)
    seed_only = bool(args.seed_only)
    anchor_only = bool(args.anchor_only)

    if seed_only and anchor_only:
        print("error: --seed-only and --anchor-only are mutually exclusive", file=sys.stderr)
        return 2

    mirror_remote_ref = f"refs/remotes/{remote}/{mirror_branch}"
    target_remote_ref = f"refs/remotes/{remote}/{target_branch}"
    mirror_ref_to_anchor = mirror_remote_ref
    lines: List[str] = ["### Upstream Mirror Bootstrap", ""]

    if anchor_only:
        if not ref_exists(repo_root, mirror_remote_ref):
            lines.append(f"- **Anchor `{target_branch}`**: skipped (`{mirror_remote_ref}` not found)")
            emit_summary("\n".join(lines), use_summary)
            return 0
    elif ref_exists(repo_root, mirror_remote_ref):
        existing_sha = run_git(["rev-parse", mirror_remote_ref], cwd=repo_root).stdout.strip()
        lines.append(f"- **Mirror `{mirror_branch}`**: already exists at `{existing_sha[:12]}`")
    else:
        seed_rev = args.seed_rev
        seed_exists = run_git(
            ["cat-file", "-e", f"{seed_rev}^{{commit}}"],
            cwd=repo_root,
            check=False,
        ).returncode == 0
        if not seed_exists:
            fetch_ref = f"refs/heads/{args.upstream_branch}:refs/remotes/_upstream_seed/{args.upstream_branch}"
            run_git(["fetch", "--no-tags", args.upstream_url, fetch_ref], cwd=repo_root)

        full_rev = run_git(["rev-parse", f"{seed_rev}^{{commit}}"], cwd=repo_root).stdout.strip()
        trailer_rev = latest_git_origin_rev_id(repo_root, target_remote_ref)
        if trailer_rev is not None and not getattr(args, "allow_seed_rev_override", False):
            if not (full_rev.startswith(trailer_rev) or trailer_rev.startswith(full_rev)):
                print(
                    f"error: --seed-rev {full_rev} does not match latest GitOrigin-RevId "
                    f"{trailer_rev} on {target_remote_ref} (pass --allow-seed-rev-override to force)",
                    file=sys.stderr,
                )
                return 1
        tree_oid = run_git(["rev-parse", f"{full_rev}^{{tree}}"], cwd=repo_root).stdout.strip()
        commit_cmd = ["commit-tree"]
        if gpg_signing_enabled(repo_root):
            commit_cmd.append("-S")
        commit_msg = f"chore(upstream): seed {mirror_branch} mirror\n\nGitOrigin-RevId: {full_rev}"
        commit_cmd.extend([tree_oid, "-m", commit_msg])
        commit_oid = run_git(commit_cmd, cwd=repo_root).stdout.strip()
        lines.append(f"- **Mirror `{mirror_branch}`**: seeded orphan commit `{commit_oid[:12]}` from `{full_rev[:12]}`")
        if dry_run:
            run_git(["update-ref", "refs/heads/_dryrun_upstream_seed", commit_oid], cwd=repo_root)
            mirror_ref_to_anchor = commit_oid
            lines.append("- **Push**: skipped (`--dry-run`)")
        else:
            run_git(["push", remote, f"{commit_oid}:refs/heads/{mirror_branch}"], cwd=repo_root)
            run_git(["fetch", remote, mirror_branch], cwd=repo_root)
            mirror_ref_to_anchor = mirror_remote_ref

    if seed_only:
        emit_summary("\n".join(lines), use_summary)
        return 0

    if not ref_exists(repo_root, target_remote_ref):
        lines.append(f"- **Anchor `{target_branch}`**: skipped (`{target_remote_ref}` not found)")
        emit_summary("\n".join(lines), use_summary)
        return 0

    if is_ancestor(repo_root, mirror_ref_to_anchor, target_remote_ref):
        anchor_sha = run_git(["rev-parse", mirror_ref_to_anchor], cwd=repo_root).stdout.strip()
        lines.append(f"- **Merge-base**: `{anchor_sha[:12]}` is already an ancestor of `{target_branch}`")
        emit_summary("\n".join(lines), use_summary)
        return 0

    mirror_sha = run_git(["rev-parse", mirror_ref_to_anchor], cwd=repo_root).stdout.strip()
    mirror_short = mirror_sha[:12]
    run_git(["checkout", "--detach", target_remote_ref], cwd=repo_root)
    run_git(
        [
            "merge",
            "-s",
            "ours",
            "--allow-unrelated-histories",
            "--no-edit",
            "-m",
            f"chore(upstream): anchor {mirror_branch} merge-base at {mirror_short}",
            mirror_ref_to_anchor,
        ],
        cwd=repo_root,
    )
    diff_res = run_git(["diff", "--quiet", target_remote_ref, "HEAD"], cwd=repo_root, check=False)
    if diff_res.returncode != 0:
        print("error: -s ours anchor merge unexpectedly modified the tree", file=sys.stderr)
        return 1

    anchor_head = run_git(["rev-parse", "HEAD"], cwd=repo_root).stdout.strip()
    anchor_branch = "chore/anchor-upstream-main"
    target_sha_for_anchor = run_git(["rev-parse", f"{target_remote_ref}^{{commit}}"], cwd=repo_root).stdout.strip()
    reused_anchor = _reuse_existing_merge_head(
        repo_root, remote, anchor_branch, target_sha_for_anchor, mirror_sha, anchor_head
    )
    if reused_anchor:
        anchor_head = reused_anchor
    lines.append(
        f"- **Anchor commit**: `{anchor_head[:12]}` "
        f"(0 tree diff, merges `{mirror_short}` into `{target_branch}`)"
    )

    if dry_run:
        lines.append(f"- **Anchor PR**: skipped (`--dry-run`, branch would be `{anchor_branch}`)")
        emit_summary("\n".join(lines), use_summary)
        return 0

    if not reused_anchor:
        run_git(["push", "-f", remote, f"HEAD:refs/heads/{anchor_branch}"], cwd=repo_root)
    pr_body = "\n".join([
        f"Summary: Anchor `{mirror_branch}` (`{mirror_short}`) as merge-base of `{target_branch}` with 0 tree diff.",
        "",
        "Relevant Issues: N/A",
        "",
        "Type of change: /kind cleanup",
        "",
        "Test Plan: Verify `git diff origin/main HEAD` is empty and merge commit has 2 parents.",
    ])
    pr_url, used_issue = open_or_update_pr(
        repo_root,
        anchor_branch,
        target_branch,
        f"chore(upstream): anchor {mirror_branch} merge-base at {mirror_short}",
        pr_body,
        head_sha=anchor_head,
        changed_files=[],
        dispatch_ci=True,
        wait_for_ci=not bool(getattr(args, "no_wait_for_ci", False)),
        ci_timeout_sec=float(getattr(args, "ci_timeout_sec", DEFAULT_CI_TIMEOUT_SEC)),
        ci_poll_sec=float(getattr(args, "ci_poll_sec", 20.0)),
        remote=remote,
        dispatch_cascade_on_merge=True,
    )
    kind = "Issue" if used_issue else "PR"
    lines.append(f"- **Anchor {kind}**: {pr_url or anchor_branch}")
    emit_summary("\n".join(lines), use_summary)
    return 0


def cmd_merge_upstream(args: argparse.Namespace) -> int:
    repo_root = Path(args.repo_root).resolve()
    remote = args.remote
    mirror_ref = args.mirror_ref
    target_branch = args.target_branch
    dry_run = bool(args.dry_run)
    use_summary = bool(args.summary)

    target_remote_ref = f"refs/remotes/{remote}/{target_branch}"
    mirror_sha = run_git(["rev-parse", f"{mirror_ref}^{{commit}}"], cwd=repo_root).stdout.strip()
    target_sha = run_git(["rev-parse", f"{target_remote_ref}^{{commit}}"], cwd=repo_root).stdout.strip()
    mirror_short = mirror_sha[:12]

    if is_ancestor(repo_root, mirror_sha, target_sha):
        msg = f"No new upstream commits to merge ({mirror_short} already in {target_branch})."
        emit_summary(msg, use_summary)
        return 0

    run_git(["checkout", "--detach", target_sha], cwd=repo_root)
    merge_res = run_git(
        ["merge", "--no-commit", "--no-ff", mirror_sha],
        cwd=repo_root,
        check=False,
    )

    if merge_res.returncode != 0:
        conflict_out = run_git(
            ["diff", "--name-only", "--diff-filter=U"],
            cwd=repo_root,
            check=False,
        ).stdout.splitlines()
        conflicts = sorted(p for p in conflict_out if p.strip())
        run_git(["merge", "--abort"], cwd=repo_root, check=False)

        lines = [
            f"### Upstream Sync Conflict (`{mirror_short}` -> `{target_branch}`)",
            "",
            f"- **Conflicting files**: `{len(conflicts)}`",
        ]
        for path in conflicts:
            lines.append(f"  - `{path}`")

        if dry_run:
            lines.append("- **Action**: skipped (`--dry-run`)")
            emit_summary("\n".join(lines), use_summary)
            return 0

        conflict_branch = f"chore/upstream-conflict-{mirror_short}"
        run_git(["push", "-f", remote, f"{mirror_sha}:refs/heads/{conflict_branch}"], cwd=repo_root)
        title = f"chore(upstream): resolve merge conflict for {mirror_short} into {target_branch}"
        body = _format_conflict_body(
            f"Automated 3-way merge of `{mirror_ref}` (`{mirror_short}`) into `{target_branch}` hit conflicts.",
            conflict_branch,
            target_branch,
            conflicts,
            mirror_sha,
        )
        ref_url, used_issue = open_or_update_pr(
            repo_root,
            conflict_branch,
            target_branch,
            title,
            body,
            draft=True,
            label=CONFLICT_LABEL,
            auto_merge=False,
        )
        print(
            f"::warning::Upstream merge conflict for {mirror_short} ({len(conflicts)} file(s)); "
            f"tracked via {ref_url or conflict_branch}."
        )
        kind = "Issue" if used_issue else "Draft PR"
        lines.append(f"- **{kind}**: {ref_url or conflict_branch}")
        emit_summary("\n".join(lines), use_summary)
        return 0

    run_git(
        ["commit", "-m", f"chore(upstream): merge {DEFAULT_MIRROR_BRANCH} ({mirror_short}) into {target_branch}"],
        cwd=repo_root,
    )
    changed_files = [
        p for p in run_git(["diff", "--name-only", target_sha, "HEAD"], cwd=repo_root).stdout.splitlines() if p
    ]
    guard_errors = check_main_guard(repo_root, target_sha, "HEAD")
    if guard_errors:
        lines = [
            f"### Upstream Sync Guard Failure (`{mirror_short}` -> `{target_branch}`)",
            "",
        ]
        for err in guard_errors:
            lines.append(f"- Error: {err}")
            print(f"error: {err}", file=sys.stderr)
        if not dry_run:
            upsert_issue(
                repo_root,
                f"chore(upstream): guard failure for {mirror_short} into {target_branch}",
                "\n".join(lines),
                label=CONFLICT_LABEL,
            )
        emit_summary("\n".join(lines), use_summary)
        return 1

    lines = [
        f"### Upstream Sync Clean Merge (`{mirror_short}` -> `{target_branch}`)",
        "",
        f"- **Changed files**: `{len(changed_files)}`",
    ]
    if dry_run:
        lines.append("- **Action**: skipped push/PR (`--dry-run`)")
        emit_summary("\n".join(lines), use_summary)
        return 0

    sync_branch = f"chore/upstream-sync-{mirror_short}"
    merge_head = run_git(["rev-parse", "HEAD"], cwd=repo_root).stdout.strip()
    reused_sync = _reuse_existing_merge_head(
        repo_root, remote, sync_branch, target_sha, mirror_sha, merge_head
    )
    if reused_sync:
        merge_head = reused_sync
    else:
        run_git(["push", "-f", remote, f"HEAD:refs/heads/{sync_branch}"], cwd=repo_root)
    pr_title = f"chore(upstream): merge {DEFAULT_MIRROR_BRANCH} ({mirror_short}) into {target_branch}"
    pr_body = "\n".join([
        f"Summary: Automated 3-way merge of `{mirror_ref}` (`{mirror_short}`) into `{target_branch}`.",
        "",
        "```text",
        f"- Changed files: {len(changed_files)}",
        "```",
        "",
        "Relevant Issues: N/A",
        "",
        "Type of change: /kind cleanup",
        "",
        "Test Plan: Verify CI passes and await review approval before merge.",
    ])
    pr_url, used_issue = open_or_update_pr(
        repo_root,
        sync_branch,
        target_branch,
        pr_title,
        pr_body,
        head_sha=merge_head,
        changed_files=changed_files,
        dispatch_ci=True,
        wait_for_ci=not bool(getattr(args, "no_wait_for_ci", False)),
        ci_timeout_sec=float(getattr(args, "ci_timeout_sec", DEFAULT_CI_TIMEOUT_SEC)),
        ci_poll_sec=float(getattr(args, "ci_poll_sec", 20.0)),
        remote=remote,
        dispatch_cascade_on_merge=True,
    )
    kind = "Issue" if used_issue else "PR"
    lines.append(f"- **{kind}**: {pr_url or sync_branch}")
    emit_summary("\n".join(lines), use_summary)
    return 0


def _cherry_unique_count(repo_root: Path, src_sha: str, dst_sha: str) -> int:
    res = run_git(["cherry", src_sha, dst_sha], cwd=repo_root, check=False)
    if res.returncode != 0:
        return 1
    return sum(1 for line in res.stdout.splitlines() if line.startswith("+"))


def _commit_timestamp(repo_root: Path, sha: str) -> int:
    return int(run_git(["show", "-s", "--format=%ct", sha], cwd=repo_root).stdout.strip())


def cmd_cascade(args: argparse.Namespace) -> int:
    repo_root = Path(args.repo_root).resolve()
    remote = args.remote
    dry_run = bool(args.dry_run)
    use_summary = bool(args.summary)
    seed_missing = bool(args.seed_missing)

    pairs = [
        (f"{remote}/{DEFAULT_TARGET_BRANCH}", DEFAULT_CHANNEL_BETA),
        (f"{remote}/{DEFAULT_CHANNEL_BETA}", DEFAULT_CHANNEL_ALPHA),
    ]
    rows: List[str] = [
        "### Channel Cascade Summary",
        "",
        "| Channel Branch | Result | Status |",
        "| --- | --- | --- |",
    ]

    for idx, (src_ref, dst_branch) in enumerate(pairs):
        if idx == 1 and not dry_run:
            run_git(["fetch", remote, DEFAULT_CHANNEL_BETA], cwd=repo_root, check=False)
        dst_remote_ref = f"refs/remotes/{remote}/{dst_branch}"
        if not ref_exists(repo_root, dst_remote_ref):
            if seed_missing and ref_exists(repo_root, src_ref):
                src_sha = run_git(["rev-parse", src_ref], cwd=repo_root).stdout.strip()
                if not dry_run:
                    run_git(["push", remote, f"{src_sha}:refs/heads/{dst_branch}"], cwd=repo_root)
                rows.append(f"| `{dst_branch}` | `{src_sha[:12]}` | seeded |")
            else:
                rows.append(f"| `{dst_branch}` | _not initialized_ | skipped |")
            continue

        if not ref_exists(repo_root, src_ref):
            rows.append(f"| `{dst_branch}` | _source missing_ | skipped |")
            continue

        if is_ancestor(repo_root, src_ref, dst_remote_ref):
            cur_sha = run_git(["rev-parse", "--short=12", dst_remote_ref], cwd=repo_root).stdout.strip()
            rows.append(f"| `{dst_branch}` | `{cur_sha}` | already up to date |")
            continue

        old_sha = run_git(["rev-parse", dst_remote_ref], cwd=repo_root).stdout.strip()
        dst_ts = _commit_timestamp(repo_root, old_sha)
        src_sha = run_git(["rev-parse", src_ref], cwd=repo_root).stdout.strip()
        src_ts = _commit_timestamp(repo_root, src_sha)
        src_short_name = src_ref.split("/", 1)[1] if "/" in src_ref else src_ref

        run_git(["checkout", "-B", dst_branch, old_sha], cwd=repo_root)
        merge_res = run_git(
            [
                "merge",
                "--no-edit",
                "-m",
                f"chore(channel): cascade {src_short_name} into {dst_branch}",
                src_sha,
            ],
            cwd=repo_root,
            check=False,
        )
        if merge_res.returncode == 0:
            new_sha = run_git(["rev-parse", "--short=12", "HEAD"], cwd=repo_root).stdout.strip()
            if not dry_run:
                run_git(["push", remote, f"HEAD:refs/heads/{dst_branch}"], cwd=repo_root)
                status = "merged cleanly"
            else:
                status = "would merge cleanly (dry-run)"
            rows.append(f"| `{dst_branch}` | `{new_sha}` | {status} |")
            continue

        conflict_out = run_git(
            ["diff", "--name-only", "--diff-filter=U"],
            cwd=repo_root,
            check=False,
        ).stdout.splitlines()
        conflicts = sorted(p for p in conflict_out if p.strip())
        run_git(["merge", "--abort"], cwd=repo_root, check=False)

        unique_plus = _cherry_unique_count(repo_root, src_sha, old_sha)
        if unique_plus == 0 and dst_ts <= src_ts:
            print(
                f"Resetting {dst_branch} from squash-equivalent old tip "
                f"{old_sha} (ts={dst_ts}) -> {src_sha} (ts={src_ts})"
            )
            if not dry_run:
                lease = f"--force-with-lease=refs/heads/{dst_branch}:{old_sha}"
                run_git(["push", lease, remote, f"{src_sha}:refs/heads/{dst_branch}"], cwd=repo_root)
                status = f"reset squash-equivalent (`{old_sha[:12]}` -> `{src_sha[:12]}`)"
            else:
                status = f"would reset squash-equivalent (`{old_sha[:12]}` -> `{src_sha[:12]}`)"
            rows.append(f"| `{dst_branch}` | `{src_sha[:12]}` | {status} |")
            continue

        dst_slug = dst_branch.replace("/", "-")
        conflict_branch = f"chore/cascade-to-{dst_slug}-{src_sha[:8]}"
        if dry_run:
            rows.append(f"| `{dst_branch}` | conflict | would open conflict PR `{conflict_branch}` |")
            continue

        run_git(["push", "-f", remote, f"{src_sha}:refs/heads/{conflict_branch}"], cwd=repo_root)
        title = f"chore(channel): resolve cascade conflict into {dst_branch}"
        body = _format_conflict_body(
            f"Automated channel cascade hit a conflict merging `{src_short_name}` into `{dst_branch}`.",
            conflict_branch,
            dst_branch,
            conflicts,
            src_sha,
        )
        ref_url, used_issue = open_or_update_pr(
            repo_root,
            conflict_branch,
            dst_branch,
            title,
            body,
            draft=True,
            label=CONFLICT_LABEL,
            auto_merge=False,
        )
        print(
            f"::warning::Cascade conflict into {dst_branch} ({len(conflicts)} file(s)); "
            f"tracked via {ref_url or conflict_branch}."
        )
        kind = "issue" if used_issue else "draft PR"
        rows.append(f"| `{dst_branch}` | conflict | opened {kind} `{ref_url or conflict_branch}` |")

    emit_summary("\n".join(rows), use_summary)
    return 0


def cmd_promote_main(args: argparse.Namespace) -> int:
    repo_root = Path(args.repo_root).resolve()
    remote = args.remote
    source_ref = args.source_ref
    target_branch = args.target_branch
    dry_run = bool(args.dry_run)
    use_summary = bool(args.summary)

    target_remote_ref = f"refs/remotes/{remote}/{target_branch}"
    src_sha = run_git(["rev-parse", f"{source_ref}^{{commit}}"], cwd=repo_root).stdout.strip()
    src_short = src_sha[:12]

    guard_errors = check_main_guard(repo_root, target_remote_ref, src_sha)
    if guard_errors:
        for err in guard_errors:
            print(f"error: {err}", file=sys.stderr)
        return 1

    if is_ancestor(repo_root, src_sha, target_remote_ref):
        emit_summary(f"Already in {target_branch} ({src_short}).", use_summary)
        return 0

    run_git(["checkout", "--detach", target_remote_ref], cwd=repo_root)
    merge_res = run_git(
        [
            "merge",
            "--no-ff",
            "--no-edit",
            "-m",
            f"chore(main): promote {source_ref} ({src_short}) into {target_branch}",
            src_sha,
        ],
        cwd=repo_root,
        check=False,
    )
    if merge_res.returncode != 0:
        conflict_out = run_git(
            ["diff", "--name-only", "--diff-filter=U"],
            cwd=repo_root,
            check=False,
        ).stdout.splitlines()
        conflicts = sorted(p for p in conflict_out if p.strip())
        run_git(["merge", "--abort"], cwd=repo_root, check=False)
        conflict_branch = f"chore/promote-main-conflict-{src_sha[:8]}"
        if dry_run:
            emit_summary(
                f"Promotion conflict simulating `{source_ref}` (`{src_short}`) -> `{target_branch}` "
                f"({len(conflicts)} file(s)).",
                use_summary,
            )
            return 0
        run_git(["push", "-f", remote, f"{src_sha}:refs/heads/{conflict_branch}"], cwd=repo_root)
        title = f"chore(main): resolve promotion conflict for {src_short} into {target_branch}"
        body = _format_conflict_body(
            f"Promoting `{source_ref}` (`{src_short}`) into `{target_branch}` hit merge conflicts.",
            conflict_branch,
            target_branch,
            conflicts,
            src_sha,
        )
        ref_url, used_issue = open_or_update_pr(
            repo_root,
            conflict_branch,
            target_branch,
            title,
            body,
            draft=True,
            label=CONFLICT_LABEL,
            auto_merge=False,
        )
        print(
            f"::warning::Promotion conflict for {src_short} ({len(conflicts)} file(s)); "
            f"tracked via {ref_url or conflict_branch}."
        )
        kind = "Issue" if used_issue else "Draft PR"
        emit_summary(f"Opened {kind}: {ref_url or conflict_branch}", use_summary)
        return 0

    sim_sha = run_git(["rev-parse", "HEAD"], cwd=repo_root).stdout.strip()
    if dry_run:
        emit_summary(
            f"[dry-run] Simulated merge `{sim_sha[:12]}` for `{source_ref}` (`{src_short}`) -> `{target_branch}`.",
            use_summary,
        )
        return 0

    promo_branch = f"chore/promote-main-{src_sha[:8]}"
    target_sha_for_promo = run_git(["rev-parse", f"{target_remote_ref}^{{commit}}"], cwd=repo_root).stdout.strip()
    changed_files = [
        p
        for p in run_git(["diff", "--name-only", target_remote_ref, sim_sha], cwd=repo_root).stdout.splitlines()
        if p
    ]
    reused_promo = _reuse_existing_merge_head(
        repo_root, remote, promo_branch, target_sha_for_promo, src_sha, sim_sha
    )
    if reused_promo:
        sim_sha = reused_promo
    else:
        run_git(["push", "-f", remote, f"HEAD:refs/heads/{promo_branch}"], cwd=repo_root)
    pr_title = f"chore(main): promote {source_ref} ({src_short}) into {target_branch}"
    pr_body = "\n".join([
        f"Summary: Promote verified changes from `{source_ref}` (`{src_short}`) into `{target_branch}`.",
        "",
        "Relevant Issues: N/A",
        "",
        "Type of change: /kind cleanup",
        "",
        "Test Plan: Verify CI passes and await review approval before merge.",
    ])
    pr_url, used_issue = open_or_update_pr(
        repo_root,
        promo_branch,
        target_branch,
        pr_title,
        pr_body,
        head_sha=sim_sha,
        changed_files=changed_files,
        dispatch_ci=True,
        wait_for_ci=not bool(getattr(args, "no_wait_for_ci", False)),
        ci_timeout_sec=float(getattr(args, "ci_timeout_sec", DEFAULT_CI_TIMEOUT_SEC)),
        ci_poll_sec=float(getattr(args, "ci_poll_sec", 20.0)),
        remote=remote,
        dispatch_cascade_on_merge=True,
    )
    kind = "Issue" if used_issue else "PR"
    lines = [
        f"### Main Promotion {kind} Opened",
        "",
        f"- **Promotion branch**: `{promo_branch}` (`{sim_sha[:12]}`)",
        f"- **{kind}**: {pr_url or promo_branch}",
    ]
    emit_summary("\n".join(lines), use_summary)
    return 0


def cmd_resolve_bazel_targets(args: argparse.Namespace) -> int:
    repo_root = Path(args.repo_root).resolve()
    targets = resolve_bazel_test_targets(
        repo_root,
        base_ref=args.base_ref,
        head_ref=args.head_ref,
        max_targets=args.max_targets,
    )
    print(" ".join(targets))
    return 0


def _add_common_subparser_args(parser: argparse.ArgumentParser, default_repo_root: str) -> None:
    parser.add_argument(
        "--repo-root",
        default=argparse.SUPPRESS,
        help=f"Repository root (default: {default_repo_root})",
    )
    parser.add_argument("--remote", default=argparse.SUPPRESS, help="Git remote name (default: origin)")
    parser.add_argument("--dry-run", action="store_true", default=argparse.SUPPRESS)
    parser.add_argument("--summary", action="store_true", default=argparse.SUPPRESS)
    parser.add_argument("--no-wait-for-ci", action="store_true", default=argparse.SUPPRESS)
    parser.add_argument("--ci-timeout-sec", type=float, default=argparse.SUPPRESS)
    parser.add_argument("--ci-poll-sec", type=float, default=argparse.SUPPRESS)


def build_parser() -> argparse.ArgumentParser:
    resolved = Path(__file__).resolve()
    default_repo_root = str(resolved.parents[3] if len(resolved.parents) > 3 else resolved.parent)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-root", default=default_repo_root, help="Repository root")
    parser.add_argument("--remote", default="origin", help="Git remote name")
    parser.add_argument("--dry-run", action="store_true", default=False)
    parser.add_argument("--summary", action="store_true", default=False)
    parser.add_argument("--no-wait-for-ci", action="store_true", default=False)
    parser.add_argument("--ci-timeout-sec", type=float, default=DEFAULT_CI_TIMEOUT_SEC)
    parser.add_argument("--ci-poll-sec", type=float, default=20.0)
    sub = parser.add_subparsers(dest="command", required=True)

    p_boot = sub.add_parser("bootstrap", help="Seed orphan upstream/main mirror and anchor merge-base on main")
    _add_common_subparser_args(p_boot, default_repo_root)
    p_boot.add_argument("--upstream-url", default=DEFAULT_UPSTREAM_URL)
    p_boot.add_argument("--upstream-branch", default=DEFAULT_UPSTREAM_BRANCH)
    p_boot.add_argument("--seed-rev", default=DEFAULT_SEED_REV)
    p_boot.add_argument("--mirror-branch", default=DEFAULT_MIRROR_BRANCH)
    p_boot.add_argument("--target-branch", default=DEFAULT_TARGET_BRANCH)
    p_boot.add_argument("--seed-only", action="store_true", default=False)
    p_boot.add_argument("--anchor-only", action="store_true", default=False)
    p_boot.add_argument("--allow-seed-rev-override", action="store_true", default=False)
    p_boot.set_defaults(func=cmd_bootstrap)

    p_merge = sub.add_parser("merge-upstream", help="3-way merge upstream mirror into target branch via PR")
    _add_common_subparser_args(p_merge, default_repo_root)
    p_merge.add_argument("--mirror-ref", default="origin/upstream/main")
    p_merge.add_argument("--target-branch", default=DEFAULT_TARGET_BRANCH)
    p_merge.set_defaults(func=cmd_merge_upstream)

    p_casc = sub.add_parser("cascade", help="Cascade main -> channel/beta -> channel/alpha")
    _add_common_subparser_args(p_casc, default_repo_root)
    p_casc.add_argument("--seed-missing", action="store_true", default=False)
    p_casc.set_defaults(func=cmd_cascade)

    p_prom = sub.add_parser("promote-main", help="Promote a verified channel branch into main via PR")
    _add_common_subparser_args(p_prom, default_repo_root)
    p_prom.add_argument("--source-ref", default="origin/channel/beta")
    p_prom.add_argument("--target-branch", default=DEFAULT_TARGET_BRANCH)
    p_prom.set_defaults(func=cmd_promote_main)

    p_rbt = sub.add_parser(
        "resolve-bazel-targets",
        help="Resolve Bazel test targets via rdeps for changed files",
    )
    _add_common_subparser_args(p_rbt, default_repo_root)
    p_rbt.add_argument("--base-ref", default="origin/main")
    p_rbt.add_argument("--head-ref", default="HEAD")
    p_rbt.add_argument("--max-targets", type=int, default=DEFAULT_MAX_DERIVED_TESTS)
    p_rbt.set_defaults(func=cmd_resolve_bazel_targets)

    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
