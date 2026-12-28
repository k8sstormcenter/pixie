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

"""Check PxL scripts under src/pxl_scripts/dx/ for AST and contract issues."""

import argparse
import ast
from collections.abc import Mapping
import json
import pathlib
import re
import sys
from typing import Dict, List, Optional, Set, Tuple

HEX_COLOR_RE = re.compile(r"^#[0-9a-fA-F]{6}$")
LINE_STATUS_LITERALS = {"sbob_entry", "subtract"}


def load_schema_tsv(schema_path: pathlib.Path) -> Tuple[Dict[str, Set[str]], int]:
    """Load 4-column ae-schema.tsv -> ({table: {col, ...}}, row_count)."""
    tables: Dict[str, Set[str]] = {}
    if not schema_path.is_file():
        return tables, 0
    row_count = 0
    for raw_line in schema_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        parts = raw_line.split("\t")
        if len(parts) != 4:
            continue
        table, _kind, column, _col_type = (p.strip() for p in parts)
        if table == "table" and column == "column":
            continue
        tables.setdefault(table, set()).add(column)
        row_count += 1
    return tables, row_count


def parse_bar_ts(bar_ts_path: pathlib.Path) -> Tuple[Dict[str, str], Dict[str, Set[str]], List[str]]:
    """Parse SEMANTIC_COLORS and semanticFields from bar.ts."""
    errors: List[str] = []
    colors: Dict[str, str] = {}
    fields: Dict[str, Set[str]] = {}
    if not bar_ts_path.is_file():
        return colors, fields, [f"{bar_ts_path}: file not found"]

    text = bar_ts_path.read_text(encoding="utf-8")

    colors_match = re.search(
        r"const\s+SEMANTIC_COLORS\s*:\s*Record<string,\s*string>\s*=\s*\{(.*?)\};",
        text,
        re.DOTALL,
    )
    if not colors_match:
        errors.append(f"{bar_ts_path}: could not parse SEMANTIC_COLORS")
    else:
        for key, val in re.findall(
            r"['\"]?([A-Za-z0-9_]+)['\"]?\s*:\s*['\"](#[0-9a-fA-F]+)['\"]",
            colors_match.group(1),
        ):
            colors[key] = val.lower()

    fields_match = re.search(
        r"const\s+semanticFields\s*:\s*Record<string,\s*string\[\]>\s*=\s*\{(.*?)\};",
        text,
        re.DOTALL,
    )
    if not fields_match:
        errors.append(f"{bar_ts_path}: could not parse semanticFields")
    else:
        for field_name, items_raw in re.findall(
            r"['\"]?([A-Za-z0-9_]+)['\"]?\s*:\s*\[(.*?)\]",
            fields_match.group(1),
            re.DOTALL,
        ):
            items = set(re.findall(r"['\"]([^'\"]+)['\"]", items_raw))
            fields[field_name] = items

    for field_name, items in sorted(fields.items()):
        for item in sorted(items):
            color = colors.get(item)
            if not color or not HEX_COLOR_RE.match(color) or color == "#000000":
                errors.append(
                    f"{bar_ts_path}: semanticFields[{field_name!r}] entry {item!r}"
                    f" maps to invalid or #000000 color {color!r}"
                )

    return colors, fields, errors


def check_pxl_ast(path: pathlib.Path, tree: ast.AST) -> List[str]:
    """Check a PxL AST for constructs unsupported by PxL."""
    errors: List[str] = []
    for node in ast.walk(tree):
        if isinstance(node, ast.BoolOp) and len(node.values) > 2:
            errors.append(
                f"{path}:{node.lineno}: {type(node.op).__name__} has"
                f" {len(node.values)} operands (PxL requires binary BoolOp)"
            )
        elif (
            isinstance(node, ast.BinOp)
            and isinstance(node.op, ast.Add)
            and (isinstance(node.left, ast.List) or isinstance(node.right, ast.List))
        ):
            errors.append(
                f"{path}:{node.lineno}: list concatenation with '+' is unsupported in PxL"
            )
    return errors


