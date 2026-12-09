---
session: Lucien C++ backend port
session_id: ses_e4909094affekvmMDoy40CAqh0
tag: lucien, cpp-port, golden-corpus
---

# Golden corpus: data-compatibility fixture

These note files are a data-compatibility fixture for the C++ port.
`docs/CPP-FAST-PATH-PLAN.md` superseded the byte-parity regime of
`docs/CPP-PORT-PLAN.md`: the store codec must read each file and
round-trip it IDEMPOTENTLY (parse, re-serialize, parse again,
identical), but byte-identity with Go's encoder is NOT the contract —
RFC 8259 output with HTML-significant characters raw. They were
produced by the real Go store and worker, not hand-written.

## Provenance

- Generated 2026-12-06 by `tests/golden/main.go` (committed in the same
  slice), on branch `cpp-port`.
- Toolchain: go1.27.4-X:nodwarf5 linux/amd64.
- Audio fixture: `tests/fixtures/sample.m4a` (23,259 bytes), transcribed by
  `stub_whisper` in `ok` mode, so the transcript entry reads "stub transcript".
- Generation is in-process through `notestore` and `worker`; the store is the
  only writer of note files (DESIGN.md 2), so these bytes are exactly what
  the production HTTP API writes.

## Regenerate

From the repository root, with the Go tree still alive:

```sh
go build -o /tmp/golden-gen ./tests/golden
go build -o /tmp/stub_whisper ./tests/stubs/stub_whisper
/tmp/golden-gen -stub-bin /tmp/stub_whisper -out cpp/testing/golden
```

Regeneration produces new ULIDs and timestamps; that is expected. Only the
format rules below must stay identical.

## Files and what each pins

| File | Scenario | Pins |
|---|---|---|
| `text-pristine.json` | untouched text note | nulls everywhere optional, `tags: []`, whole-second timestamps |
| `text-patched.json` | tagged text note, then a priority edit | tag objects `{name, by}`, edited priority, content hash unchanged (only entry edits rehash) |
| `html-escaped.json` | text note carrying `<`, `>`, `&`, quotes and non-ASCII | Go-era HTML-escaped bytes (`\u003c`, `\u003e`, `\u0026`): the codec must PARSE them; our output emits them raw (rule 8) |
| `audio-transcribed.json` | audio note walked through the worker | transcript entry `{id, ts, kind, text}`, parked `step: tag`, buffers already deleted |
| `trashed-note.json` | deleted note, copied from `.trash/` | a deleted note keeps its last state; deletion is the move, not a field change |

## Format rules the C++ codec must reproduce

1. Two-space indented JSON, terminating newline at end of file.
2. Field order equals the Go struct order listed in plan section 3.3.
3. Timestamps are whole-second RFC 3339 with `Z` and no fraction: the store
   truncates every clock value to the second. If a fractional timestamp ever
   appears (hand-edited files, future code), Go's encoder strips trailing
   zeros of the fraction; the C++ formatter must mimic that as a defensive
   rule the corpus cannot exercise.
4. Optional fields are always present as explicit `null` when unset.
5. Empty collections serialize as `[]`, never `null` (`tags`, `entries`,
   `resaved`). Every store write path allocates or guards the collections, so store-produced files
   never carry null collections; the goldens pin the `[]` side and the null
   side is defensive.
6. `dedup.content_hash` carries the `sha256:` prefix. Only entry edits
   recompute it; state, tag and priority edits leave it untouched.
7. Ids are 26-character uppercase Crockford base32 ULIDs.
8. Go's encoder escaped `<`, `>` and `&` as `\u003c`, `\u003e` and
   `\u0026` (and U+2028/U+2029 likewise). The fast-path contract
   RETIRED reproducing that: the C++ codec emits these characters RAW
   (RFC 8259). `html-escaped.json` therefore pins the INPUT side — the
   codec must parse Go-era escapes — and codec_test.cc's
   AngleBracketsAndAmpersandStayRaw pins the output side. Non-ASCII
   text passes through as UTF-8.
