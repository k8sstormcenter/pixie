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

"""Check PxL scripts under src/pxl_scripts/dx/ for AST constructs unsupported by PxL."""

import ast
import pathlib
import sys


def main() -> int:
    root = (
        pathlib.Path(sys.argv[1])
        if len(sys.argv) > 1
        else pathlib.Path("src/pxl_scripts/dx")
    )
    errors = []
    for path in sorted(root.rglob("*.pxl")):
        tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
        for node in ast.walk(tree):
            if isinstance(node, ast.BoolOp) and len(node.values) > 2:
                errors.append(
                    f"{path}:{node.lineno}: {type(node.op).__name__} has"
                    f" {len(node.values)} operands (PxL requires binary BoolOp)"
                )
            elif (
                isinstance(node, ast.BinOp)
                and isinstance(node.op, ast.Add)
                and (
                    isinstance(node.left, ast.List)
                    or isinstance(node.right, ast.List)
                )
            ):
                errors.append(
                    f"{path}:{node.lineno}: list concatenation with '+'"
                    " is unsupported in PxL"
                )
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
