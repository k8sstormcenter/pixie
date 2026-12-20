# Vendored: github.com/go-llmflow/pii

| | |
|---|---|
| upstream | https://github.com/go-llmflow/pii |
| version | v0.2.2 (tag), commit 0d469a486c02cb44174fbd0baac016f483838404, 2026-11-06 |
| author / owner | GitHub organisation **go-llmflow** ("High-performance LLM inference and serving in Go"); sole contributor `tannevaled` |
| licence | BSD 3-Clause, Copyright (c) 2026, go-llmflow — see LICENSE in this directory (kept verbatim) |
| files | pii.go, recognisers.go, runs.go, LICENSE, the upstream tests and testdata, internal/labelled |
| why vendored | upstream declares `go 1.27.3`; dx builds with Go 1.25, which refuses a dependency with a newer go line. The code itself is 1.25-clean. |

## Local modifications

- test files: import path `github.com/go-llmflow/pii/internal/labelled` → `px.dev/pixie/src/shared/p2filter/piiclass/internal/pii/internal/labelled`
- nothing else. Re-sync: copy the three source files + tests from the upstream tag, re-apply the import rewrite, run `go test ./internal/pii/...`.

BSD-3 obligations (met): the copyright notice, the conditions and the disclaimer stay with the source and must
ship with binary distributions (dx-ktls image: include this directory's LICENSE in the image's licence bundle);
the go-llmflow name is not used to endorse this product.
