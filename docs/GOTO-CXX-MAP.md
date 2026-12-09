---
session: Lucien C++ backend port
session_id: ses_e4909094affekvmMDoy40CAqh0
tag: lucien, cpp-port, map
---

# Go to C++ Map

Historical cross-reference. The Go backend was retired 2026-12-09: its
tree (`cmd/`, `internal/`, `tests/`, `go.mod`) was deleted from the
repository and the C++ backend, formerly under `cpp/`, was promoted to
the repository root. Every row below reached **landed** before the
retirement; the map is kept as the record of what replaced what, and
the Go-side line numbers refer to the tree as it stood at deletion.

Every line count and line number below was read from the tree on 2026-12-06 at
branch `cpp-port`, commit `953484a`.

## Build and environment

- Bazel workspace root: the repository root (`MODULE.bazel` lives
  there; the C++ packages were promoted from `cpp/` on 2026-12-09).
  Bazel version pinned to 9.3.3 by `.bazelversion`; the multi-version
  wrapper at `/usr/bin/bazel` honors it.
- The system JDK is 27 and crashes the Bazel server. Export
  `JAVA_HOME=/usr/lib/jvm/java-21-openjdk` before every bazel invocation.
- Gate commands, run from the repository root:
  `bazel build //...` and `bazel test //... --nocache_test_results`.
- Configs in `.bazelrc`: warnings are errors by default; `--config=asan`
  and `--config=tsan` build the sanitizer variants (plan section 6).
- Language baseline C++23, pinned by `--cxxopt=-std=c++23` and proven by
  `app/baseline_test.cc`.

## Module map

