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
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from typing import Dict, List, Optional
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
    import os

    env = dict(os.environ)
    env["GIT_AUTHOR_DATE"] = f"{ts} +0000"
    env["GIT_COMMITTER_DATE"] = f"{ts} +0000"
    return env


class FakeGh:
    def __init__(self, fail_pr_create_msg: Optional[str] = None) -> None:
        self.calls: List[List[str]] = []
        self.fail_pr_create_msg = fail_pr_create_msg
        self.open_issues: List[Dict[str, object]] = []
        self.open_prs: List[Dict[str, object]] = []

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
        if args[:2] == ["pr", "merge"]:
            return subprocess.CompletedProcess(args, 0, "", "")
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

    def _run_bootstrap(self, gh: FakeGh) -> int:
        parser = upstream_sync.build_parser()
        args = parser.parse_args([
            "--repo-root",
            str(self.work),
            "bootstrap",
            "--upstream-url",
            str(self.upstream),
            "--seed-rev",
            self.seed_sha,
        ])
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
        self.assertTrue(any(c[:2] == ["pr", "merge"] and "--auto" in c for c in gh.calls))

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
        args = parser.parse_args(["--repo-root", str(self.work), "merge-upstream"])
        with mock.patch.object(upstream_sync, "run_gh", gh2):
            rc = upstream_sync.cmd_merge_upstream(args)
        self.assertEqual(rc, 0)

        sync_branch = f"origin/chore/upstream-sync-{new_mirror[:12]}"
        _git(["fetch", "origin"], self.work)
        merged_content = _git(["show", f"{sync_branch}:shared.txt"], self.work)
        self.assertIn("line 1 upstream-edit", merged_content)
        self.assertIn("line 20 fork-edit", merged_content)
        self.assertTrue(any(c[:2] == ["pr", "merge"] and "--auto" in c for c in gh2.calls))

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
        with mock.patch.object(upstream_sync, "run_gh", gh_anchor):
            self.assertEqual(upstream_sync.cmd_bootstrap(anchor_args), 0)
        self.assertTrue(any(c[:2] == ["pr", "create"] for c in gh_anchor.calls))

    def test_generated_pr_bodies_pass_pr_description_linter(self) -> None:
        import os

        linter = Path(__file__).resolve().parents[3] / "tools" / "linters" / "pr_description_linter.sh"
        self.assertTrue(linter.is_file(), f"Missing linter: {linter}")

        def _lint(label: str, body: str) -> None:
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
        merge_args = parser.parse_args(["--repo-root", str(self.work), "merge-upstream"])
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
            "promote-main",
            "--source-ref",
            "origin/channel/beta",
        ])
        with mock.patch.object(upstream_sync, "run_gh", gh_promo):
            self.assertEqual(upstream_sync.cmd_promote_main(promo_args), 0)
        _lint("promote-main", _last_pr_body(gh_promo))


if __name__ == "__main__":
    unittest.main()
