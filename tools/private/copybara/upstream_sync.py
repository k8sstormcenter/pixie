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
import json
import os
from pathlib import Path
import subprocess
import sys
from typing import Dict, List, Optional, Tuple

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

    if auto_merge and not draft:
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
    lines.append(
        f"- **Anchor commit**: `{anchor_head[:12]}` "
        f"(0 tree diff, merges `{mirror_short}` into `{target_branch}`)"
    )

    if dry_run:
        lines.append(f"- **Anchor PR**: skipped (`--dry-run`, branch would be `{anchor_branch}`)")
        emit_summary("\n".join(lines), use_summary)
        return 0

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
        auto_merge=True,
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
        "Test Plan: Verify CI passes; PR is configured for auto-merge once required checks are green.",
    ])
    pr_url, used_issue = open_or_update_pr(
        repo_root,
        sync_branch,
        target_branch,
        pr_title,
        pr_body,
        auto_merge=True,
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
    run_git(["push", "-f", remote, f"HEAD:refs/heads/{promo_branch}"], cwd=repo_root)
    pr_title = f"chore(main): promote {source_ref} ({src_short}) into {target_branch}"
    pr_body = "\n".join([
        f"Summary: Promote verified changes from `{source_ref}` (`{src_short}`) into `{target_branch}`.",
        "",
        "Relevant Issues: N/A",
        "",
        "Type of change: /kind cleanup",
        "",
        "Test Plan: Verified via channel_guard main-guard checks; auto-merge enabled if allowed.",
    ])
    pr_url, used_issue = open_or_update_pr(
        repo_root,
        promo_branch,
        target_branch,
        pr_title,
        pr_body,
        auto_merge=True,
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


def _add_common_subparser_args(parser: argparse.ArgumentParser, default_repo_root: str) -> None:
    parser.add_argument(
        "--repo-root",
        default=argparse.SUPPRESS,
        help=f"Repository root (default: {default_repo_root})",
    )
    parser.add_argument("--remote", default=argparse.SUPPRESS, help="Git remote name (default: origin)")
    parser.add_argument("--dry-run", action="store_true", default=argparse.SUPPRESS)
    parser.add_argument("--summary", action="store_true", default=argparse.SUPPRESS)


def build_parser() -> argparse.ArgumentParser:
    default_repo_root = str(Path(__file__).resolve().parents[3])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-root", default=default_repo_root, help="Repository root")
    parser.add_argument("--remote", default="origin", help="Git remote name")
    parser.add_argument("--dry-run", action="store_true", default=False)
    parser.add_argument("--summary", action="store_true", default=False)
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

    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
