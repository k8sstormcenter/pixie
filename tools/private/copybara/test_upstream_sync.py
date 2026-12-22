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
"""Unit tests for upstream_sync.py using local temporary git repositories."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from typing import Any, Dict, List, Mapping, Optional, Sequence, Tuple
import unittest
from unittest import mock

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import upstream_sync  # noqa: E402


def _git(args: List[str], cwd: Path, env: Optional[Dict[str, str]] = None) -> str:
    res = subprocess.run(
        ["git", *args],
        cwd=str(cwd),
        env=env,
        text=True,
        capture_output=True,
        check=True,
    )
    return res.stdout.strip()


def _commit_env(ts: int) -> Dict[str, str]:
    env = dict(os.environ)
    env["GIT_AUTHOR_DATE"] = f"{ts} +0000"
    env["GIT_COMMITTER_DATE"] = f"{ts} +0000"
    return env


def _lint_pr_body_python(body: str) -> Optional[str]:
    if not body:
        return "No PR body found"

    text = body.replace("\r", "")
    # Remove <details>...</details> blocks.
    no_details: List[str] = []
    in_details = False
    for line in text.splitlines():
        if "<details>" in line:
            in_details = True
        if not in_details:
            no_details.append(line)
        if "</details>" in line and in_details:
            in_details = False

    # Remove lines inside ```...``` code blocks (keeping fence lines).
    filtered: List[str] = []
    in_fence = False
    for line in no_details:
        if "```" in line:
            filtered.append(line)
            in_fence = not in_fence
            continue
        if not in_fence:
            filtered.append(line)

    if not any(re.match(r"^Summary: .+", line) for line in filtered):
        return "PR description must include Summary: <summary>"
    if not any(re.match(r"^Test Plan: .+", line) for line in filtered):
        return "PR description must include Test Plan: <test plan>"
    if not any(re.match(r"^Type of change: /kind \w+", line) for line in filtered):
        return "PR description must include Type of change: /kind <change_kind>"

    for line in filtered:
        if line and re.match(r"^\s", line):
            return f"Line begins with whitespace: {line!r}"
    for line in filtered:
        if re.search(r"\s$", line):
            return f"Line ends with whitespace: {line!r}"

    key_re = re.compile(r"^[a-zA-Z ]+:")
    for idx, line in enumerate(filtered):
        if key_re.match(line):
            if "Changelog Message:" not in line and re.match(r"^[a-zA-Z ]+:\s*$", line):
                return f"Key clause missing text: {line!r}"
            if idx > 0 and filtered[idx - 1] != "" and not key_re.match(filtered[idx - 1]):
                return f"Key clause missing preceding empty line: {line!r}"
    return None


class FakeGh:
    def __init__(
        self,
        fail_pr_create_msg: Optional[str] = None,
        ci_conclusion: str = "success",
        run_status: str = "completed",
        review_decision: Optional[str] = "",
        latest_reviews: Optional[Sequence[Mapping[str, Any]]] = None,
        fail_workflow_dispatch: bool = False,
        expected_head_sha: Optional[str] = None,
    ) -> None:
        self.calls: List[List[str]] = []
        self.fail_pr_create_msg = fail_pr_create_msg
        self.ci_conclusion = ci_conclusion
        self.run_status = run_status
        self.review_decision = review_decision
        if latest_reviews is None:
            self.latest_reviews: List[Dict[str, Any]] = [
                {"user": {"login": "maintainer", "type": "User"}, "state": "APPROVED"}
            ]
        else:
            self.latest_reviews = [dict(r) for r in latest_reviews]
        self.fail_workflow_dispatch = fail_workflow_dispatch
        self.expected_head_sha = expected_head_sha
        self.open_issues: List[Dict[str, object]] = []
        self.open_prs: List[Dict[str, object]] = []
        self.dispatched_workflows: List[str] = []
        self._last_head_sha: str = ""

    def __call__(
        self,
        args: List[str],
        cwd: Path,
        check: bool = False,
    ) -> subprocess.CompletedProcess[str]:
        self.calls.append(list(args))
        if args[:2] == ["label", "create"]:
            return subprocess.CompletedProcess(args, 0, "", "")
        if args[:2] == ["pr", "list"]:
            return subprocess.CompletedProcess(args, 0, json.dumps(self.open_prs), "")
        if args[:2] == ["pr", "create"]:
            if self.fail_pr_create_msg is not None:
                return subprocess.CompletedProcess(args, 1, "", self.fail_pr_create_msg)
            url = f"https://example.test/pull/{len(self.open_prs) + 1}"
            self.open_prs.append({"number": len(self.open_prs) + 1, "url": url})
            return subprocess.CompletedProcess(args, 0, url + "\n", "")
        if args[:2] == ["pr", "edit"]:
            return subprocess.CompletedProcess(args, 0, "", "")
        if args[:2] == ["pr", "view"]:
            pr_ref = args[2]
            if pr_ref.isdigit():
                pr_num = int(pr_ref)
            else:
                match = re.search(r"/pull/(\d+)$", pr_ref)
                pr_num = int(match.group(1)) if match else 1
            head_oid = self.expected_head_sha or self._last_head_sha
            payload = {
                "number": pr_num,
                "state": "OPEN",
                "isDraft": False,
                "reviewDecision": self.review_decision,
                "headRefOid": head_oid,
            }
            return subprocess.CompletedProcess(args, 0, json.dumps(payload), "")
        if args[:2] == ["pr", "merge"]:
            return subprocess.CompletedProcess(args, 0, "", "")
        if args[:2] == ["workflow", "run"]:
            if self.fail_workflow_dispatch:
                return subprocess.CompletedProcess(args, 1, "", "workflow dispatch failed")
            if len(args) >= 3:
                self.dispatched_workflows.append(args[2])
            return subprocess.CompletedProcess(args, 0, "", "")
        if args[:1] == ["api"] and len(args) >= 2:
            endpoint = args[-1]
            if "/actions/runs?" in endpoint:
                sha_match = re.search(r"head_sha=([0-9a-fA-F]+)", endpoint)
                if sha_match:
                    self._last_head_sha = sha_match.group(1)
                runs = [
                    {
                        "path": f".github/workflows/{wf}",
                        "status": self.run_status,
                        "conclusion": self.ci_conclusion if self.run_status == "completed" else None,
                        "created_at": "2099-01-01T00:00:00Z",
                    }
                    for wf in self.dispatched_workflows
                ]
                return subprocess.CompletedProcess(args, 0, json.dumps({"workflow_runs": runs}), "")
            if "/check-runs?" in endpoint:
                checks = [
                    {
                        "name": "ci",
                        "status": "completed",
                        "conclusion": self.ci_conclusion,
                    }
                ]
                return subprocess.CompletedProcess(args, 0, json.dumps({"check_runs": checks}), "")
            if "/pulls/" in endpoint and "/reviews" in endpoint:
                head_oid = self.expected_head_sha or self._last_head_sha
                rendered_reviews: List[Dict[str, Any]] = []
                for r in self.latest_reviews:
                    entry = dict(r)
                    if "commit_id" not in entry and "commit" not in entry:
                        entry["commit_id"] = head_oid
                    rendered_reviews.append(entry)
                if len(rendered_reviews) > 1:
                    # Simulate multi-page gh api --paginate concatenated JSON arrays (gh < 2.48).
                    concat = "".join(json.dumps([item]) + "\n" for item in rendered_reviews)
                    return subprocess.CompletedProcess(args, 0, concat, "")
                return subprocess.CompletedProcess(args, 0, json.dumps(rendered_reviews), "")
            return subprocess.CompletedProcess(args, 0, "{}", "")
        if args[:2] == ["issue", "list"]:
            return subprocess.CompletedProcess(args, 0, json.dumps(self.open_issues), "")
        if args[:2] == ["issue", "create"]:
            title = args[args.index("--title") + 1]
            url = f"https://example.test/issues/{len(self.open_issues) + 1}"
            self.open_issues.append({"number": len(self.open_issues) + 1, "title": title, "url": url})
            return subprocess.CompletedProcess(args, 0, url + "\n", "")
        if args[:2] == ["issue", "edit"]:
            return subprocess.CompletedProcess(args, 0, "", "")
        return subprocess.CompletedProcess(args, 0, "", "")


class UpstreamSyncTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.base = Path(self.tmp.name)
        self.origin = self.base / "origin.git"
        self.upstream = self.base / "upstream.git"
        self.work = self.base / "work"
        _git(["init", "--bare", str(self.origin)], self.base)
        _git(["init", "--bare", str(self.upstream)], self.base)

        # Build upstream seed repo with 2 commits.
        uwork = self.base / "uwork"
        _git(["clone", str(self.upstream), str(uwork)], self.base)
        _git(["config", "user.name", "Tester"], uwork)
        _git(["config", "user.email", "tester@example.com"], uwork)
        (uwork / "shared.txt").write_text("\n".join(f"line {i}" for i in range(1, 21)) + "\n", encoding="utf-8")
        _git(["add", "shared.txt"], uwork)
        _git(["commit", "-m", "upstream base"], uwork, env=_commit_env(1700000100))
        self.seed_sha = _git(["rev-parse", "HEAD"], uwork)
        _git(["push", "origin", "HEAD:refs/heads/main"], uwork)

        # Clone into fork work repo and push main.
        _git(["clone", str(self.origin), str(self.work)], self.base)
        _git(["config", "user.name", "Tester"], self.work)
        _git(["config", "user.email", "tester@example.com"], self.work)
        (self.work / "shared.txt").write_text("\n".join(f"line {i}" for i in range(1, 21)) + "\n", encoding="utf-8")
        (self.work / "fork_only.txt").write_text("fork\n", encoding="utf-8")
        _git(["add", "shared.txt", "fork_only.txt"], self.work)
        _git(["commit", "-m", "fork initial"], self.work, env=_commit_env(1700000200))
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)
        self.uwork = uwork

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _run_bootstrap(self, gh: FakeGh, extra_args: Optional[List[str]] = None) -> int:
        parser = upstream_sync.build_parser()
        argv = [
            "--repo-root",
            str(self.work),
            "--ci-poll-sec",
            "0",
            "bootstrap",
            "--upstream-url",
            str(self.upstream),
            "--seed-rev",
            self.seed_sha,
        ]
        if extra_args:
            argv.extend(extra_args)
        args = parser.parse_args(argv)
        with mock.patch.dict(
            os.environ,
            {
                "GITHUB_REPOSITORY": "k8sstormcenter/pixie",
                "UPSTREAM_SYNC_APPROVERS": "maintainer",
            },
        ):
            with mock.patch.object(upstream_sync, "run_gh", gh):
                return upstream_sync.cmd_bootstrap(args)

    def test_bootstrap_creates_orphan_mirror_and_zero_diff_anchor(self) -> None:
        gh = FakeGh()
        rc = self._run_bootstrap(gh)
        self.assertEqual(rc, 0)

        _git(["fetch", "origin"], self.work)
        mirror_sha = _git(["rev-parse", "origin/upstream/main"], self.work)
        # Orphan commit has 0 parents.
        parents = _git(["rev-list", "--parents", "-n", "1", mirror_sha], self.work).split()
        self.assertEqual(len(parents), 1)
        # Identical tree SHA to seed revision.
        seed_tree = _git(["rev-parse", f"{self.seed_sha}^{{tree}}"], self.uwork)
        mirror_tree = _git(["rev-parse", f"{mirror_sha}^{{tree}}"], self.work)
        self.assertEqual(mirror_tree, seed_tree)
        # Trailer present.
        msg = _git(["log", "-1", "--format=%B", mirror_sha], self.work)
        self.assertIn(f"GitOrigin-RevId: {self.seed_sha}", msg)

        # Anchor branch has 2 parents, 0 tree diff vs origin/main, merge-base == mirror_sha.
        anchor_sha = _git(["rev-parse", "origin/chore/anchor-upstream-main"], self.work)
        anchor_parents = _git(["rev-list", "--parents", "-n", "1", anchor_sha], self.work).split()
        self.assertEqual(len(anchor_parents), 3)
        diff = _git(["diff", "--name-only", "origin/main", anchor_sha], self.work)
        self.assertEqual(diff, "")
        self.assertEqual(_git(["merge-base", anchor_sha, mirror_sha], self.work), mirror_sha)
        self.assertTrue(any(c[:2] == ["pr", "merge"] and "--merge" in c and "--auto" not in c for c in gh.calls))

    def test_merge_upstream_clean_three_way_merge(self) -> None:
        gh = FakeGh()
        self.assertEqual(self._run_bootstrap(gh), 0)
        _git(["fetch", "origin"], self.work)
        # Simulate merging anchor PR into main.
        _git(["push", "origin", "origin/chore/anchor-upstream-main:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        # Fork edits line 20.
        lines = (self.work / "shared.txt").read_text(encoding="utf-8").splitlines()
        lines[19] = "line 20 fork-edit"
        (self.work / "shared.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
        _git(["checkout", "-B", "main", "origin/main"], self.work)
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "fork edit bottom"], self.work, env=_commit_env(1700000300))
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)

        # Upstream edits line 1.
        mirror_parent = _git(["rev-parse", "origin/upstream/main"], self.work)
        _git(["fetch", str(self.origin), "refs/heads/upstream/main:refs/heads/um"], self.work)
        _git(["checkout", "um"], self.work)
        ulines = (self.work / "shared.txt").read_text(encoding="utf-8").splitlines()
        ulines[0] = "line 1 upstream-edit"
        (self.work / "shared.txt").write_text("\n".join(ulines) + "\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "upstream edit top"], self.work, env=_commit_env(1700000400))
        new_mirror = _git(["rev-parse", "HEAD"], self.work)
        self.assertNotEqual(new_mirror, mirror_parent)
        _git(["push", "origin", "HEAD:refs/heads/upstream/main"], self.work)
        _git(["fetch", "origin"], self.work)

        gh2 = FakeGh()
        parser = upstream_sync.build_parser()
        args = parser.parse_args(["--repo-root", str(self.work), "--ci-poll-sec", "0", "merge-upstream"])
        with mock.patch.dict(
            os.environ,
            {
                "GITHUB_REPOSITORY": "k8sstormcenter/pixie",
                "UPSTREAM_SYNC_APPROVERS": "maintainer",
            },
        ):
            with mock.patch.object(upstream_sync, "run_gh", gh2):
                rc = upstream_sync.cmd_merge_upstream(args)
        self.assertEqual(rc, 0)

        sync_branch = f"origin/chore/upstream-sync-{new_mirror[:12]}"
        _git(["fetch", "origin"], self.work)
        merged_content = _git(["show", f"{sync_branch}:shared.txt"], self.work)
        self.assertIn("line 1 upstream-edit", merged_content)
        self.assertIn("line 20 fork-edit", merged_content)
        self.assertTrue(any(c[:2] == ["pr", "merge"] and "--merge" in c and "--auto" not in c for c in gh2.calls))

    def test_merge_upstream_conflict_draft_pr_and_issue_fallback(self) -> None:
        gh = FakeGh()
        self.assertEqual(self._run_bootstrap(gh), 0)
        _git(["fetch", "origin"], self.work)
        _git(["push", "origin", "origin/chore/anchor-upstream-main:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        # Both fork and upstream edit line 1 differently.
        _git(["checkout", "-B", "main", "origin/main"], self.work)
        lines = (self.work / "shared.txt").read_text(encoding="utf-8").splitlines()
        lines[0] = "line 1 fork-conflict"
        (self.work / "shared.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "fork conflict edit"], self.work, env=_commit_env(1700000300))
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)

        _git(["fetch", str(self.origin), "refs/heads/upstream/main:refs/heads/um"], self.work)
        _git(["checkout", "um"], self.work)
        ulines = (self.work / "shared.txt").read_text(encoding="utf-8").splitlines()
        ulines[0] = "line 1 upstream-conflict"
        (self.work / "shared.txt").write_text("\n".join(ulines) + "\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "upstream conflict edit"], self.work, env=_commit_env(1700000400))
        new_mirror = _git(["rev-parse", "HEAD"], self.work)
        _git(["push", "origin", "HEAD:refs/heads/upstream/main"], self.work)
        _git(["fetch", "origin"], self.work)

        # Case 1: Draft PR creation succeeds.
        gh_draft = FakeGh()
        parser = upstream_sync.build_parser()
        args = parser.parse_args(["--repo-root", str(self.work), "merge-upstream"])
        with mock.patch.object(upstream_sync, "run_gh", gh_draft):
            rc = upstream_sync.cmd_merge_upstream(args)
        self.assertEqual(rc, 0)
        _git(["fetch", "origin"], self.work)
        self.assertEqual(
            _git(["rev-parse", f"origin/chore/upstream-conflict-{new_mirror[:12]}"], self.work),
            new_mirror,
        )
        pr_creates = [c for c in gh_draft.calls if c[:2] == ["pr", "create"]]
        self.assertEqual(len(pr_creates), 1)
        self.assertIn("--draft", pr_creates[0])
        self.assertIn("upstream-conflict", pr_creates[0])

        # Case 2: Actions PR creation disabled -> deduplicated Issue fallback.
        gh_issue = FakeGh(
            fail_pr_create_msg="GitHub Actions is not permitted to create or approve pull requests"
        )
        with mock.patch.object(upstream_sync, "run_gh", gh_issue):
            self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)
            self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)
        issue_creates = [c for c in gh_issue.calls if c[:2] == ["issue", "create"]]
        self.assertEqual(len(issue_creates), 1)
        self.assertIn("upstream-conflict", issue_creates[0])

    def test_cascade_fast_forward_and_squash_reset_guards(self) -> None:
        # Clean fast-forward: beta at initial main, main advances.
        _git(["checkout", "-B", "channel/beta", "origin/main"], self.work)
        _git(["push", "origin", "HEAD:refs/heads/channel/beta"], self.work)
        _git(["checkout", "-B", "main", "origin/main"], self.work)
        (self.work / "feat.txt").write_text("hello\n", encoding="utf-8")
        _git(["add", "feat.txt"], self.work)
        _git(["commit", "-m", "main advance"], self.work, env=_commit_env(1700000300))
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        gh = FakeGh()
        parser = upstream_sync.build_parser()
        args = parser.parse_args(["--repo-root", str(self.work), "cascade"])
        with mock.patch.object(upstream_sync, "run_gh", gh):
            self.assertEqual(upstream_sync.cmd_cascade(args), 0)
        _git(["fetch", "origin"], self.work)
        self.assertEqual(
            _git(["rev-parse", "origin/channel/beta"], self.work),
            _git(["rev-parse", "origin/main"], self.work),
        )

        # Squash-equivalent reset: beta has older commit with identical patch to main's
        # first commit, and main has a second commit modifying the same line (causing a
        # real 3-way merge conflict while `git cherry main beta` has 0 '+' lines).
        base_main = _git(["rev-parse", "origin/main"], self.work)
        _git(["checkout", "-B", "channel/beta", base_main], self.work)
        (self.work / "shared.txt").write_text("squash-a\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "beta patch"], self.work, env=_commit_env(1700000400))
        _git(["push", "-f", "origin", "HEAD:refs/heads/channel/beta"], self.work)

        _git(["checkout", "-B", "main", base_main], self.work)
        (self.work / "shared.txt").write_text("squash-a\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "main squash"], self.work, env=_commit_env(1700000500))
        (self.work / "shared.txt").write_text("squash-b\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "main follow-up"], self.work, env=_commit_env(1700000550))
        main_squash = _git(["rev-parse", "HEAD"], self.work)
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        with mock.patch.object(upstream_sync, "run_gh", gh):
            self.assertEqual(upstream_sync.cmd_cascade(args), 0)
        _git(["fetch", "origin"], self.work)
        self.assertEqual(_git(["rev-parse", "origin/channel/beta"], self.work), main_squash)

        # Guard 1: Do NOT reset when git cherry has a unique '+' commit.
        _git(["checkout", "-B", "channel/beta", main_squash], self.work)
        (self.work / "shared.txt").write_text("beta-unique\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "beta unique"], self.work, env=_commit_env(1700000600))
        beta_unique = _git(["rev-parse", "HEAD"], self.work)
        _git(["push", "-f", "origin", "HEAD:refs/heads/channel/beta"], self.work)

        _git(["checkout", "-B", "main", main_squash], self.work)
        (self.work / "shared.txt").write_text("main-diverge\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "main diverge"], self.work, env=_commit_env(1700000700))
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        gh_conflict = FakeGh()
        with mock.patch.object(upstream_sync, "run_gh", gh_conflict):
            self.assertEqual(upstream_sync.cmd_cascade(args), 0)
        _git(["fetch", "origin"], self.work)
        self.assertEqual(_git(["rev-parse", "origin/channel/beta"], self.work), beta_unique)
        self.assertTrue(any(c[:2] == ["pr", "create"] for c in gh_conflict.calls))

        # Guard 2: Do NOT reset when dst_ts > src_ts even if squash-equivalent.
        div_base = _git(["rev-parse", "origin/main"], self.work)
        _git(["checkout", "-B", "channel/beta", div_base], self.work)
        (self.work / "shared.txt").write_text("same-patch\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "beta newer ts"], self.work, env=_commit_env(1700009999))
        beta_newer = _git(["rev-parse", "HEAD"], self.work)
        _git(["push", "-f", "origin", "HEAD:refs/heads/channel/beta"], self.work)

        _git(["checkout", "-B", "main", div_base], self.work)
        (self.work / "shared.txt").write_text("same-patch\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "main older ts"], self.work, env=_commit_env(1700000800))
        (self.work / "shared.txt").write_text("same-patch-followup\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "main older followup"], self.work, env=_commit_env(1700000850))
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        gh_ts = FakeGh()
        with mock.patch.object(upstream_sync, "run_gh", gh_ts):
            self.assertEqual(upstream_sync.cmd_cascade(args), 0)
        _git(["fetch", "origin"], self.work)
        self.assertEqual(_git(["rev-parse", "origin/channel/beta"], self.work), beta_newer)
        self.assertTrue(any(c[:2] == ["pr", "create"] for c in gh_ts.calls))

    def test_bootstrap_seed_only_and_anchor_only(self) -> None:
        parser = upstream_sync.build_parser()
        # anchor-only before seeding skips cleanly with zero gh calls.
        gh_skip = FakeGh()
        anchor_args = parser.parse_args([
            "--repo-root",
            str(self.work),
            "bootstrap",
            "--anchor-only",
        ])
        with mock.patch.object(upstream_sync, "run_gh", gh_skip):
            self.assertEqual(upstream_sync.cmd_bootstrap(anchor_args), 0)
        self.assertEqual(gh_skip.calls, [])

        # seed-only seeds upstream/main with zero gh calls and no anchor branch.
        gh_seed = FakeGh()
        seed_args = parser.parse_args([
            "--repo-root",
            str(self.work),
            "bootstrap",
            "--upstream-url",
            str(self.upstream),
            "--seed-rev",
            self.seed_sha,
            "--seed-only",
        ])
        with mock.patch.object(upstream_sync, "run_gh", gh_seed):
            self.assertEqual(upstream_sync.cmd_bootstrap(seed_args), 0)
        self.assertEqual(gh_seed.calls, [])
        _git(["fetch", "origin"], self.work)
        self.assertTrue(upstream_sync.ref_exists(self.work, "refs/remotes/origin/upstream/main"))
        self.assertFalse(upstream_sync.ref_exists(self.work, "refs/remotes/origin/chore/anchor-upstream-main"))

        # anchor-only now opens anchor PR.
        gh_anchor = FakeGh()
        anchor_args_fast = parser.parse_args([
            "--repo-root",
            str(self.work),
            "--ci-poll-sec",
            "0",
            "bootstrap",
            "--anchor-only",
        ])
        with mock.patch.dict(os.environ, {"GITHUB_REPOSITORY": "k8sstormcenter/pixie"}):
            with mock.patch.object(upstream_sync, "run_gh", gh_anchor):
                self.assertEqual(upstream_sync.cmd_bootstrap(anchor_args_fast), 0)
        self.assertTrue(any(c[:2] == ["pr", "create"] for c in gh_anchor.calls))

    def test_bootstrap_rejects_mismatched_seed_rev_against_git_origin_rev_id(self) -> None:
        other_sha = "deadbeef" * 5
        _git(["checkout", "-B", "main", "origin/main"], self.work)
        _git(
            ["commit", "--allow-empty", "-m", f"prior import\n\nGitOrigin-RevId: {other_sha}"],
            self.work,
            env=_commit_env(1700000250),
        )
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        gh_reject = FakeGh()
        rc = self._run_bootstrap(gh_reject)
        self.assertEqual(rc, 1)
        _git(["fetch", "origin"], self.work)
        self.assertFalse(upstream_sync.ref_exists(self.work, "refs/remotes/origin/upstream/main"))

        gh_override = FakeGh()
        rc_override = self._run_bootstrap(gh_override, extra_args=["--allow-seed-rev-override"])
        self.assertEqual(rc_override, 0)
        _git(["fetch", "origin"], self.work)
        self.assertTrue(upstream_sync.ref_exists(self.work, "refs/remotes/origin/upstream/main"))

    def test_ci_dispatch_gates_merge_and_dispatches_cascade(self) -> None:
        gh_boot = FakeGh()
        self.assertEqual(self._run_bootstrap(gh_boot), 0)
        _git(["fetch", "origin"], self.work)
        _git(["push", "origin", "origin/chore/anchor-upstream-main:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        # Upstream adds a non-stirling doc file to verify ALL 7 workflows still run unconditionally.
        _git(["fetch", str(self.origin), "refs/heads/upstream/main:refs/heads/um"], self.work)
        _git(["checkout", "um"], self.work)
        doc_file = self.work / "docs" / "foo.md"
        doc_file.parent.mkdir(parents=True, exist_ok=True)
        doc_file.write_text("# Doc change\n", encoding="utf-8")
        _git(["add", "docs/foo.md"], self.work)
        _git(["commit", "-m", "upstream doc change"], self.work, env=_commit_env(1700000400))
        _git(["push", "origin", "HEAD:refs/heads/upstream/main"], self.work)
        _git(["fetch", "origin"], self.work)

        parser = upstream_sync.build_parser()
        args = parser.parse_args(["--repo-root", str(self.work), "--ci-poll-sec", "0", "merge-upstream"])
        expected_wfs = {
            "filename_linter.yaml",
            "pr_description_linter.yaml",
            "pr_linter.yml",
            "pr_genfiles.yml",
            "trivy_fs.yaml",
            "stirling_test.yaml",
            "pem_kpi.yaml",
        }

        def _assert_durable_failure_signal(gh_inst: FakeGh) -> None:
            self.assertFalse(any(c[:2] == ["pr", "merge"] for c in gh_inst.calls))
            label_edits = [
                c
                for c in gh_inst.calls
                if c[:2] == ["pr", "edit"]
                and "--add-label" in c
                and upstream_sync.CONFLICT_LABEL in c
            ]
            self.assertTrue(label_edits, f"Expected PR conflict label edit, got: {gh_inst.calls}")
            issue_creates = [
                c
                for c in gh_inst.calls
                if c[:2] == ["issue", "create"]
                and "--label" in c
                and upstream_sync.CONFLICT_LABEL in c
            ]
            self.assertEqual(len(issue_creates), 1, f"Expected 1 conflict issue, got: {gh_inst.calls}")

        with mock.patch.dict(
            os.environ,
            {
                "GITHUB_REPOSITORY": "k8sstormcenter/pixie",
                "UPSTREAM_SYNC_APPROVERS": "maintainer",
            },
        ):
            # Case 0: Unconditional 7-workflow selection even on 0-diff anchor.
            zero_diff_wfs = upstream_sync.select_ci_workflows(
                "chore/anchor-upstream-main", "a" * 40, "main", "123", []
            )
            self.assertEqual({name for name, _ in zero_diff_wfs}, expected_wfs)

            # Case 1: CI green with reviewDecision="" (required_approving_review_count=0)
            # and allowlisted human APPROVED on exact head_sha -> all 7 workflows run, PR merges.
            gh_ok = FakeGh(
                ci_conclusion="success",
                review_decision="",
                latest_reviews=[
                    {"user": {"login": "maintainer", "type": "User"}, "state": "APPROVED"},
                    {"user": {"login": "maintainer", "type": "User"}, "state": "COMMENTED"},
                ],
            )
            with mock.patch.object(upstream_sync, "run_gh", gh_ok):
                self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)
            gate_dispatched = [
                wf for wf in gh_ok.dispatched_workflows if wf != "release_channels.yaml"
            ]
            self.assertEqual(len(gate_dispatched), 7)
            self.assertEqual(set(gate_dispatched), expected_wfs)
            wf_calls = {
                c[2]: c for c in gh_ok.calls if c[:2] == ["workflow", "run"] and len(c) >= 3
            }
            stirling_call = wf_calls["stirling_test.yaml"]
            self.assertIn("config=clang", stirling_call)
            self.assertIn("targets=auto", stirling_call)
            self.assertIn("base_ref=main", stirling_call)
            stirling_ref = [a for a in stirling_call if a.startswith("ref=")]
            self.assertEqual(len(stirling_ref), 1)
            self.assertRegex(stirling_ref[0], r"^ref=[0-9a-f]{40}$")
            sync_head = _git(["rev-parse", "HEAD"], self.work)
            self.assertIn(f"ref={sync_head}", stirling_call)
            pem_call = wf_calls["pem_kpi.yaml"]
            self.assertIn("suite=smoke", pem_call)
            pem_ref = [a for a in pem_call if a.startswith("ref=")]
            self.assertEqual(pem_ref, stirling_ref)
            merge_idxs = [i for i, c in enumerate(gh_ok.calls) if c[:2] == ["pr", "merge"] and "--merge" in c]
            api_idxs = [i for i, c in enumerate(gh_ok.calls) if c[:1] == ["api"] and "/actions/runs?" in c[-1]]
            self.assertEqual(len(merge_idxs), 1)
            self.assertTrue(api_idxs and api_idxs[0] < merge_idxs[0])
            cascade_calls = [
                c
                for c in gh_ok.calls
                if c[:3] == ["workflow", "run", "release_channels.yaml"] and "action=cascade" in c
            ]
            self.assertEqual(len(cascade_calls), 1)

            # Case 1a: Empty default UPSTREAM_SYNC_APPROVERS -> fail-closed even with APPROVED review.
            gh_unset_allowlist = FakeGh(
                ci_conclusion="success",
                review_decision="",
                latest_reviews=[
                    {"user": {"login": "maintainer", "type": "User"}, "state": "APPROVED"}
                ],
            )
            with mock.patch.dict(os.environ, {"UPSTREAM_SYNC_APPROVERS": ""}):
                with mock.patch.object(upstream_sync, "run_gh", gh_unset_allowlist):
                    self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)
            self.assertFalse(any(c[:2] == ["pr", "merge"] for c in gh_unset_allowlist.calls))
            self.assertFalse(any(c[:2] == ["issue", "create"] for c in gh_unset_allowlist.calls))

            # Case 1b: CI green without valid allowlisted head-pinned APPROVED review -> blocked.
            unapproved_cases: List[Tuple[Optional[str], List[Dict[str, Any]]]] = [
                ("", []),
                (None, []),
                ("", [{"user": {"login": "github-actions[bot]"}, "state": "APPROVED"}]),
                ("", [{"user": {"login": "helper", "is_bot": True}, "state": "APPROVED"}]),
                ("", [{"user": {"login": "ci-app", "type": "Bot"}, "state": "APPROVED"}]),
                # Non-allowlisted User account (e.g. automation/agent account) -> blocked!
                ("", [{"user": {"login": "unlisted-reviewer", "type": "User"}, "state": "APPROVED"}]),
                # Stale approval on an older commit_id != head_sha -> blocked!
                (
                    "",
                    [
                        {
                            "user": {"login": "maintainer", "type": "User"},
                            "state": "APPROVED",
                            "commit_id": "0" * 40,
                        }
                    ],
                ),
                # Dismissed approval -> blocked!
                (
                    "",
                    [
                        {"user": {"login": "maintainer", "type": "User"}, "state": "APPROVED"},
                        {"user": {"login": "maintainer", "type": "User"}, "state": "DISMISSED"},
                    ],
                ),
                (
                    "",
                    [
                        {"user": {"login": "maintainer", "type": "User"}, "state": "APPROVED"},
                        {"user": {"login": "reviewer2", "type": "User"}, "state": "CHANGES_REQUESTED"},
                    ],
                ),
                (
                    "REVIEW_REQUIRED",
                    [{"user": {"login": "maintainer", "type": "User"}, "state": "APPROVED"}],
                ),
            ]
            for rev_dec, revs in unapproved_cases:
                gh_unapproved = FakeGh(
                    ci_conclusion="success",
                    review_decision=rev_dec,
                    latest_reviews=revs,
                )
                with mock.patch.object(upstream_sync, "run_gh", gh_unapproved):
                    self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)
                self.assertFalse(
                    any(c[:2] == ["pr", "merge"] for c in gh_unapproved.calls),
                    f"Expected no merge for reviewDecision={rev_dec!r}, reviews={revs!r}",
                )
                self.assertFalse(
                    any(c[:2] == ["issue", "create"] for c in gh_unapproved.calls),
                    f"Expected no issue for reviewDecision={rev_dec!r}, reviews={revs!r}",
                )

            # Case 2: CI failure -> fail-closed, PR merge never called, label + issue recorded.
            gh_fail = FakeGh(ci_conclusion="failure")
            with mock.patch.object(upstream_sync, "run_gh", gh_fail):
                self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)
            _assert_durable_failure_signal(gh_fail)

            # Case 3: Review decision blocks merge -> PR merge never called, no failure issue opened.
            gh_review = FakeGh(
                ci_conclusion="success",
                review_decision="CHANGES_REQUESTED",
                latest_reviews=[{"author": {"login": "reviewer"}, "state": "CHANGES_REQUESTED"}],
            )
            with mock.patch.object(upstream_sync, "run_gh", gh_review):
                self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)
            self.assertFalse(any(c[:2] == ["pr", "merge"] for c in gh_review.calls))
            self.assertFalse(any(c[:2] == ["issue", "create"] for c in gh_review.calls))

            # Case 4: Workflow dispatch fails -> fail-closed, PR merge never called, label + issue recorded.
            gh_dispatch_fail = FakeGh(fail_workflow_dispatch=True)
            with mock.patch.object(upstream_sync, "run_gh", gh_dispatch_fail):
                self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)
            _assert_durable_failure_signal(gh_dispatch_fail)

            # Case 5: Poll timeout -> fail-closed, PR merge never called, label + issue recorded.
            timeout_args = parser.parse_args([
                "--repo-root",
                str(self.work),
                "--ci-poll-sec",
                "0",
                "--ci-timeout-sec",
                "0",
                "merge-upstream",
            ])
            gh_timeout = FakeGh(run_status="in_progress")
            with mock.patch.object(upstream_sync, "run_gh", gh_timeout):
                self.assertEqual(upstream_sync.cmd_merge_upstream(timeout_args), 0)
            _assert_durable_failure_signal(gh_timeout)

    def test_generated_pr_bodies_pass_pr_description_linter(self) -> None:
        resolved = Path(__file__).resolve()
        linter = (
            resolved.parents[3] / "tools" / "linters" / "pr_description_linter.sh"
            if len(resolved.parents) > 3
            else None
        )

        def _lint(label: str, body: str) -> None:
            py_err = _lint_pr_body_python(body)
            self.assertIsNone(py_err, f"PR body '{label}' failed python linter: {py_err}\n---\n{body}")
            if linter is not None and linter.is_file():
                env = dict(os.environ)
                env["PR_BODY"] = body
                res = subprocess.run(
                    ["bash", str(linter)],
                    env=env,
                    text=True,
                    capture_output=True,
                    check=False,
                )
                self.assertEqual(
                    res.returncode,
                    0,
                    f"PR body '{label}' failed linter (rc={res.returncode}): {res.stdout}{res.stderr}\n---\n{body}",
                )

        def _last_pr_body(gh: FakeGh) -> str:
            creates = [c for c in gh.calls if c[:2] == ["pr", "create"]]
            self.assertTrue(creates, f"Expected a pr create call, got: {gh.calls}")
            args = creates[-1]
            return args[args.index("--body") + 1]

        # 1. bootstrap anchor PR body
        gh_boot = FakeGh()
        self.assertEqual(self._run_bootstrap(gh_boot), 0)
        _lint("bootstrap", _last_pr_body(gh_boot))

        _git(["fetch", "origin"], self.work)
        _git(["push", "origin", "origin/chore/anchor-upstream-main:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        # 2. clean merge-upstream PR body
        _git(["checkout", "-B", "main", "origin/main"], self.work)
        lines = (self.work / "shared.txt").read_text(encoding="utf-8").splitlines()
        lines[19] = "line 20 fork-edit"
        (self.work / "shared.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "fork edit"], self.work, env=_commit_env(1700000300))
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)

        _git(["fetch", str(self.origin), "refs/heads/upstream/main:refs/heads/um"], self.work)
        _git(["checkout", "um"], self.work)
        ulines = (self.work / "shared.txt").read_text(encoding="utf-8").splitlines()
        ulines[0] = "line 1 upstream-edit"
        (self.work / "shared.txt").write_text("\n".join(ulines) + "\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "upstream edit"], self.work, env=_commit_env(1700000400))
        _git(["push", "origin", "HEAD:refs/heads/upstream/main"], self.work)
        _git(["fetch", "origin"], self.work)

        parser = upstream_sync.build_parser()
        gh_clean = FakeGh()
        merge_args = parser.parse_args(["--repo-root", str(self.work), "--ci-poll-sec", "0", "merge-upstream"])
        with mock.patch.dict(os.environ, {"GITHUB_REPOSITORY": "k8sstormcenter/pixie"}):
            with mock.patch.object(upstream_sync, "run_gh", gh_clean):
                self.assertEqual(upstream_sync.cmd_merge_upstream(merge_args), 0)
        _lint("merge-upstream-clean", _last_pr_body(gh_clean))

        # 3. conflicting merge-upstream PR body
        _git(["checkout", "-B", "main", "origin/main"], self.work)
        mlines = (self.work / "shared.txt").read_text(encoding="utf-8").splitlines()
        mlines[0] = "line 1 fork-conflict"
        (self.work / "shared.txt").write_text("\n".join(mlines) + "\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "fork conflict"], self.work, env=_commit_env(1700000500))
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)

        _git(["checkout", "um"], self.work)
        ulines2 = (self.work / "shared.txt").read_text(encoding="utf-8").splitlines()
        ulines2[0] = "line 1 upstream-conflict"
        (self.work / "shared.txt").write_text("\n".join(ulines2) + "\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "upstream conflict"], self.work, env=_commit_env(1700000600))
        _git(["push", "origin", "HEAD:refs/heads/upstream/main"], self.work)
        _git(["fetch", "origin"], self.work)

        gh_mconflict = FakeGh()
        with mock.patch.object(upstream_sync, "run_gh", gh_mconflict):
            self.assertEqual(upstream_sync.cmd_merge_upstream(merge_args), 0)
        _lint("merge-upstream-conflict", _last_pr_body(gh_mconflict))

        # 4. conflicting cascade PR body
        _git(["checkout", "-B", "channel/beta", "origin/main~1"], self.work)
        blines = (self.work / "shared.txt").read_text(encoding="utf-8").splitlines()
        blines[0] = "line 1 beta-conflict"
        (self.work / "shared.txt").write_text("\n".join(blines) + "\n", encoding="utf-8")
        _git(["add", "shared.txt"], self.work)
        _git(["commit", "-m", "beta conflict"], self.work, env=_commit_env(1700000700))
        _git(["push", "origin", "HEAD:refs/heads/channel/beta"], self.work)
        _git(["fetch", "origin"], self.work)

        gh_cconflict = FakeGh()
        cascade_args = parser.parse_args(["--repo-root", str(self.work), "cascade"])
        with mock.patch.object(upstream_sync, "run_gh", gh_cconflict):
            self.assertEqual(upstream_sync.cmd_cascade(cascade_args), 0)
        _lint("cascade-conflict", _last_pr_body(gh_cconflict))

        # 5. promote-main clean PR body
        _git(["checkout", "-B", "channel/beta", "origin/main"], self.work)
        (self.work / "promo.txt").write_text("promo\n", encoding="utf-8")
        _git(["add", "promo.txt"], self.work)
        _git(["commit", "-m", "promo commit"], self.work, env=_commit_env(1700000800))
        _git(["push", "-f", "origin", "HEAD:refs/heads/channel/beta"], self.work)
        _git(["fetch", "origin"], self.work)

        gh_promo = FakeGh()
        promo_args = parser.parse_args([
            "--repo-root",
            str(self.work),
            "--ci-poll-sec",
            "0",
            "promote-main",
            "--source-ref",
            "origin/channel/beta",
        ])
        with mock.patch.dict(os.environ, {"GITHUB_REPOSITORY": "k8sstormcenter/pixie"}):
            with mock.patch.object(upstream_sync, "run_gh", gh_promo):
                self.assertEqual(upstream_sync.cmd_promote_main(promo_args), 0)
        _lint("promote-main", _last_pr_body(gh_promo))

    def test_resolve_bazel_test_targets_rdeps_cap_and_fallback(self) -> None:
        base_sha = _git(["rev-parse", "origin/main"], self.work)

        def _commit_files(branch: str, files: Dict[str, str], ts: int) -> str:
            _git(["checkout", "-B", branch, base_sha], self.work)
            for rel, content in files.items():
                fp = self.work / rel
                fp.parent.mkdir(parents=True, exist_ok=True)
                fp.write_text(content, encoding="utf-8")
                _git(["add", rel], self.work)
            _git(["commit", "-m", f"change {branch}"], self.work, env=_commit_env(ts))
            return _git(["rev-parse", "HEAD"], self.work)

        # Subcase A: no src/ changes (only docs/foo.md) -> exact MIN_STIRLING_GATE_TARGETS, 0 bazel calls.
        head_a = _commit_files("case-a", {"docs/foo.md": "# docs\n"}, 1700001000)
        bazel_calls_a: List[List[str]] = []

        def _bazel_a(args: List[str], cwd: Path) -> subprocess.CompletedProcess[str]:
            bazel_calls_a.append(list(args))
            return subprocess.CompletedProcess(["bazel", *args], 0, "", "")

        with mock.patch.object(upstream_sync, "run_bazel", _bazel_a):
            res_a = upstream_sync.resolve_bazel_test_targets(self.work, base_ref=base_sha, head_ref=head_a)
        self.assertEqual(res_a, list(upstream_sync.MIN_STIRLING_GATE_TARGETS))
        self.assertEqual(bazel_calls_a, [])

        # Subcase B: src/carnot/foo.cc + src/cloud/bar.go -> rdeps query, min targets first, cap=8.
        head_b = _commit_files(
            "case-b",
            {
                "src/carnot/foo.cc": "// carnot\n",
                "src/cloud/bar.go": "package cloud\n",
            },
            1700001100,
        )
        derived_targets = [
            "//src/carnot:carnot_test",
            "//src/cloud:cloud_test",
            *[f"//src/extra:t{i}" for i in range(8)],
        ]
        bazel_calls_b: List[List[str]] = []

        def _bazel_b(args: List[str], cwd: Path) -> subprocess.CompletedProcess[str]:
            bazel_calls_b.append(list(args))
            if args[-1].startswith("kind("):
                return subprocess.CompletedProcess(["bazel", *args], 0, "\n".join(derived_targets) + "\n", "")
            return subprocess.CompletedProcess(["bazel", *args], 0, f"//{args[-1]}\n", "")

        with mock.patch.object(upstream_sync, "run_bazel", _bazel_b):
            res_b = upstream_sync.resolve_bazel_test_targets(
                self.work, base_ref=base_sha, head_ref=head_b, max_targets=10
            )
        rdeps_queries = [c[-1] for c in bazel_calls_b if c[-1].startswith("kind(")]
        self.assertEqual(len(rdeps_queries), 1)
        self.assertIn("rdeps(//src/..., set(src/carnot/foo.cc src/cloud/bar.go))", rdeps_queries[0])
        self.assertEqual(len(res_b), 10)
        self.assertEqual(
            res_b[: len(upstream_sync.MIN_STIRLING_GATE_TARGETS)],
            list(upstream_sync.MIN_STIRLING_GATE_TARGETS),
        )
        self.assertIn("//src/carnot:carnot_test", res_b)
        self.assertIn("//src/cloud:cloud_test", res_b)

        # Subcase C: bazel query fails (returncode=1 or returncode=2) -> fail safe to //src/...
        for rc in (1, 2):
            def _bazel_fail(args: List[str], cwd: Path, _rc: int = rc) -> subprocess.CompletedProcess[str]:
                return subprocess.CompletedProcess(["bazel", *args], _rc, "", "ERROR: loading failed")

            with mock.patch.object(upstream_sync, "run_bazel", _bazel_fail):
                res_c = upstream_sync.resolve_bazel_test_targets(self.work, base_ref=base_sha, head_ref=head_b)
            self.assertEqual(res_c, list(upstream_sync.FALLBACK_ALL_SRC_TARGETS))

        # Subcase D: poison file (go.mod / WORKSPACE) modified -> immediate //src/... with 0 bazel calls.
        for poison in ("go.mod", "WORKSPACE"):
            head_d = _commit_files(f"case-d-{poison.lower()}", {poison: "# poison\n"}, 1700001200)
            bazel_calls_d: List[List[str]] = []

            def _bazel_d(args: List[str], cwd: Path) -> subprocess.CompletedProcess[str]:
                bazel_calls_d.append(list(args))
                return subprocess.CompletedProcess(["bazel", *args], 0, "", "")

            with mock.patch.object(upstream_sync, "run_bazel", _bazel_d):
                res_d = upstream_sync.resolve_bazel_test_targets(self.work, base_ref=base_sha, head_ref=head_d)
            self.assertEqual(res_d, list(upstream_sync.FALLBACK_ALL_SRC_TARGETS))
            self.assertEqual(bazel_calls_d, [])

        # Subcase E: non-target asset returning "not declared in package" is skipped cleanly.
        head_e = _commit_files(
            "case-e",
            {
                "src/carnot/foo.cc": "// carnot\n",
                "src/carnot/asset.txt": "asset\n",
            },
            1700001300,
        )
        bazel_calls_e: List[List[str]] = []

        def _bazel_e(args: List[str], cwd: Path) -> subprocess.CompletedProcess[str]:
            bazel_calls_e.append(list(args))
            target = args[-1]
            if target == "src/carnot/asset.txt":
                return subprocess.CompletedProcess(
                    ["bazel", *args],
                    1,
                    "",
                    "ERROR: target 'asset.txt' not declared in package 'src/carnot'",
                )
            if target.startswith("kind("):
                return subprocess.CompletedProcess(["bazel", *args], 0, "//src/carnot:carnot_test\n", "")
            return subprocess.CompletedProcess(["bazel", *args], 0, f"//{target}\n", "")

        with mock.patch.object(upstream_sync, "run_bazel", _bazel_e):
            res_e = upstream_sync.resolve_bazel_test_targets(self.work, base_ref=base_sha, head_ref=head_e)
        rdeps_e = [c[-1] for c in bazel_calls_e if c[-1].startswith("kind(")]
        self.assertEqual(len(rdeps_e), 1)
        self.assertIn("rdeps(//src/..., set(src/carnot/foo.cc))", rdeps_e[0])
        self.assertIn("//src/carnot:carnot_test", res_e)

    def test_delayed_approval_re_gates_existing_pr_without_force_push_and_merges(self) -> None:
        gh_boot = FakeGh()
        self.assertEqual(self._run_bootstrap(gh_boot), 0)
        _git(["fetch", "origin"], self.work)
        _git(["push", "origin", "origin/chore/anchor-upstream-main:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        _git(["fetch", str(self.origin), "refs/heads/upstream/main:refs/heads/um"], self.work)
        _git(["checkout", "um"], self.work)
        (self.work / "delayed.txt").write_text("upstream change\n", encoding="utf-8")
        _git(["add", "delayed.txt"], self.work)
        _git(["commit", "-m", "upstream delayed approval test"], self.work, env=_commit_env(1700002000))
        mirror_sha = _git(["rev-parse", "HEAD"], self.work)
        _git(["push", "origin", "HEAD:refs/heads/upstream/main"], self.work)
        _git(["fetch", "origin"], self.work)

        sync_branch_ref = f"origin/chore/upstream-sync-{mirror_sha[:12]}"
        parser = upstream_sync.build_parser()
        args = parser.parse_args(["--repo-root", str(self.work), "--ci-poll-sec", "0", "merge-upstream"])

        # Night 1: PR created, CI green, 0 reviews -> left open, not merged.
        env_vars = {
            "GITHUB_REPOSITORY": "k8sstormcenter/pixie",
            "UPSTREAM_SYNC_APPROVERS": "maintainer",
        }
        gh_stateful = FakeGh(ci_conclusion="success", review_decision="", latest_reviews=[])
        with mock.patch.dict(os.environ, env_vars):
            with mock.patch.object(upstream_sync, "run_gh", gh_stateful):
                self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)
        self.assertEqual(len(gh_stateful.open_prs), 1)
        self.assertFalse(any(c[:2] == ["pr", "merge"] for c in gh_stateful.calls))

        _git(["fetch", "origin"], self.work)
        night1_sha = _git(["rev-parse", sync_branch_ref], self.work)

        # Hours later: allowlisted maintainer approves night1_sha; reviewDecision stays "".
        gh_stateful.latest_reviews = [
            {
                "user": {"login": "maintainer", "type": "User"},
                "state": "APPROVED",
                "commit_id": night1_sha,
            }
        ]
        gh_stateful.calls.clear()
        gh_stateful.dispatched_workflows.clear()

        # Suppose main advances BEFORE Night 2, forcing a new merge commit night2_sha != night1_sha:
        # stale approval on night1_sha MUST NOT merge night2_sha!
        _git(["checkout", "-B", "main", "origin/main"], self.work)
        (self.work / "main_advance.txt").write_text("new main commit\n", encoding="utf-8")
        _git(["add", "main_advance.txt"], self.work)
        _git(["commit", "-m", "main advance invalidating old sha"], self.work, env=_commit_env(1700002100))
        _git(["push", "origin", "HEAD:refs/heads/main"], self.work)
        _git(["fetch", "origin"], self.work)

        with mock.patch.dict(os.environ, env_vars):
            with mock.patch.object(upstream_sync, "run_gh", gh_stateful):
                self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)

        _git(["fetch", "origin"], self.work)
        night2_sha = _git(["rev-parse", sync_branch_ref], self.work)
        self.assertNotEqual(night2_sha, night1_sha)
        self.assertFalse(any(c[:2] == ["pr", "merge"] for c in gh_stateful.calls))
        self.assertFalse(any(c[:2] == ["issue", "create"] for c in gh_stateful.calls))

        # Maintainer now approves night2_sha; Night 3 re-runs without force-pushing a new SHA and merges!
        gh_stateful.latest_reviews = [
            {
                "user": {"login": "maintainer", "type": "User"},
                "state": "APPROVED",
                "commit_id": night2_sha,
            }
        ]
        gh_stateful.calls.clear()
        gh_stateful.dispatched_workflows.clear()

        with mock.patch.dict(os.environ, env_vars):
            with mock.patch.object(upstream_sync, "run_gh", gh_stateful):
                self.assertEqual(upstream_sync.cmd_merge_upstream(args), 0)

        _git(["fetch", "origin"], self.work)
        night3_sha = _git(["rev-parse", sync_branch_ref], self.work)
        self.assertEqual(night3_sha, night2_sha)
        self.assertFalse(any(c[:2] == ["pr", "create"] for c in gh_stateful.calls))
        self.assertTrue(any(c[:2] == ["pr", "edit"] and c[2] == "1" for c in gh_stateful.calls))
        self.assertTrue(
            any(
                c[:3] == ["workflow", "run", "stirling_test.yaml"] and f"ref={night2_sha}" in c
                for c in gh_stateful.calls
            )
        )
        self.assertTrue(any(c[:3] == ["pr", "merge", "1"] and "--merge" in c for c in gh_stateful.calls))
        self.assertTrue(
            any(
                c[:3] == ["workflow", "run", "release_channels.yaml"] and "action=cascade" in c
                for c in gh_stateful.calls
            )
        )


if __name__ == "__main__":
    unittest.main()
