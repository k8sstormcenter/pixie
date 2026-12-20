# p2filter/piiclass

PII classifier + redactor for the dx-ktls openssl-mode redactor seam. Go 1.25, standard library only.

```go
c := piiclass.New(piiclass.WithCanary(regexp.MustCompile(os.Getenv("DX_KTLS_CANARY_RE"))))
tap.Sink = &redactSink{redact: c.Redact, next: sink}   // func(b []byte) []byte — the existing seam
spans := c.Find(body)                                   // []Span{Class, Start, End, Canary, Source} for tests
```

Markers are unchanged: `<pii:CLASS>` and `<pii:CLASS:canary>`.

## Class set (pin this downstream)

| class | found by | validated by |
|---|---|---|
| `email` | floor, key, form | RFC 5321 lengths, LDH domain |
| `phone` | floor (E.164 / French plan), key, form, SQL | format only (no checksum) |
| `ccn` | floor (grouped or card-context only), key, form, SQL | Luhn + issuer network |
| `iban` | floor, key, SQL | ISO 13616 length + mod-97 |
| `ssn` | floor (French NIR), key, SQL | NIR key; key values ≥ 6 digits |
| `ipv4`, `ipv6` | floor, key | `net/netip`; public addresses only |
| `dob` | key, SQL | ISO / d.m.y / m-d-y shape |
| `name` | key, SQL | qualified key only; non-numeric |
| `address` | key, SQL | key only; ≥ 3 bytes |

`ipv6` is new relative to the 7c032cc redactor (contract extension, not a break — the evaluator is the only consumer).

Span merge policy (tested): a key span may widen an overlapping floor span to the whole value — one marker, the
key's class; a floor span never widens a key span.

## Attribution

The floor is **[go-llmflow/pii](https://github.com/go-llmflow/pii) v0.2.2** (commit `0d469a48`, 2026-11-06),
Copyright (c) 2026 **go-llmflow** (GitHub organisation; sole author `tannevaled`), **BSD 3-Clause**. It is vendored
verbatim under `internal/pii/` with its LICENSE; the only local change is a test import path. See
`internal/pii/VENDORED.md` and `NOTICE`. The BSD-3 notice must ship with the dx-ktls image's licence bundle.

## Layout

| path | what |
|---|---|
| `piiclass.go` | `Classifier`, `Find`, `Redact`, floor adapter, ccn/ip policy, span merge |
| `keyctx.go` | key-context layer: linear JSON pair scanner + key rules + validators |
| `form.go` | form/query detection, `%XX`/`+` decode, floor-on-decoded-value pre-pass |
| `sql.go` | INSERT column→value and UPDATE `col='v'` context for the pg hop |
| `internal/pii/` | vendored [go-llmflow/pii](https://github.com/go-llmflow/pii) v0.2.2 (BSD-3, LICENSE kept) with its tests |
| `testdata/gen_corpus.py` → `testdata/corpus.jsonl` | synthetic regression corpus (no real data) |
| `gate_test.go` | precision/recall/collateral/throughput gate over the corpus |

Drop-in for the dx repo: move to `internal/piiclass`, rewrite the import `px.dev/pixie/src/shared/p2filter/piiclass/internal/pii` → `<module>/internal/piiclass/internal/pii`.

## Measured (`go test -run Gate -v`, `go test -bench Redact`, single thread, EPYC-Rome)

- synthetic gate, 360 bodies: precision 1.000 / recall 1.000 on all nine classes, collateral 60 B, 18.5 MB/s
- dense 16 KiB JSON body (140 values): 1.09 ms, 14.8 MB/s, 95 KB/op — ~3.4× the 4.3 MB/s budget (270 × 16 KiB/s)
- real-traffic bench (400 commons-grid bodies, separate harness): floor+key 1.00 precision on 8/9 classes

## Rules encoded as tests

- bare `"name"` is not a person key (titles); a qualifier is required (`owner_name`, `first_name`, …)
- `*_hash`, `*_hmac`, `*_digest`, `*_token` fields are never PII; `*_id` fields are identifiers (except `national_id`)
- a Luhn-valid bare digit run is a card only when grouped or next to a card-ish key/word (ids, ns timestamps)
- a digit run glued to `-` is a UUID segment, never a card
- private / loopback / link-local addresses are not PII
- form values are redacted whole (`email=<pii:email>`), never the bytes around them

## Known gaps (out of scope here)

- national phone formats in free text (found only via a key or SQL column)
- compressed bodies: decompress before the seam
- a value split by `DX_KTLS_PAYLOAD_MAX` truncation
- SQL: only INSERT/UPDATE string literals get column context; pg extended-protocol bind parameters (often binary/typed) are left to the floor, so a national phone or a name bound as `$n` is missed
- free-text names/addresses without a key: no NER
- phase 2: optional external field declarations extending the compiled-in key rules
