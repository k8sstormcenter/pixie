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

"""Symbolizes multi-interval gperftools .heap snapshots and computes bytes/min diffs."""

import argparse
import bisect
import glob
import os
import re
import shutil
import subprocess
from typing import Dict, List, Optional, Tuple


def find_tool(candidates: List[str]) -> Optional[str]:
    for cand in candidates:
        if "*" in cand:
            for match in sorted(glob.glob(cand), reverse=True):
                if os.path.isfile(match) and os.access(match, os.X_OK):
                    return match
            continue
        resolved = shutil.which(cand)
        if resolved:
            return resolved
        if os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    return None


def stage_seconds(path: str) -> Optional[float]:
    base = os.path.basename(path)
    if base.endswith("_post_init.heap"):
        return 0.0
    match_min = re.search(r"_T(\d+)m\.heap$", base)
    if match_min:
        return float(int(match_min.group(1)) * 60)
    match_sec = re.search(r"_T(\d+)s\.heap$", base)
    if match_sec:
        return float(int(match_sec.group(1)))
    return None


def parse_heap_file(path: str, binary_basename: str) -> Tuple[Dict[Tuple[int, ...], int], int]:
    """Returns ({stack_pcs: inuse_bytes}, exec_load_bias)."""
    stacks: Dict[Tuple[int, ...], int] = {}
    in_maps = False
    zero_off_bias = 0
    exec_bias = 0
    sample_re = re.compile(r"^\s*(\d+):\s*(\d+)\s+\[\s*\d+:\s*\d+\]\s+@\s+(.*)$")
    map_re = re.compile(
        r"^([0-9a-fA-F]+)-([0-9a-fA-F]+)\s+(\S+)\s+([0-9a-fA-F]+)\s+\S+\s+\S+\s*(.*)$"
    )

    with open(path, "r", encoding="utf-8", errors="replace") as f_in:
        for raw_line in f_in:
            line = raw_line.rstrip("\n")
            if line.startswith("MAPPED_LIBRARIES:"):
                in_maps = True
                continue
            if not in_maps:
                m_sample = sample_re.match(line)
                if not m_sample:
                    continue
                inuse_bytes = int(m_sample.group(2))
                pcs = tuple(
                    int(tok, 16) for tok in m_sample.group(3).split() if tok.startswith("0x")
                )
                if pcs:
                    stacks[pcs] = stacks.get(pcs, 0) + inuse_bytes
            else:
                m_map = map_re.match(line.strip())
                if not m_map:
                    continue
                start_addr = int(m_map.group(1), 16)
                perms = m_map.group(3)
                file_off = int(m_map.group(4), 16)
                pathname = m_map.group(5).strip()
                if pathname.endswith(binary_basename):
                    if file_off == 0 and zero_off_bias == 0:
                        zero_off_bias = start_addr
                    if "x" in perms and exec_bias == 0:
                        exec_bias = start_addr - file_off
    return stacks, (zero_off_bias or exec_bias)


def load_nm_table(binary: str, nm_tool: Optional[str]) -> Tuple[List[int], List[str]]:
    if not nm_tool:
        return [], []
    proc = subprocess.run(
        [nm_tool, "-C", "--defined-only", "--numeric-sort", binary],
        text=True,
        capture_output=True,
        check=False,
    )
    addrs: List[int] = []
    names: List[str] = []
    for line in proc.stdout.splitlines():
        parts = line.split(None, 2)
        if len(parts) < 3:
            continue
        try:
            addr = int(parts[0], 16)
        except ValueError:
            continue
        if parts[1] in ("T", "t", "W", "w"):
            addrs.append(addr)
            names.append(parts[2].strip())
    return addrs, names


def symbolize_pcs(binary: str, symbolizer: str, file_addrs: List[int]) -> Dict[int, str]:
    if not file_addrs:
        return {}
    inp = "\n".join(hex(a) for a in file_addrs) + "\n"
    proc = subprocess.run(
        [symbolizer, "--demangle", "--functions=linkage", "--inlines=false", f"--obj={binary}"],
        input=inp,
        text=True,
        capture_output=True,
        check=False,
    )
    blocks = proc.stdout.strip().split("\n\n")
    out: Dict[int, str] = {}
    for addr, block in zip(file_addrs, blocks):
        lines = [ln.strip() for ln in block.splitlines() if ln.strip()]
        func = lines[0] if lines else hex(addr)
        loc = lines[1] if len(lines) > 1 else ""
        if loc and not loc.startswith("??"):
            short_loc = os.path.basename(loc.split(":")[0]) + ":" + ":".join(loc.split(":")[1:])
            out[addr] = f"{func} ({short_loc})"
        else:
            out[addr] = func
    return out


def first_app_frame(pcs: Tuple[int, ...], load_bias: int, sym_map: Dict[int, str]) -> str:
    skip_prefixes = (
        "tc_",
        "tcmalloc::",
        "MallocHook",
        "HeapProfile",
        "operator new",
        "__libc_",
        "malloc",
        "calloc",
        "realloc",
    )
    fallback = "unknown"
    for pc in pcs:
        adj = (pc - 1 - load_bias) if pc > load_bias else (pc - 1)
        sym = sym_map.get(adj, hex(adj))
        if sym == "??" or sym.startswith("0x"):
            continue
        if fallback == "unknown":
            fallback = sym
        if not sym.startswith(skip_prefixes):
            return sym
    return fallback