def _extract_table_name(call: ast.Call, kw_map: Mapping[str, ast.AST]) -> Optional[str]:
    if call.args and isinstance(call.args[0], ast.Constant) and isinstance(call.args[0].value, str):
        return call.args[0].value
    table_node = kw_map.get("table")
    if isinstance(table_node, ast.Constant) and isinstance(table_node.value, str):
        return table_node.value
    return None


def check_clickhouse_projections(
    path: pathlib.Path,
    tree: ast.AST,
    schema: Dict[str, Set[str]],
    enforce_schema: bool,
) -> List[str]:
    """Validate ClickHouse px.DataFrame(..., select=[...]) projections."""
    errors: List[str] = []
    for node in ast.walk(tree):
        if not (
            isinstance(node, ast.Call)
            and isinstance(node.func, ast.Attribute)
            and node.func.attr == "DataFrame"
        ):
            continue
        kw_map = {kw.arg: kw.value for kw in node.keywords if kw.arg}
        table = _extract_table_name(node, kw_map)
        is_clickhouse = "clickhouse_dsn" in kw_map or (
            enforce_schema and table is not None and table in schema and "select" in kw_map
        )
        if not is_clickhouse or "select" not in kw_map:
            continue

        sel_node = kw_map["select"]
        if not isinstance(sel_node, ast.List) or not sel_node.elts:
            errors.append(
                f"{path}:{node.lineno}: ClickHouse px.DataFrame select= must be a"
                " non-empty list of string literals"
            )
            continue

        cols: List[str] = []
        bad_elt = False
        for elt in sel_node.elts:
            if isinstance(elt, ast.Constant) and isinstance(elt.value, str):
                cols.append(elt.value)
            else:
                errors.append(
                    f"{path}:{node.lineno}: ClickHouse px.DataFrame select= entries"
                    " must be string literals"
                )
                bad_elt = True
        if bad_elt or not enforce_schema:
            continue

        if table is None:
            continue
        if table not in schema:
            errors.append(
                f"{path}:{node.lineno}: ClickHouse relation {table!r} not found"
                " in ae-schema.tsv"
            )
            continue
        known_cols = schema[table]
        for col in cols:
            if col not in known_cols:
                errors.append(
                    f"{path}:{node.lineno}: unknown ClickHouse column {col!r}"
                    f" in relation {table!r} (not in ae-schema.tsv)"
                )
    return errors


def _extract_str_literals(expr: ast.AST) -> Set[str]:
    """Collect string literals that can be produced by an expression."""
    out: Set[str] = set()
    if isinstance(expr, ast.Constant) and isinstance(expr.value, str):
        out.add(expr.value)
    elif (
        isinstance(expr, ast.Call)
        and isinstance(expr.func, ast.Attribute)
        and expr.func.attr == "select"
        and len(expr.args) >= 3
    ):
        out.update(_extract_str_literals(expr.args[1]))
        out.update(_extract_str_literals(expr.args[2]))
    elif isinstance(expr, ast.IfExp):
        out.update(_extract_str_literals(expr.body))
        out.update(_extract_str_literals(expr.orelse))
    return out


def _collect_call_graph(
    funcs: Dict[str, ast.FunctionDef],
    entry_name: str,
) -> List[ast.FunctionDef]:
    """Collect entry function and reachable local _helper functions."""
    visited: Set[str] = set()
    result: List[ast.FunctionDef] = []
    stack = [entry_name]
    while stack:
        name = stack.pop()
        if name in visited or name not in funcs:
            continue
        visited.add(name)
        fn = funcs[name]
        result.append(fn)
        for node in ast.walk(fn):
            if (
                isinstance(node, ast.Call)
                and isinstance(node.func, ast.Name)
                and node.func.id.startswith("_")
                and node.func.id in funcs
            ):
                stack.append(node.func.id)
    return result


