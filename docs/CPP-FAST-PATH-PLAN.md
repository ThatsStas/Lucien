---
session: Lucien C++ backend port
session_id: ses_e4909094affekvmMDoy40CAqh0
tag: lucien, cpp-port, fast-path-plan
---

# Lucien C++ fast-path plan

Written for Stas: a C++ developer who owns the system but does not read Go.
Supersedes the parity regime of `CPP-PORT-PLAN.md` phases 4-6.

Status (2026-12-09): S1 and S2 DONE. S1 retired the parity layer (codec,
api/json and server.cc rewritten onto nlohmann and chrono; server.cc
2092 -> ~1080 lines), the api and codec test suites rewritten to our
contracts. S2 landed the mutation routes (append JSON + multipart audio,
patch with the 409-conflict current-note body, delete, admin reindex)
with the int64 priority carrier; the api suite stands at 29 tests. The
triple gate is green after both slices (plain 14/14, ASan 10/10, TSan
14/14; api 29/29, codec 26/26, store 89/89; difftest passes as a
semantic-equality gate). S3 and S4 are DONE. S3 landed the worker
pipeline (chain runner, whisper adapter with 4xx-permanent /
5xx-transport-malformed-retryable classification, backoff with the 1s
floor, boot recovery, event-driven loop), the stub whisper as library
+ binary, the real process wiring in app/main.cc, and the JSON
depth-budget guard at every parse site (cpp/jsonutil). S4 ran the
acceptance walkthrough (cpp/testing/acceptance.sh) against the real
binaries: 9/9 pass, report in docs/ACCEPTANCE-CPP.md. Feature
reviews: the API surface closed; the worker pipeline closed after two
fix rounds (UTF-8 sanitizer accumulator, stream payload cap, depth
guard). Gate state: plain 16/16, ASan 11/11, TSan 16/16; api 39/39,
worker 20/20, jsonutil 9/9, store 89/89. Whole-system review closed
(discovery-starvation fix + index-reconcile heal, each pinned with a
witnessed falsification). cpp-port merged into main locally
(fast-forward, 39 commits, tip 2d44d05); Stas pushes. Go-tree
retirement decision handed to Stas with the merge report.

RETIREMENT EXECUTED (2026-12-09, Stas's ruling: "the project has to
look like it's C++ only"): the Go tree (cmd/, internal/, tests/,
go.mod, go.sum) is deleted; the C++ packages are promoted from cpp/
to the repository root, which is now the Bazel workspace (module
renamed lucien_cpp -> lucien); the root BUILD.bazel exposes the main
entry point //:lucien; the audio fixture moved to
testing/fixtures/sample.m4a; README, FRONTEND-DESIGN, GOTO-CXX-MAP
and the acceptance script point at the new layout. Known loose end:
the committed web e2e harness (web/tests/e2e/server/global-setup.ts)
still builds ./cmd/lucien; the parked uncommitted harness changes
address it and await Stas's word to commit.

## 0. Directive (2026-12-08, Stas)

Drop the 1:1 Go parity. This is a greenfield project: we define our own
requirements and contracts. Only high-level feature parity with the Go
system matters. Reviews happen per finished feature, not per individual
change. Lean on libraries. Plan by tomorrow; execution follows Stas's go.

Quality bar is UNCHANGED (Stas clarification, same night): the target of
retirement is Go EMULATION — the stdlib's accidental behaviors, sentence
texts, byte quirks — not rigor. Our contracts must be principled (a
defined error taxonomy, canonical timestamp handling, schema-enforcing
tests), validation and the worker chain implemented COMPLETELY, gates and
RED/GREEN kept. Fast means no wasted ceremony, not sloppy code.

## 1. Feature inventory (the whole system, high level)

An authenticated personal-notes backend:

1. Nine HTTP routes: health; note list with filters; note get; tag cloud;
   note create (JSON text or multipart audio); append (text or audio);
   patch (state/tags/priority/remind/defer/entry-edit with optimistic
   concurrency); delete; admin reindex.
2. Persistence: one JSON file per note plus audio buffers on disk, git
   committed per content mutation, FTS5 search index over the notes.
3. Identity: ULIDs. Config: TOML. Auth: per-client bearer tokens.
4. Worker chain: claim pending notes, transcribe audio via a whisper
   adapter (HTTP multipart, 10-minute timeout, 4xx permanent / 5xx
   retryable), embed, exponential backoff with retry cap, batch of 32
   oldest-first, condition-variable wakes.
5. A stub whisper server for development and tests.

Everything else in the current C++ tree exists to mimic Go's byte-level
behavior, not to deliver these features.

## 2. Our contracts (replacing Go parity)

- **API shape**: same routes, same high-level JSON shapes
  (`{"id": ...}` on success, `{"error": "..."}` on failure). Error texts
  are OURS: short, plain, consistent. No Go sentence replication.
- **Input JSON**: strict RFC 8259 via nlohmann. Duplicate keys: last
  wins (nlohmann behavior, documented). Field names: exact lowercase,
  no case folding. Ill-formed UTF-8: 400. Trailing garbage: 400.
- **Timestamps**: written as RFC3339 UTC with whole seconds. Read
  LENIENTLY: fractional seconds and numeric offsets accepted (existing
  Go-era note files must parse).
- **Note files**: nlohmann `ordered_json` serialization, fixed field
  order, schema IDENTICAL to the Go schema (field names, types, nesting).
  Bytes will differ from Go-era files; meaning does not.
