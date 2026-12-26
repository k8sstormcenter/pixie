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

"""Unit tests for tools/private/pxl_ast_check.py."""

import json
import pathlib
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools" / "private"))

import pxl_ast_check  # noqa: E402


class PxlAstCheckTest(unittest.TestCase):
    def test_current_dx_scripts_pass(self) -> None:
        errors, _rows = pxl_ast_check.run_checks(
            [REPO_ROOT / "src" / "pxl_scripts" / "dx"],
            REPO_ROOT / "tools" / "contracts" / "ae-schema.tsv",
            REPO_ROOT / "src" / "ui" / "src" / "containers" / "live"
            / "convert-to-vega-spec" / "bar.ts",
        )
        self.assertEqual(errors, [])

    def test_schema_tsv_catches_unknown_column(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            script_dir = root / "dx" / "sample"
            script_dir.mkdir(parents=True)
            (script_dir / "sample.pxl").write_text(
                "import px\n"
                "def bad(dsn: str):\n"
                "    return px.DataFrame('dx_http', select=['bad_col'], clickhouse_dsn=dsn)\n"
                "def good(dsn: str):\n"
                "    return px.DataFrame('dx_http', select=['ts', 'status'], clickhouse_dsn=dsn)\n",
                encoding="utf-8",
            )
            schema_tsv = root / "ae-schema.tsv"
            schema_tsv.write_text(
                "table\tkind\tcolumn\ttype\n"
                "dx_http\ttable\tts\tDateTime64(3)\n"
                "dx_http\ttable\tstatus\tUInt16\n",
                encoding="utf-8",
            )
            bar_ts = (
                REPO_ROOT / "src" / "ui" / "src" / "containers" / "live"
                / "convert-to-vega-spec" / "bar.ts"
            )
            errors, rows = pxl_ast_check.run_checks([root / "dx"], schema_tsv, bar_ts)
            self.assertEqual(rows, 2)
            self.assertTrue(
                any("bad_col" in e and "dx_http" in e for e in errors),
                f"Expected bad_col error, got: {errors}",
            )
            self.assertFalse(any("status" in e for e in errors))

    def test_barchart_catches_unmapped_semantic_stackby_literal(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            script_dir = root / "dx" / "bad_bar"
            script_dir.mkdir(parents=True)
            (script_dir / "bad_bar.pxl").write_text(
                "import px\n"
                "def bars():\n"
                "    df = px.DataFrame('t')\n"
                "    df.bucket = px.select(df.x > 0, 'bound', 'subtract')\n"
                "    return df[['surface', 'bucket', 'count']]\n",
                encoding="utf-8",
            )
            (script_dir / "vis.json").write_text(
                json.dumps(
                    {
                        "globalFuncs": [
                            {"outputName": "g_bars", "func": {"name": "bars"}},
                        ],
                        "widgets": [
                            {
                                "name": "Bad Bars",
                                "globalFuncOutputName": "g_bars",
                                "displaySpec": {
                                    "@type": "types.px.dev/px.vispb.BarChart",
                                    "bar": {
                                        "value": "count",
                                        "label": "surface",
                                        "stackBy": "bucket",
                                    },
                                },
                            },
                        ],
                    }
                ),
                encoding="utf-8",
            )
            schema_tsv = root / "ae-schema.tsv"
            schema_tsv.write_text("table\tkind\tcolumn\ttype\n", encoding="utf-8")
            bar_ts = (
                REPO_ROOT / "src" / "ui" / "src" / "containers" / "live"
                / "convert-to-vega-spec" / "bar.ts"
            )
            errors, _rows = pxl_ast_check.run_checks([root / "dx"], schema_tsv, bar_ts)
            self.assertTrue(
                any("subtract" in e and "#000000" in e for e in errors),
                f"Expected #000000 unmapped literal error, got: {errors}",
            )


if __name__ == "__main__":
    unittest.main()