def _collect_attr_string_assignments(
    fn_list: List[ast.FunctionDef],
) -> Dict[str, Set[str]]:
    """Collect df.<attr> = '<literal>' (and px.select literals) per attr."""
    assigned: Dict[str, Set[str]] = {}
    for fn in fn_list:
        for node in ast.walk(fn):
            if isinstance(node, ast.Assign):
                vals = _extract_str_literals(node.value)
                if not vals:
                    continue
                for target in node.targets:
                    if isinstance(target, ast.Attribute):
                        assigned.setdefault(target.attr, set()).update(vals)
    return assigned


def _extract_returned_columns(entry_fn: ast.FunctionDef) -> Optional[Set[str]]:
    """Best-effort static column set from explicit return df[[...]] / agg(...)."""
    for node in entry_fn.body:
        if not isinstance(node, ast.Return) or node.value is None:
            continue
        ret = node.value
        if (
            isinstance(ret, ast.Subscript)
            and isinstance(ret.slice, ast.List)
            and all(
                isinstance(e, ast.Constant) and isinstance(e.value, str)
                for e in ret.slice.elts
            )
        ):
            return {
                e.value for e in ret.slice.elts
                if isinstance(e, ast.Constant) and isinstance(e.value, str)
            }
    return None


def _vis_output_to_func(vis: dict) -> Dict[str, str]:
    mapping: Dict[str, str] = {}
    for gf in vis.get("globalFuncs", []):
        out = gf.get("outputName") or gf.get("outputPrefix")
        fname = gf.get("func", {}).get("name")
        if out and fname:
            mapping[out] = fname
    for fn in vis.get("funcs", []):
        out = fn.get("outputPrefix") or fn.get("outputName")
        fname = fn.get("func", {}).get("name")
        if out and fname:
            mapping[out] = fname
    return mapping