| Go source | Lines | C++ target | Status | DESIGN.md | Responsibility |
|---|---|---|---|---|---|
| `cmd/lucien/main.go` | 145 | `cpp/app` | landed | 3.1 | flags, wiring order, `addr=` stderr contract, signals, shutdown |
| `internal/config/config.go` | 191 | `cpp/config` | landed | 12 | typed TOML config, defaults, validation; toml++ (BCR 3.4.0.bcr.1) plays BurntSushi's role, port notes in plan phase 1 |
| `internal/notestore/note.go` | 175 | `cpp/domain` | landed | 3.2 | note schema types and validation rules; `QuoteGo` exported for the store's sentinel messages (ContentHash landed with `cpp/store`) |
| `internal/notestore/store.go` | 817 | `cpp/store` | landed | 3.1, 10 | JSON codec (landed: `cpp/store/codec`; schema-identical `ordered_json` serialization with fixed field order, whole-second RFC3339 stamps, lenient timestamp read; byte-parity retired per the fast-path plan, the golden corpus is a data-compatibility fixture), atomic writes (landed: `cpp/store/writer`), ContentHash (landed: `cpp/store/content_hash`), Init/Create/Read/All + persist order (landed: `cpp/store/store`, one mutex serializing all public ops — disclosed hardening vs Go's bare MonotonicEntropy), append family (landed: `cpp/store/store`, AppendText/AppendAudio with buffer numbering and the transcription gate), Edit/Patch (landed: `cpp/store/store`, optimistic concurrency with the stale-carrier note, no-op detection, wake-free commits), Delete (landed: `cpp/store/store`, JSON+buffers to `.trash/` with alternating-path commits, no rollback, trash-retention GC pending for phase 4), worker transitions (landed: `cpp/store/store`, Claim/CompleteStep/FailStep with the DESIGN.md 10 commit/wake split), buffer helpers + ResetToPending + SupportedAudioExt (landed: `cpp/store/store`, parseBufferName/AudioBuffers/ReadBuffer/DeleteBuffers/ResetToPending/SupportedAudioExt worker-support cluster), logging (landed: the `log::Logger` seam in `cpp/log`, spdlog-backed default, the deferred Go log lines firing through it). Dedup is schema-only in Go (the Dedup struct fields and ContentHash recomputation, all landed with the codec and the store); the URL-hash dedup pipeline belongs to the unimplemented DES 5.x ingest and stays unimplemented |
| `internal/notestore/git.go`, `vcs_null.go` | 141 | `cpp/store` (git executor) | landed | 10 | git CLI spawn (landed: `cpp/store/git`, fork/exec of `git -C <dir>` with combined-output capture, service identity via `-c` flags, no-op-commit skip, ERROR/INFO/DEBUG log split), commit-message grammar; the NullVCS/NullIndex recording doubles landed inside `cpp/store/store` (`RecordingVcs`/`RecordingIndex`) |
| `internal/index/index.go` | 516 | `cpp/index` | landed (write + query + discovery) | 9 | SQLite cache (landed: `cpp/index` on the vendored 3.55.0 amalgamation with FTS5; `Open` creates the parent chain privately at 0700, pins journal_mode=WAL / synchronous=NORMAL / busy_timeout=5000 / foreign_keys=ON, applies the DESIGN.md 9 schema idempotently; the write side `Upsert`/`Remove`/`Reindex` landed with slice 3.1, transactional with Go's BEGIN/rollback/Commit shape; the list query `Query` (filters, pagination, summary projection, 200-rune snippets) landed with slice 3.2; `DiscoverDue`/`EarliestRetry`/`Tags` landed with slice 3.3; the differential gate — scripted corpus + Go generator-of-record + C++ replay — landed with slice 3.5, closing phase 3) |
| `internal/worker/worker.go` | 468 | `cpp/worker` | landed | 4, 6, 7.1 | chain runner (Pass/Start/Stop), exponential backoff with the 1s floor, mutex+CV wake fed by the store's wake hook, boot reset (running-notes re-arm + stray-buffer sweep), discovery retirement (parked notes flip to step 'none' so they stop crowding the 32-slot batch), event-driven loop |
| `internal/api/server.go` | 765 | `cpp/api` | landed (all nine routes) | 5 | routing, bearer auth, nine handlers, multipart upload (slice 4.1 landed the chassis on the vendored bare-header cpp-httplib 0.67.0: the JSON envelope, the pre-request auth gate with constant-time SHA-256 client matching, the one-line-per-request access log, the health route and the three registration tiers; slice 4.2 landed the read routes — handleList with the full 5.4 query surface, handleTags, handleGet, the storeErr mapper; slice 4.3 landed the create routes — JSON text and multipart audio; S1 slimming rewrote the JSON seam onto nlohmann end to end and retired the Go-parity scaffolding per `CPP-FAST-PATH-PLAN.md`; S2 landed the mutation routes — append (JSON + multipart audio), patch with the optimistic-concurrency 409 carrying the full current note, delete, admin reindex — with the int64 priority carrier) |
| `tests/stubs/stub_whisper/main.go` | 196 | `cpp/testing/stub_whisper` | landed | 13 | fake whisper server: library + binary, modes ok, error500, error422, refuse (answers 503: httplib cannot close-without-response, Go hijacks the conn), delay, plus a new garbage mode (malformed 2xx injector); request recording with sha256, NDJSON mirror, runtime SetMode/SetTranscript |
| (dependency `oklog/ulid/v2`) | n/a | `cpp/ulid` | landed | 3.1 | monotonic ULID generator and parser; `Parse` validates strictly by design (oklog ParseStrict semantics) where the Go store's gate call is non-strict, see `ulid.h` |
| (dependency `crypto/sha256`) | n/a | `cpp/third_party/sha256` | landed | 3.1 | vendored PicoSHA2 (MIT, provenance in `PROVENANCE.md`) behind a facade; differential-tested against the Go oracle (padding sweep + ContentHash vectors) |
| `tests/internal/testutil/testutil.go` | 177 | `cpp/testing` | phases 1-5 | 13 | shared test helpers |

The whisper adapter itself lives inside `internal/worker/worker.go` today
(`stepTranscribe` and friends, lines 324-468); in C++ it landed inside
`cpp/worker/worker.cc` (httplib stays out of the header), not a separate
adapter package.

## Route map

Registration lives in `internal/api/server.go` lines 59-82; handlers are
methods on `Server`. `/v1/health` is the only unauthenticated route; everything
else passes the bearer-token middleware (SHA-256, constant-time compare).

| Route | Go handler | Line | C++ target | DESIGN.md |
|---|---|---|---|---|
| `GET /v1/health` | `handleHealth` | 198 | `cpp/api` landed | 5.11 |
| `POST /v1/notes` | `handleCreate` | 204 | `cpp/api` landed | 5.1 |
| `GET /v1/notes` | `handleList` | 300 | `cpp/api` landed | 5.4 |
| `GET /v1/tags` | `handleTags` | 388 | `cpp/api` landed | (addition, plan 3.2) |
| `GET /v1/notes/:id` | `handleGet` | 398 | `cpp/api` landed | 5.5 |
| `POST /v1/notes/:id/append` | `handleAppend` | 408 | `cpp/api` landed | 5.3 |
| `PATCH /v1/notes/:id` | `handlePatch` | 447 | `cpp/api` landed | 5.7 |
| `DELETE /v1/notes/:id` | `handleDelete` | 517 | `cpp/api` landed | 5.10 |
| `POST /v1/admin/reindex` | `handleReindex` | 526 | `cpp/api` landed | 5.11 |

DESIGN.md sections 5.2 (ingest), 5.6 (related), 5.8 (merge) and 5.9
(retry) are not implemented in the Go tree and stay unimplemented in the port
(plan section 1).

## Config knob map

All knobs come from `internal/config/config.go`. A zero value in the TOML file
means "unset" and takes the default, so an explicit `max_retries = 0` is not
expressible; the C++ loader must keep that quirk. Unknown keys are a hard
error listing the offending keys.

| TOML key | Go field | Default | Validation |
|---|---|---|---|
| `bind` | `Bind` | none | required |
| `port` | `Port` | none | 0..65535, 0 means ephemeral |
| `notes_dir` | `NotesDir` | none | required |
| `index_path` | `IndexPath` | none | required |
| `clients` | `Clients` | none | at least one `{name, token_sha256}`; names unique and non-empty; hash is 64 hex chars |
| `whisper_url` | `WhisperURL` | none | required, absolute http(s) URL |
| `whisper_language` | `WhisperLanguage` | `auto` | free string |
| `backoff_base_seconds` | `BackoffBaseSeconds` | 60 | greater than 0 |
| `backoff_factor` | `BackoffFactor` | 2 | at least 1 |
| `backoff_cap_seconds` | `BackoffCapSeconds` | 3600 | at least the base |
| `max_retries` | `MaxRetries` | 10 | at least 0 |
| `worker_idle_poll_seconds` | `WorkerIdlePollSeconds` | 30 | at least 0 |
| `trash_retention_days` | `TrashRetentionDays` | 30 | greater than 0 |
| `max_upload_mb` | `MaxUploadMB` | 50 | greater than 0 |
| `tls_cert_file` | `TLSCertFile` | none | unused in v1 (DESIGN 12) |
| `tls_key_file` | `TLSKeyFile` | none | unused in v1 (DESIGN 12) |

## Test map

The Go suite is the behavioral spec (plan section 3.6). C++ targets land in
the phase named; each row ports file by file, slice by slice.

| Go test file | Lines | C++ target | Phase |
|---|---|---|---|
| `internal/notestore/store_test.go` | 878 | `cpp/store` suite | 2 |
| `tests/worker/worker_test.go` | 790 | `cpp/worker` suite | 5 | landed as `cpp/worker/worker_test.cc`, 13 tests against the real store+index and the in-process stub (happy path, silence, 5xx booking, 4xx terminal, retry cap, malformed 2xx, transport failure, multi-buffer order, no-pipeline skip, boot recovery x2, loop wake, backoff math) |
| `tests/system/api_test.go` | 761 | `cpp/api` system suite | 4 |
| `internal/index/index_test.go` | 572 | `cpp/index` suite | 3 |
| `tests/api/api_test.go` | 405 | `cpp/api` suite | 4 |
| `internal/notestore/git_test.go` | 301 | `cpp/store` git suite | 2 |
| `tests/system/worker_test.go` | 286 | `cpp/worker` system suite | 5 | covered by the S4 acceptance script against the real binary (stub_whisper binary + curl walks), not a gtest port |
| `tests/stubs/stub_whisper/main_test.go` | 234 | stub port tests | 5 | no dedicated C++ suite; the stub is exercised through the worker tests and the acceptance script |
| `internal/config/config_test.go` | 197 | `cpp/config` suite | 1 |
| `tests/system/logging_test.go` | 143 | logging assertions | 5 |
| `cmd/lucien/main_test.go` | 80 | `cpp/app` wiring tests | 4 |

The Playwright suite in `web/tests/e2e/` is the contract gate from
phase 4 onward; its specs stay untouched, and phase 4 adds one opt-in branch
to `global-setup.ts` so the harness can run against a preset
`LUCIEN_E2E_BACKEND_BIN` instead of always rebuilding the Go backend. The
parked `upload.spec.ts` (uncommitted, two of four acceptances failing) is
plan section 7 item 3.

Corpus tooling: `tests/golden/main.go` regenerates the golden corpus in
`cpp/testing/golden/` (plan phase 0) through the real store and worker; it
retires with the Go tree. Under the fast-path plan the corpus is a
data-compatibility fixture (Go-era files must parse and round-trip), not a
byte-identity pin.

## Seams that must not drift

These are the interfaces where the two implementations interact with things
outside their own module; each behavior survives the port (wire bytes
excepted, per the fast-path plan's disclosure).

1. **Store callbacks.** `SetWorkerWake` hands the worker a wake function the
   store calls on every mutation that arms a pending note; `SetClock` injects
   the clock for deterministic tests. In C++ these become
   `std::function` setters or constructor-injected callables (plan section 4).
2. **Transactional index coupling.** Every store mutation applies to SQLite in
   the same logical transaction (`Upsert`, `Remove`, `Reindex` in
   `internal/index/index.go`). Drift here corrupts discovery and list results.
3. **The `addr=` stderr line.** `main.go` announces the bound port on stderr
   because the test harness scrapes it (port 0 means ephemeral). The C++ main
   must emit the identical line.
4. **Error envelope.** API errors answer as `{"error": "..."}`: `jsonErr`
   in `internal/api/server.go:764` writes that key, and the frozen frontend
   reads it in `web/src/api/client.ts:90-92`. The status codes the frontend
   maps (413, 415, 409, 401, 404) must survive the port under the same key.
   Beware: `{"detail": ...}` is stub_whisper's body, which mimics the whisper
   service's contract, not Lucien's.
5. **JSON wire shape.** Schema-identical note files: fixed field order,
   explicit nulls for unset optionals, `[]` for allocated-but-empty
   collections (store-produced files never carry null collections),
   whole-second RFC 3339 `Z` timestamps. Escaping is RFC 8259 (control
   characters escaped, the HTML set raw), NOT Go's HTML-entity escaping;
   the fast-path plan retired byte-parity. The golden corpus in
   `cpp/testing/golden/` pins data compatibility: Go-era files parse and
   round-trip idempotently under the new codec.
6. **Git commit grammar.** One commit per content mutation. The forms the
   Go tree produces are six: `add note <id>`, `append <id>`, `edit <id>`,
   `state <id> <new>`, `delete <id>`, `transcribe <id>`. DESIGN 10 also names
   `tag <id>`, `resave <id>` and `merge <id> <others>` for pipelines that do
   not exist yet; the port reproduces the six and adopts the rest as those
   pipelines land. Bookkeeping never commits (DESIGN 10), and the phase-6 DoD
   check inspects `git log` in the notes repo for exactly this.
