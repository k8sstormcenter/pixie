#!/usr/bin/env python3
"""Check PxL scripts under src/pxl_scripts/dx/ for AST constructs unsupported by PxL."""

import ast
import pathlib
import sys


def main() -> int:
    root = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else pathlib.Path("src/pxl_scripts/dx")
    errors = []
    for path in sorted(root.rglob("*.pxl")):
        tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
        for node in ast.walk(tree):
            if isinstance(node, ast.BoolOp) and len(node.values) > 2:
                errors.append(
                    f"{path}:{node.lineno}: {type(node.op).__name__} has {len(node.values)} operands (PxL requires binary BoolOp)"
                )
            elif (
                isinstance(node, ast.BinOp)
                and isinstance(node.op, ast.Add)
                and (isinstance(node.left, ast.List) or isinstance(node.right, ast.List))
            ):
                errors.append(f"{path}:{node.lineno}: list concatenation with '+' is unsupported in PxL")
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