- **Validation**: product rules stay (six states, priority -20..19,
  non-blank text, tag name/by rules, audio extension whitelist,
  max_upload_mb). Error ORDER is ours: simple, documented, first-fails-wins.
- **Query durations**: integer plus suffix (ns us ms s m h d), nothing
  Go-exotic.
- **Git history**: one commit per content mutation, bookkeeping commits
  separate. Unchanged feature.

## 3. Retirement list (parity machinery, with measured sizes)

| Component | Now | Replacement | Est. |
|---|---|---|---|
| server.cc scanners (ScanValueExtent, ScanFirstValue, ScanObjectMembers, ScanArrayElements, UnescapeJsonString, RawNumericLiteral) | ~450 ln | nlohmann parse | 0 |
| server.cc SanitizeJsonBody + AppendUtf8 (Go lax-UTF-8 repair) | ~140 ln | contract: reject ill-formed UTF-8 | 0 |
| server.cc hand-rolled decode walk (CreateJsonReq, MatchJsonField, StepCreateMember, DecodeCreateJSON) | ~250 ln | nlohmann typed extraction | ~60 |
| server.cc raw-span tags tokenizer (ParseTagsFromRaw et al.) | ~150 ln | nlohmann tags parse | ~40 |
| server.cc AsciiIEqual fold matching | ~45 ln | exact field names | 0 |
| server.cc AtoiGo / ParseDurationGo / GoFilenameExt / priority-gate choreography | ~215 ln | strtoll + simple duration/ext/range logic | ~50 |
| api/json.cc + json.h (hand-built emitters) | ~335 ln | fold into codec serializer | ~0 |
| codec.cc civil-calendar math + DecodeUtf8 + Go zero-time/Nano trimming | ~115 ln | chrono calendar + fixed epoch | ~25 |
| codec.cc ParseTimestampCore (Go RFC3339 replica) | ~120 ln | thin chrono parser, lenient read | ~40 |
| codec.cc hand-rolled serializer (Emit*/SerializeNote) | ~215 ln | ordered_json | ~60 |
| testing/difftest byte-identity harness | ~1720 ln | schema-validation tests | ~150 |
| server_test.cc parity pins (texts, lax-input, dup-keys, oversize envelope) | ~600 ln | feature tests, our envelopes | ~200 |

Production tree: 7,887 ln -> est. ~5,300. Test tree: ~7,700 -> est.
~4,800. The api package drops from 3.3x the Go original to roughly 1x.

## 4. What survives (features, unchanged in spirit)

- Auth block (constant-time token compare, hex decode, client matching).
- Route handlers for health/list/tags/get (thin rewrites only where they
  call retired helpers).
- Store: file persistence, git commits, buffers, ULIDs, all validation
  product rules. store.cc stays as-is except error-text simplification.
- Index: FTS5 layer, untouched.
- Config (toml++), logging (spdlog), SHA256 (PicoSHA2), HTTP (httplib),
  JSON (nlohmann): the library stack, now used MORE freely.

## 5. Data compatibility

Existing note files were written by the Go backend. The deserializer
(schema-identical, lenient timestamp read) consumes them unchanged. New
writes use our format. No data migration step; the git history keeps the
old bytes forever.

## 6. Execution sequence

1. **S1 slimming** (one session): DONE 2026-12-09. Parity layer retired
   per section 3, api tests rewritten to our contracts, error envelope
   texts redefined. Triple bazel gate green.
2. **S2 remaining routes**: DONE 2026-12-09. append (text+audio), patch
   (incl. 409 conflict with the current note), delete, reindex. Thin:
   nlohmann decode + already-ported store calls. Triple gate green.
3. **FEATURE REVIEW 1**: the whole API surface, one fresh reviewer,
   feature-level brief. Fix findings, re-gate.
4. **S3 worker pipeline** (one session): chain runner, whisper adapter,
   stub_whisper port (196 ln Go), backoff/retry/batch/wake per section 1.
   Gate: triple gate + worker suites.
5. **FEATURE REVIEW 2**: worker pipeline.
6. **S4 acceptance** (half session): acceptance script against the C++
   binary, docs update (README, plan status), Go-tree retirement decision
   handed to Stas.
7. **FEATURE REVIEW 3 + merge**: whole-system review, then merge
   `cpp-port` into main locally. Stas pushes.

## 7. Process (per Stas's directive)

- Mechanical gates stay per slice: plain + ASan + TSan bazel runs. They
  are cheap and they catch real defects (this week's ASan incident and
  three parity bugs were gate/review catches, not luck).
- Judgment reviews move to the three feature boundaries above. No
  per-change review rounds anymore.
- RED-first tests and minimal GREEN stay per slice: they are the fastest
  defect locator, not bureaucracy.

## 8. What we consciously lose (disclosed)

- Error texts differ from Go's. Any consumer matching on Go's exact
  strings breaks; the web frontend displays errors generically (checked:
  it renders `error.error`), so impact is nil in practice.
- Ill-formed UTF-8 input is rejected (Go substituted U+FFFD). Our
  clients emit valid UTF-8.
- Duplicate JSON keys merge silently (Go walked occurrences). Adversarial
  input only.
- Note-file bytes differ from Go-era files (schema identical). Falling
  back to the Go backend on migrated data still works: the Go parser
  reads our files too, schema permitting. Timestamps we write lack
  fractional seconds; Go reads that fine.
- The golden-corpus byte-identity guarantee is gone; schema tests replace
  it. This is the single biggest philosophical loss and it is the point
  of the directive.