def diff_snapshots(
    binary: str,
    symbolizer: Optional[str],
    nm_table: Tuple[List[int], List[str]],
    early_path: str,
    late_path: str,
    delta_min: float,
) -> str:
    base_name = os.path.basename(binary)
    early_stacks, early_bias = parse_heap_file(early_path, base_name)
    late_stacks, late_bias = parse_heap_file(late_path, base_name)
    bias = late_bias or early_bias

    all_keys = set(early_stacks.keys()) | set(late_stacks.keys())
    stack_deltas: List[Tuple[int, Tuple[int, ...]]] = []
    addr_set = set()
    for pcs in all_keys:
        diff_b = late_stacks.get(pcs, 0) - early_stacks.get(pcs, 0)
        if diff_b != 0:
            stack_deltas.append((diff_b, pcs))
            for pc in pcs[:8]:
                adj = (pc - 1 - bias) if pc > bias else (pc - 1)
                if adj > 0:
                    addr_set.add(adj)

    sym_map: Dict[int, str] = {}
    if symbolizer and addr_set:
        sym_map = symbolize_pcs(binary, symbolizer, sorted(addr_set))
    nm_addrs, nm_names = nm_table
    if nm_addrs and addr_set:
        for adj in addr_set:
            cur = sym_map.get(adj, "??")
            if cur == "??" or cur.startswith("0x"):
                idx = bisect.bisect_right(nm_addrs, adj) - 1
                if idx >= 0 and (adj - nm_addrs[idx]) < 0x100000:
                    sym_map[adj] = nm_names[idx]

    by_site: Dict[str, int] = {}
    total_early = sum(early_stacks.values())
    total_late = sum(late_stacks.values())
    for diff_b, pcs in stack_deltas:
        site = first_app_frame(pcs[:8], bias, sym_map)
        by_site[site] = by_site.get(site, 0) + diff_b

    net_diff = total_late - total_early
    net_rate = net_diff / delta_min if delta_min > 0 else 0.0
    lines = [
        f"=== Heap Diff: {os.path.basename(early_path)} -> {os.path.basename(late_path)} "
        f"(dt={delta_min:.2f} min) ===",
        f"Total sampled inuse_space: {total_early:,} B -> {total_late:,} B "
        f"(delta={net_diff:+,} B, rate={net_rate:+,.1f} B/min)",
        f"{'Delta Bytes':>14}  {'Bytes/min':>14}  Call Site",
        f"{'-' * 14}  {'-' * 14}  {'-' * 48}",
    ]
    ranked = sorted(by_site.items(), key=lambda kv: abs(kv[1]), reverse=True)[:20]
    for site, delta_b in ranked:
        rate_b = delta_b / delta_min if delta_min > 0 else 0.0
        lines.append(f"{delta_b:+14,d}  {rate_b:+14,.1f}  {site}")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--outputs-dir", required=True)
    args = parser.parse_args()

    symbolizer = find_tool(
        [
            "llvm-symbolizer",
            "llvm-symbolizer-15",
            "llvm-symbolizer-14",
            "/opt/px_dev/tools/clang-*/bin/llvm-symbolizer",
        ]
    )
    nm_tool = find_tool(
        [
            "llvm-nm",
            "llvm-nm-15",
            "/opt/px_dev/tools/clang-*/bin/llvm-nm",
            "nm",
        ]
    )
    nm_table = load_nm_table(args.binary, nm_tool)
    pprof_bin = find_tool(["pprof", "google-pprof", "/opt/px_dev/tools/gperftools/bin/pprof"])

    labeled = []
    heap_candidates = (
        glob.glob(os.path.join(args.outputs_dir, "*_T*.heap"))
        + glob.glob(os.path.join(args.outputs_dir, "*_post_init.heap"))
    )
    for path in sorted(heap_candidates):
        sec = stage_seconds(path)
        if sec is not None:
            labeled.append((sec, path))
    labeled.sort(key=lambda item: item[0])

    sections: List[str] = []
    if len(labeled) >= 2:
        pairs = [(labeled[0], labeled[-1])]
        if len(labeled) >= 3:
            pairs.append((labeled[1], labeled[-1]))
        for idx in range(1, len(labeled)):
            pair = (labeled[idx - 1], labeled[idx])
            if pair not in pairs:
                pairs.append(pair)
        for (t0, p0), (t1, p1) in pairs:
            dt_min = max((t1 - t0) / 60.0, 1.0 / 60.0)
            sections.append(diff_snapshots(args.binary, symbolizer, nm_table, p0, p1, dt_min))

    if pprof_bin and len(labeled) >= 2:
        env = dict(os.environ)
        if symbolizer:
            env["PPROF_BINARY_PATH"] = symbolizer
            env["LLVM_SYMBOLIZER_PATH"] = symbolizer
        (_, first_p), (_, last_p) = labeled[0], labeled[-1]
        proc = subprocess.run(
            [pprof_bin, "-top", "-inuse_space", f"-base={first_p}", args.binary, last_p],
            env=env,
            text=True,
            capture_output=True,
            check=False,
        )
        if proc.stdout.strip():
            sections.append(
                f"=== pprof -top -inuse_space -base={os.path.basename(first_p)} "
                f"{os.path.basename(last_p)} ===\n"
                + "\n".join(proc.stdout.splitlines()[:30])
            )

    if sections:
        print("\n\n".join(sections))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