def check_vis_bar_charts(
    vis_path: pathlib.Path,
    pxl_path: pathlib.Path,
    funcs: Dict[str, ast.FunctionDef],
    semantic_fields: Dict[str, Set[str]],
) -> List[str]:
    """Validate vis.json BarChart stackBy/value/label against sibling .pxl."""
    errors: List[str] = []
    try:
        vis = json.loads(vis_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        return [f"{vis_path}: invalid JSON: {exc}"]

    out_to_func = _vis_output_to_func(vis)
    for widget in vis.get("widgets", []):
        ds = widget.get("displaySpec", {})
        if not str(ds.get("@type", "")).endswith("BarChart"):
            continue
        bar = ds.get("bar")
        if not isinstance(bar, dict) or not bar.get("stackBy"):
            continue

        out_name = widget.get("globalFuncOutputName", "")
        stack_by = str(bar.get("stackBy", ""))
        value_col = str(bar.get("value", ""))
        label_col = str(bar.get("label", ""))
        func_name = out_to_func.get(out_name)
        if not func_name or func_name not in funcs:
            errors.append(
                f"{vis_path}: BarChart widget {widget.get('name', out_name)!r}"
                f" references unresolved function {out_name!r} in {pxl_path}"
            )
            continue

        entry_fn = funcs[func_name]
        ret_cols = _extract_returned_columns(entry_fn)
        if ret_cols is not None:
            for col in (stack_by, value_col, label_col):
                if col and col not in ret_cols:
                    errors.append(
                        f"{vis_path}: BarChart widget {widget.get('name', out_name)!r}"
                        f" expects column {col!r}, missing from {pxl_path}:{func_name}"
                        f" return columns {sorted(ret_cols)}"
                    )

        call_graph = _collect_call_graph(funcs, func_name)
        attr_vals = _collect_attr_string_assignments(call_graph)

        if stack_by in semantic_fields:
            allowed = semantic_fields[stack_by]
            assigned = attr_vals.get(stack_by, set())
            for val in sorted(assigned):
                if val not in allowed:
                    errors.append(
                        f"{vis_path}: BarChart widget {widget.get('name', out_name)!r}"
                        f" stackBy={stack_by!r} has unmapped literal {val!r} in"
                        f" {pxl_path}:{func_name} (renders as #000000; allowed:"
                        f" {sorted(allowed)})"
                    )

        if stack_by == "bucket":
            line_status_vals = attr_vals.get("line_status", set())
            if line_status_vals & LINE_STATUS_LITERALS and "bucket" not in attr_vals:
                errors.append(
                    f"{vis_path}: BarChart widget {widget.get('name', out_name)!r}"
                    f" uses stackBy='bucket' but {pxl_path}:{func_name} produces"
                    f" 'line_status' values {sorted(line_status_vals)}"
                )
    return errors


def run_checks(
    targets: List[pathlib.Path],
    schema_tsv: pathlib.Path,
    bar_ts: pathlib.Path,
) -> Tuple[List[str], int]:
    """Run all AST and contract checks and return (errors, schema_row_count)."""
    errors: List[str] = []
    schema, schema_rows = load_schema_tsv(schema_tsv)
    enforce_schema = schema_rows > 0
    if not enforce_schema:
        print(
            f"[pxl-ast-check] {schema_tsv} has 0 rows (placeholder);"
            " skipping column check"
        )

    _colors, semantic_fields, bar_errors = parse_bar_ts(bar_ts)
    errors.extend(bar_errors)

    pxl_files: Set[pathlib.Path] = set()
    vis_files: Set[pathlib.Path] = set()
    for target in targets:
        if target.is_file():
            if target.suffix == ".pxl":
                pxl_files.add(target)
                vis = target.parent / "vis.json"
                if vis.is_file():
                    vis_files.add(vis)
            elif target.name == "vis.json":
                vis_files.add(target)
        elif target.is_dir():
            pxl_files.update(target.rglob("*.pxl"))
            vis_files.update(target.rglob("vis.json"))

    pxl_cache: Dict[pathlib.Path, Dict[str, ast.FunctionDef]] = {}
    for path in sorted(pxl_files):
        tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
        errors.extend(check_pxl_ast(path, tree))
        errors.extend(check_clickhouse_projections(path, tree, schema, enforce_schema))
        pxl_cache[path] = {
            node.name: node
            for node in tree.body
            if isinstance(node, ast.FunctionDef)
        }

    for vis_path in sorted(vis_files):
        pxl_candidates = sorted(vis_path.parent.glob("*.pxl"))
        if not pxl_candidates:
            continue
        pxl_path = pxl_candidates[0]
        if pxl_path not in pxl_cache:
            tree = ast.parse(pxl_path.read_text(encoding="utf-8"), filename=str(pxl_path))
            pxl_cache[pxl_path] = {
                node.name: node
                for node in tree.body
                if isinstance(node, ast.FunctionDef)
            }
        errors.extend(
            check_vis_bar_charts(vis_path, pxl_path, pxl_cache[pxl_path], semantic_fields)
        )

    return errors, schema_rows


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "targets",
        nargs="*",
        default=["src/pxl_scripts/dx"],
        help="Root directories or PxL files to check",
    )
    parser.add_argument(
        "--schema-tsv",
        default="tools/contracts/ae-schema.tsv",
        help="Path to canonical 4-column ae-schema.tsv contract",
    )
    parser.add_argument(
        "--bar-ts",
        default="src/ui/src/containers/live/convert-to-vega-spec/bar.ts",
        help="Path to UI Vega bar chart compiler (bar.ts)",
    )
    args = parser.parse_args(argv)
    errors, _rows = run_checks(
        [pathlib.Path(t) for t in args.targets],
        pathlib.Path(args.schema_tsv),
        pathlib.Path(args.bar_ts),
    )
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
