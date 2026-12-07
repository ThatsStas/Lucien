---
session: Lucien C++ backend port
session_id: ses_e4909094affekvmMDoy40CAqh0
tag: lucien, cpp-port, planning, bazel
---

# Translating the Lucien Backend from Go to C++

Status: PLAN ONLY. No implementation starts until Stas gives the go.

Written for Stas: a kernel developer comfortable with C++, build systems and POSIX, who does not read Go. Every Go construct this plan touches gets its C++ counterpart named, so the two trees can be read side by side.

## 1. Goal and success criterion

This is a parity port, not a redesign. The C++ backend must be observationally identical to the Go backend at three boundaries:

1. The HTTP contract. The Vue frontend in `web/` speaks HTTP and never changes. Its Playwright end-to-end suite is the acceptance instrument for phases 4 onward.
2. The on-disk format. Note JSON files, the SQLite index, the git history grammar and the `.trash/` layout stay byte-compatible, so existing note data migrates by pointing the new binary at the same `notes_dir`.
3. The worker semantics. Chain positions, statuses, backoff arithmetic, retry caps and boot recovery behave exactly as `docs/DESIGN.md` sections 4 and 6 specify.

Success means: the full web e2e suite passes against the C++ binary, the acceptance script in `docs/ACCEPTANCE-PHASE1.md` passes verbatim, and the Go tree is retired by Stas's decision (archive or delete). The suite's specs and the frontend source never change; passing it against the C++ binary does require one opt-in harness adjustment, described in phase 4, because the committed `global-setup.ts` always rebuilds `./cmd/lucien` and overwrites `LUCIEN_E2E_BACKEND_BIN`.

Scope is the implemented surface, not the full DESIGN.md ambition. The Go tree implements nine routes and the transcribe pipeline only. Link ingestion, tagging, embeddings and the related-notes endpoints are phase 2 and 3 work that does not exist yet, and per `docs/IMPLEMENTATION-FRAMEWORK.md` section 1 the port builds no speculative features. When those pipelines arrive, they arrive in C++ directly.

## 2. Locked decisions

| Decision | Value | Why |
|---|---|---|
| Language standard | C++23, pinned via `--cxxopt=-std=c++23` | C++23 is the published standard (ISO/IEC 14882:2024). C++26 failed its DIS ballot in October 2026 over contracts and is reballoted; GCC 16.1 ships its features marked experimental. Nothing in this design needs C++26. Upgrade the flag when C++26 publishes. Sources: https://train-it.eu/blog/how-a-cpp-standard-goes-through-iso and https://herbsutter.com/2026/11/21/c26-is-done-again-trip-report-november-2026-iso-c-standards-meeting-buzios-brazil/ |
| Build system | Bazel with bzlmod | Owner requirement. `cc_library`/`cc_test` targets mirror the Go packages one to one. |
| Config format | TOML, parsed by toml++ | Owner decision. Keeps `config.local.toml`, the e2e harness config generator and every documented knob working unchanged. toml++ is a single-header parser. |
| HTTP server | cpp-httplib | Header-only, thread-per-connection, enough for a single-user VPN service. Drogon stays the fallback if profiling ever demands it. |
| JSON | nlohmann/json (parser role); hand-written emitter | The reader uses nlohmann. The serializer is hand-written because no nlohmann dump can reproduce Go's encoding/json escaping (HTML set, U+2028/29, invalid-UTF-8 replacement): there is no escaping hook, and pre-escaping collides with nlohmann's own backslash escaping. The schema is closed, so the emitter is mechanical and emits in Go struct order. |
| SQLite | Vendored official amalgamation, compiled with FTS5 enabled | The Go side uses modernc.org/sqlite, a pure-Go port of the same C library. Behavior parity comes from pinning the same pragmas. |
| Tests | GoogleTest | Native Bazel citizen. The 4,647 lines of Go tests become the behavioral spec, ported file by file. |
| Logging | spdlog, stderr, key=value lines | Must satisfy the framework's logging standard: one structured line per state transition and external call, note id and module included, `--debug` gating. |
| Error handling | `std::expected<T, ApiError>` plus a typed failure enum | Replaces Go sentinel errors such as `ErrPermanent`. The enum distinguishes permanent from retryable external failures, because the worker's retry decision depends on that distinction. |
| Concurrency | `std::jthread`, `std::mutex`, `std::condition_variable` | Replaces goroutines and channels. The worker's event-driven wake becomes a condition variable with `notify_one`. |

## 3. Inventory of the Go system (what must be matched)

Verified against the tree at HEAD on 2026-12-06. Line counts are non-test code unless noted.

### 3.1 Packages

| Go package | Lines | Responsibility |
|---|---|---|
| `cmd/lucien/main.go` | 145 | Flags (`-config`, `-debug`), wiring order, `addr=` stderr announcement, signal handling, graceful shutdown |
| `internal/config` | 191 | Typed TOML config, defaults, validation with `config: ...` messages |
| `internal/notestore` | 1,133 | Note schema, ULIDs, JSON codec, atomic writes, git commits, trash, dedup |
| `internal/index` | 516 | SQLite cache: notes table, tags, FTS5 entries, embeddings, discovery query, reindex |
| `internal/worker` | 468 | Chain runner: discovery, claims, backoff, wake channel, boot reset |
| `internal/api` | 765 | Router, bearer auth, nine handlers, multipart upload, error envelope |
| `tests/stubs/stub_whisper` | 196 | Fake whisper server for tests: modes ok, error500, error422, refuse, delay; `POST /__mode`, `GET /__requests` |

Wiring order in `main.go`, which the C++ `app/main.cc` must reproduce: load config, open index, construct store (with git and index handles), `store.Init()`, construct worker, `ResetRunning()`, construct API server, listen, announce `addr=<host>:<port>` on stderr, start worker, serve, on SIGINT/SIGTERM shut down HTTP within 5 seconds then stop the worker.

### 3.2 Implemented HTTP surface

| Route | Notes |
|---|---|
| `GET /v1/health` | Public, the only unauthenticated route. Answers `{"status":"ok"}` |
| `POST /v1/notes` | Text notes as JSON, audio notes as multipart. Link/youtube/ribbon kinds are not implemented |
| `GET /v1/notes` | Reads exclusively from the index. Limit/offset pagination with filters; `modified_since` doubles as the sync cursor (DESIGN 5.4) |
| `GET /v1/tags` | Aggregated tag counts, user-requested addition beyond the cards |
| `GET /v1/notes/:id` | Truth comes from the note file, not the index |
| `PATCH /v1/notes/:id` | Edit with optimistic concurrency, 409 on stale `base_modified` |
| `DELETE /v1/notes/:id` | Moves to `.trash/` |
| `POST /v1/notes/:id/append` | Adds entries, audio appends get numbered buffers |
| `POST /v1/admin/reindex` | Drops and rebuilds the index from files |

Auth: SHA-256 of the bearer token, compared in constant time against every configured client hash with identical cost per client, so no timing signal leaks which client matched. Errors answer as `{"error": "..."}`: `jsonErr` in `internal/api/server.go` writes that key, and the frozen frontend reads it in `web/src/api/client.ts`. The `{"detail": ...}` body belongs to stub_whisper, which mimics the whisper service's own contract, not Lucien's.

### 3.3 Note JSON schema (field order matters for byte parity)

Top level, in Go struct order: `id`, `created`, `modified`, `state`, `state_changed_at`, `tags`, `priority`, `source`, `entries`, `processing`, `remind_at`, `defer_until`, `dedup`. Nested: `tags` is an array of `{name, by}` objects; `source` is `{kind, url}`; each entry is `{id, ts, kind, text}`; `processing` is `{step, status, retry_count, next_retry_at, last_error}`; `dedup` is `{url_hash, content_hash, resaved}`.

Serialization rules the C++ codec must replicate exactly:

- Timestamps are `time.Time`. The store truncates every clock value to the second, so store-produced files always carry whole-second RFC 3339 `Z` stamps and the golden corpus pins that. If a fractional timestamp ever appears (hand-edited files, future code), Go's encoder strips trailing zeros of the fraction; the C++ formatter must mimic that as a defensive rule the corpus cannot exercise.
- Nullable fields (`remind_at`, `defer_until`, `url`, `url_hash`, `next_retry_at`, `last_error`) are Go pointers, encoded as `null` when unset. None of these tags carries `omitempty`, so the JSON always spells the null out. The C++ codec uses `std::optional` and must reproduce that.
- Allocated-but-empty slices encode as `[]`. Every store write path allocates or guards the collections, so store-produced files never carry null collections; the goldens pin the `[]` side. Go's nil-slice-to-`null` encoding stays a defensive rule for hand-made files.
- Go's encoder escapes `<`, `>` and `&` as `\u003c`, `\u003e` and `\u0026` (and U+2028/U+2029 likewise); nlohmann/json emits them raw by default. The codec must reproduce Go's escaping, and `html-escaped.json` pins it. Non-ASCII passes through as UTF-8.

### 3.4 Identifiers and durability

- ULIDs come from oklog/ulid v2 with monotonic entropy: 48-bit millisecond timestamp plus 80 bits of randomness, Crockford base32, guaranteed increasing within the same millisecond. `ulid.Parse` validates ids at the store boundary.
- Writes are atomic: create a temp file in the target directory, write, `Sync` the file, rename over the target, `Sync` the directory.
- Git is invoked as a CLI: `git -C <notes_dir> <args>`. Six commit forms come out of the Go tree: `add note <id>`, `append <id>`, `edit <id>`, `state <id> <new>`, `delete <id>`, `transcribe <id>`. DESIGN.md section 10 lists three more (`tag <id>`, `resave <id>`, `merge <id> <others>`) for pipelines that do not exist yet; the port reproduces the six producible forms and adopts the rest as those pipelines land. Bookkeeping never commits.
- The store itself holds no lock in Go; serialization rests on atomic renames and git's own index lock, and concurrent creates are documented as racing. The C++ port adds one explicit `std::mutex` around store operations. This is a deliberate strengthening, invisible at the contract level, and it makes the ThreadSanitizer story tractable.

### 3.5 Config knobs

Names, defaults and validation messages port one to one from `internal/config/config.go`. Verified defaults: `max_upload_mb` 50, `max_retries` 10, `worker_idle_poll_seconds` 30. Production backoff defaults per DESIGN.md section 4: base 60 s, factor 2, cap 3600 s. `clients` is required, each entry needs `name` and a 64-hex-char `token_sha256`. The upload limit is enforced as `max_upload_mb` plus a 1 MB margin on the multipart body.

### 3.6 Test inventory to port (4,647 lines total)

| Go test file | Lines | Becomes |
|---|---|---|
| `internal/notestore/store_test.go` | 878 | `store/` suite, phase 2 |
| `tests/worker/worker_test.go` | 790 | `worker/` suite, phase 5 |
| `tests/system/api_test.go` | 761 | `api/` system suite, phase 4 |
| `internal/index/index_test.go` | 572 | `index/` suite, phase 3 |
| `tests/api/api_test.go` | 405 | `api/` suite, phase 4 |
| `internal/notestore/git_test.go` | 301 | `store/` git suite, phase 2 |
| `tests/system/worker_test.go` | 286 | `worker/` system suite, phase 5 |
| `tests/stubs/stub_whisper/main_test.go` | 234 | stub port tests, phase 5 |
| `internal/config/config_test.go` | 197 | `config/` suite, phase 1 |
| `tests/system/logging_test.go` | 143 | logging assertions, phase 5 |
| `cmd/lucien/main_test.go` | 80 | `app/` wiring tests, phase 4 |

Plus the Playwright suite in `web/tests/e2e/` as the contract gate (its specs stay untouched; phase 4 adds one opt-in branch to `global-setup.ts` so the harness can run against a preset backend binary), and `tests/internal/testutil` helpers that get C++ equivalents in `testing/`.

## 4. Target layout

One Bazel workspace at `cpp/`, one directory per Go package, so the map between trees is positional:

```
cpp/
  MODULE.bazel        # bzlmod deps: googletest, spdlog, nlohmann_json, cpp-httplib, toml++
  .bazelrc            # c++23, warnings, asan/tsan configs
  app/                # main.cc: flags, wiring, addr= announcement, signals, shutdown
  config/             # Config struct, toml++ loader, defaults, validation
  domain/             # Note, Entry, Source, Processing, Dedup; validation; step/status constants
  ulid/               # monotonic ULID generator and parser
  store/              # JSON codec, atomic writes, git executor, trash, dedup, callbacks
  index/              # SQLite amalgamation wrapper, schema, queries, reindex
  worker/             # chain runner, backoff, wake, boot reset
  adapters/           # whisper adapter (future llm/embeddings slots stay empty)
  api/                # httplib server, routes, auth, handlers, error envelope
  testing/            # stub_whisper port, testutil helpers, golden corpus
```

Dependencies enter through bzlmod where the registry carries them, otherwise as sha256-pinned `http_archive`. The SQLite amalgamation vendors as a plain `cc_library` compiled with `SQLITE_ENABLE_FTS5`. SHA-256 for auth is a small vendored single-header implementation plus a hand-written constant-time compare, avoiding a heavyweight crypto dependency for one hash.

Cross-cutting rules for every module:

- Each directory's top header comment names its DESIGN.md section and its Go predecessor file.
- Errors propagate as `std::expected`. The failure enum separates validation, unauthorized, not-found, conflict, payload-too-large, unsupported-media, internal, retryable-external and permanent-external, mirroring the status codes and the `ErrPermanent` classification the worker depends on.
- The worker is one `std::jthread`. Wake-ups are `condition_variable::notify_one` from the store's callback; the wait predicate is "earliest future `next_retry_at` or the idle-poll ceiling elapsed". Shutdown uses the stop token, mirroring `w.Stop()`.
- Logging emits `level=... msg="..." key=value` lines to stderr through spdlog, satisfying framework section 7. `--debug` lowers the level exactly as the Go `-debug` flag does.

## 5. Phases

Every phase follows the framework loop: one vertical slice at a time, RED test first, minimal GREEN, whole suite green, one conventional commit per slice, docs updated in the same work. Estimates are slice counts, not calendar promises.

### Phase 0: Skeleton and golden corpus (2-3 slices)

Stand up `cpp/` with MODULE.bazel, `.bazelrc` (c++23, `-Wall -Wextra -Werror`, asan and tsan configs), a hello `cc_test`, and the `docs/GOTO-CXX-MAP.md` living map that grows with every phase.

Before the Go tree retires, capture the golden corpus: `tests/golden/main.go` is the recipe of record. It drives the real store and worker in-process (the store is the only writer of note files, DESIGN 2), reads the audio fixture from disk and runs `stub_whisper` on loopback, and produces five scenarios: an untouched text note, a tagged and patched text note, a text note pinning Go's HTML escaping, an audio note with a transcript entry, and a trashed note. Their JSON files land in `cpp/testing/golden/`. These files are the byte-parity evidence for phase 2 and the only sanctioned use of the Go tree in the whole port.

Gate: `bazel build //...` and `bazel test //...` green; map doc and corpus committed.

### Phase 1: Domain, ULID, config (4-6 slices)

Port the note schema types with their validation rules, the monotonic ULID generator and parser, and the TOML config loader with defaults and validation messages matching `config.go`. Port `config_test.go` (197 lines) slice by slice; add ULID ordering and collision tests.

One deliberate deviation: the Go store gates ids through oklog's NON-strict `Parse`, which checks only the length and that the first character is at most '7' and silently decodes invalid characters as 0xFF. The C++ `ulid::Parse` validates every character instead (oklog `ParseStrict` semantics, including its acceptance of lowercase), because ids become filenames and the C++ router's path handling differs from Go's. Reported to Stas 2026-12-06; reverting to byte-identical laxness would be a one-function change if he prefers it.

Config port notes (slice 1.3): toml++ replaces BurntSushi/toml, so parse-error TEXT differs while the "config: parse:" envelope and the reject/accept partition stay faithful; a present key of the wrong TOML type is a decode error in both trees (the integer getter is kind-strict because toml++'s `value<int64_t>()` would otherwise coerce bool to int). Micro-divergences, all outside the pinned contracts: unknown keys are reported sorted (BurntSushi uses document order; toml++'s iteration order is unspecified, and single-key messages are identical either way), and the walker reports only the offending key itself where BurntSushi enumerates an unknown table's key plus each leaf beneath it and recurses through dotted keys ("client, client.name, ..." versus "client"); the whisper-url gate checks scheme grammar, lowercased scheme membership in {http, https}, and a non-empty authority, but rejects spaces wholesale (Go accepts them in path/query and fails in the host and userinfo) and skips port, IPv6-bracket and percent-escape syntax validation (Go rejects all three at parse time); `QuoteGo` is copied from `domain/note.cc` with the same Unicode gaps, and the phase-4 upgrade must land in both copies or lift them into a shared util; `Load`'s unreadable-path message flattens Go's nested `*fs.PathError` to the errno reason, while the directory case mirrors Go's doubled "read <path>: is a directory" envelope exactly. The example-config test reads a mirror under `cpp/testing/fixtures/` (Bazel data cannot reach outside the workspace); its README records the sync duty and phase 6 re-verifies byte-identity. Build note: toml++ headers arrive via -iquote/-I under rules_cc 0.2.29, not -isystem as the BCR recipe comment claims; the build is warning-clean today, re-check on any dependency bump.

Gate: config and domain suites green.

### Phase 2: Note store (8-10 slices, the largest)

The JSON codec first, driven by the golden corpus: ordered-object output in Go struct order, whole-second RFC 3339 `Z` stamps, explicit nulls for unset optionals, `[]` for empty collections, and Go's HTML escaping of `<`, `>`, `&`. Nano-stripping and null-collection encoding stay defensive rules the corpus cannot exercise. Then atomic writes (temp file, fsync, rename, directory fsync), the git executor with the commit-message grammar, `Init` bootstrapping the notes repo, trash moves and retention GC, dedup hashing, and the two callbacks the index and worker subscribe to. The store mutex lands here. One byte-parity trap to carry into the codec: Go's zero `time.Time` serializes as `0001-01-01T00:00:00Z` while a default-constructed `std::chrono::system_clock::time_point` is the Unix epoch, so the codec must map default-constructed instants to Go's zero value; the store always populates them, but the round-trip test pins the mapping. Resolved in slice 2.1: the default-constructed time_point IS the mapping, which sacrifices the real epoch instant (no store-produced note carries one) because nanosecond-period `system_clock` cannot hold year 1 at all (-6.2e19 ns overflows int64). `ParseTimestamp` rejects leap seconds (":60") exactly as Go's parser rejects them (probe-verified against Go 1.27), accepts only '.' as the fraction separator where Go's parser also tolerates ',' (probe-verified; hand-made files only), and additionally rejects instants outside the representable window (exactly [INT64_MIN ns, INT64_MAX ns], 1677-09-21T00:12:43.145224192Z through 2262-04-11T23:47:16.854775807Z; the guard covers the seconds-plus-fraction sum, because a seconds-alone check would let an overflowing boundary fraction wrap silently), the disclosed divergence. Reader policy: a leading UTF-8 BOM is rejected for Go parity; raw invalid UTF-8 inside string values is rejected rather than sanitised to U+FFFD the way Go's scanner does, a deliberate ruling because store-produced files never carry it and loud rejection of a damaged document beats silent substitution; escape-level surrogate damage (an unpaired `\ud800`) follows the same posture. Both rules are disclosed in `codec.h` and pinned by tests.

Port `store_test.go` (878 lines) and `git_test.go` (301 lines) incrementally. The decisive test: read every golden file, re-serialize, compare bytes.

Slice 2.2 landed the store skeleton on top of the codec: the vendored SHA-256 (`cpp/third_party/sha256`, PicoSHA2 under MIT, provenance and selection rationale in its `PROVENANCE.md`; differential-tested against the Go oracle with a padding-boundary sweep and ContentHash vectors), `ContentHash` (note.go:128-135), `WriteAtomic` (store.go:690-729: temp file in the destination directory, write-all, fsync, checked close, explicit 0600, rename, best-effort directory fsync, temp cleanup on failure), and `Store{Init, Create, Read, All, persist}` with the `Vcs`/`Index` seams, the `RecordingVcs`/`RecordingIndex` doubles (vcs_null.go counterparts) and the clock/wake hooks. Disclosures riding with this slice: (1) MUTEX HARDENING — the Go store has no mutex and shares a bare oklog `MonotonicEntropy`, which oklog documents as not safe for concurrent use (a latent race on concurrent Create); the C++ `Store` serializes every public operation with one `std::mutex`, per the plan line "The store mutex lands here." (2) LOGGING DEFERRAL — the Go "note committed" log line lands with the git executor, because with NullVcs it would claim a commit that never ran. (3) Whitespace trimming is ASCII-only where Go's `strings.TrimSpace` is Unicode-aware, at both call sites: a note text consisting solely of exotic Unicode whitespace is accepted here and rejected by Go, while an audio extension padded with such whitespace (e.g. `m4a` + NBSP) is accepted by Go and rejected here with `UnsupportedAudio`, the inverse direction and consistent with the loud-rejection posture. The extension lowering is byte-wise where Go's `strings.ToLower` is rune-aware; membership outcomes are identical (the extension set is pure ASCII), only the quoted rejection text for non-ASCII extensions can differ. Hand-made-input corners, disclosed in `store.cc`. (4) IO error text is the flattened errno reason, not Go's nested `*fs.PathError` shape (same category as the config loader's flattening). (5) The temp-file suffix charset and length differ from Go's `os.CreateTemp` RNG (12 rejection-sampled alphanumeric characters from the OS CSPRNG); prefix and placement match. (6) `All()` returns per-file errors in an `AllResult` instead of Go's joined error value; a directory-level failure surfaces as the `expected`'s unexpected. (7) `Init` pins 0700 on the notes and trash directories by REPLACE on every boot, resetting the mode of already-existing directories; Go's `MkdirAll` preserves an existing directory's mode. Tightening is safe and idempotent, and the notes directory must never be group- or world-accessible. `Init` also creates every missing ancestor of the notes path at 0700, matching Go's `MkdirAll` chain semantics (std's `create_directories` would give intermediate levels the process-default mode); each created level is pinned after creation so the result holds under any umask, and existing levels keep their modes.

Gate: store suites green; golden round trip byte-identical.

Slice 2.3 landed the append family: `AppendText` and `AppendAudio` (store.go:221-275) with the buffer-numbering scan `nextBuffer` (store.go:733-751: per-(id, ext) numbering, `strconv.Atoi` semantics for hand-made middles including the LLONG_MIN special case, dirent-based directory skip, fail-open 1 on enumeration failure), `nextEntryID` (store.go:753-761) and the transcription gate `noTranscriptionInFlight` (store.go:788-794, `ErrPendingTranscription` wrapped with the id). Gate order matches Go: the blank-text rejection and the extension normalization run BEFORE the note lookup. Pinned by tests: chain re-entry at embed/pending (text) and transcribe/pending (audio), hash recomputed over all entries, `created`/`state_changed_at` immutable, one `append <id>` commit over the JSON alone (text) or JSON+buffer (audio), and two Go quirks mirrored verbatim: (a) `validate()` checks the GLOBAL step set, not the per-kind chain, so appending audio to a text note legally re-enters transcribe, and the post-mutation validate branches are therefore dead defensive code in both appends (Go carries the same dead defense); (b) `AppendAudio`'s persist-failure rollback removes the BUFFER ONLY, leaving the already-written JSON modified on disk, unlike Create's dual rollback. Disclosure 3 widens to a THIRD trim call site: `AppendText`'s blank-text gate is ASCII-only like the others, so exotic-whitespace-only appended text is accepted here and rejected by Go.

Slice 2.4 landed Edit/Patch (store.go:302-382): optimistic concurrency via `base_modified`. On mismatch the FULL current note returns alongside `ErrStale` so the API layer can answer 409 with it; `std::expected` cannot carry value and error together, so the note rides in `StoreError::context` (set only for Stale, documented in errors.h). Field application follows Go's order — state (membership gate first, stamp bumped only on a real change), tags (per-tag gates; the rejection text mirrors Go's `%+v` struct format `{Name:x By:y}` with raw values), priority (range gate), nullable timestamps (the Set* flags distinguish "clear to null" from "leave alone"), entry edit (id lookup, text replacement, hash recomputation) — and the entry-edit transcription gate is the BARE sentinel, without the id wrap the append gate carries. A content-equal patch is a NO-OP: the detector compares full serializations at the point where the candidate's `modified` is still the original's, which is equivalent to Go's strip-`modified`-from-both-re-marshalled-maps comparison for store-written files because the emitter is deterministic and injective, and skips persist entirely. Two disclosed hand-made corners separate the trees; both violate the store's write invariant, so both are disclosed rather than chased. (1) A file carrying `"tags": null` (or the key absent): Go's decoder leaves the slice nil and its comparison finds null != [], so Go PERSISTS an empty-tags patch, while this port's decode-time null normalisation (ruling 9) makes the same patch a no-op; undoing the normalisation is foreclosed by the settled ruling. (2) NON-ZERO UTC offsets on `remind_at`/`defer_until` (e.g. `"2024-01-01T00:00:00+02:00"`): Go's decoder keeps the offset and its string-level comparison sees `+02:00` != `Z`, so Go PERSISTS a same-instant patch, while this port normalises the offset to the instant at decode time and the emitter renders `Z`, making the same patch a no-op. `+00:00` does not separate (Go's formatter collapses zero offsets to `Z`); both timestamp fields are affected; a different-instant or clearing patch persists in both trees. Edits commit as `edit <id>` or `state <id> <new>` and NEVER fire the worker wake hook (store.go:378 passes wake=false).

Slice 2.5 landed Delete (store.go:389-422): the note JSON and every buffer file move to `.trash/` and both sides of the move commit as `delete <id>`, so git history retains the content (DESIGN.md 5.10, 10). Retention GC is phase 4. Readability is the only gate; any state may be deleted. The name list seeds with `<id>.json` and appends the non-directory entries carrying the `<id>.` prefix in ReadDir's sorted order (the C++ iterator is unordered, so the enumerated subset is sorted while the seed stays first); the dir test uses the entry's own type (symlink_status, ruling 6), so a symlink-to-directory is moved exactly like the Go tree. Renames stage the alternating source/trash pairs in move order, then `index remove` (wrapped, kind preserved) and the commit (propagated verbatim). There is NO rollback: a failed rename leaves the already-moved files in trash and skips the index and commit steps, the same partial-move exposure Go carries. Delete never samples the clock and never fires the worker wake hook. One disclosed hand-made corner: Go's `MkdirAll` fails immediately when `.trash` exists as a non-directory (ENOTDIR), before any side effect; `CreatePrivateChain` treats any existing path as satisfied, so the port detects the same condition and fails early with the flattened errno reason (disclosure 4's category) where Go nests `*fs.PathError`. A dangling-symlink `.trash` separates the trees in text and timing only: Go's `Mkdir` fails immediately with EEXIST (the symlink occupies the name), while the port's existence check follows the dead link, sees nothing, and the first rename fails with the ENOENT reason; outcomes converge (both refuse before any file moves, index and commit untouched) and the precondition violates the store's write invariant, so it is disclosed rather than chased.

Slice 2.6 landed the worker transitions (store.go:429-513): `Claim` flips a pending note to running and persists WITHOUT commit or wake (DESIGN.md 10: claims ride along into the next content commit), gating on pending status only, which serializes claims per note; its gate message quotes the offending status (`%q`) exactly as Go does. `CompleteStep` demands the current step AND running (`%s`, unquoted, mirroring Go's asymmetric formatting), runs the caller's `apply` under the store mutex, replaces the whole `Processing` (chain advance via `NextStep`, retry bookkeeping reset), samples the clock exactly once for the `modified` stamp, fills every zero entry stamp with it, recomputes the content hash, validates, and commits the JSON alone with the caller's message and wake=TRUE. `FailStep` shares the gate shape, engages `last_error` unconditionally (even the empty string), floors `next_retry` through the second-truncating `truncTime` mirror, keeps the note pending when a retry time is given and marks it permanently failed when not, and persists the bookkeeping WITHOUT a commit but WITH a wake (store.go:502), so the worker re-arms for the retry. The nil-entries repair in `CompleteStep` is vacuous in C++ (a vector has no nil state) like the analogous tag repair in Edit. The Go log lines ("note claimed", "step failed, retry scheduled/permanently") are deferred with the logging slice, same ruling as the "note committed" line. No behavioural divergence in this slice: every gate text, stamp movement, commit/wake combination and clock sample count mirrors the Go originals.

Slice 2.7 landed the worker-support cluster (store.go:515-619): `parseBufferName` validates a numbered buffer name (`<id>.<n>.<ext>`) with `filepath.Base` semantics first (directory components stripped, so a `./`-prefixed name of the note's own buffer is accepted), the `strconv.Atoi` replica for the middle (signs accepted, int64 range, `num < 1` rejected) and the byte-wise-lowered extension membership check. libstdc++'s `path::filename()` diverges from `filepath.Base` on trailing-slash inputs (`"<id>.1.m4a/"`: Go strips the slash and accepts, `filename()` returns `""`), so the port replicates `filepath.Base` exactly (empty becomes `.`, an all-separator input becomes `/`, trailing separators are stripped before the last component) and uses the replica at the ownership check AND both path joins; a base that passes the prefix check always starts with the ULID-shaped id, so the joins stay children of the notes directory. `AudioBuffers` lists the note's buffers ordered by buffer NUMBER (capture order, not name order), skipping directories with the entry's own type; it carries NO existence gate and NO ULID gate because the id never reaches a path, only the directory listing's own names are examined. `ReadBuffer` checks ownership, then reads through the basename join with the raw read error flattened; the rejection text mirrors `notestore: %q is not an audio buffer of %s`. `DeleteBuffers` validates EVERY name before removing ANY (mixed lists abort whole), tolerates already-deleted buffers (DESIGN.md 4: a crashed step re-runs indistinguishably), and commits the names AS GIVEN when the message is set and the list non-empty; the index and the wake hook are not involved. `ResetToPending` flips a running note back to pending as pure bookkeeping (no stamp, no commit, no wake, no clock sample) and is a no-op for any other status. `SupportedAudioExt` (store.go:773) lands with the cluster: the NormExt normalization, membership only, for the API layer's 415 decisions; disclosure 3 applies to it in the inverse direction (exotic-Unicode whitespace padding fails here where Go accepts). No new behavioural divergences: the only inherited nuances are the byte-wise lowering and the ASCII-only trim, both already disclosed at the NormExt call sites.

Slice 2.8 landed the git executor and the logging, closing phase 2. `Git` (git.go) implements the `Vcs` seam by forking `git -C <dir>` per call with combined-output capture; the parent drains the pipe before `waitpid`, so a chatty git cannot deadlock the pair. The error text mirrors Go's `git <args>: <err>: <trimmed output>` shape with `exit status N` (or an approximate `signal: <name>` for signaled children); infrastructure failures (pipe, fork, drain read) wear the same envelope, their inner text being the flattened errno reason where Go carries the exec package's phrasing, and the output slot keeping whatever partial output was drained. `Init` is idempotent on an existing `.git` (any stat success short-circuits; `fs::exists`'s error-code overload never throws, so every stat error, EACCES and ELOOP included, proceeds to init, mirroring Go's `os.Stat` error handling) and creates the repository on branch `main`; creation logs INFO, failure ERROR. `CommitPaths` skips the empty path list, stages with `add -A --`, commits under the service identity (`-c user.name=Lucien -c user.email=lucien@localhost`, keeping commits deterministic on machines without a global git identity), and treats `nothing to commit` as a DEBUG-level skip returning success — history is content history (DESIGN.md 10) — while every other failure logs ERROR and propagates verbatim. One disclosed corner: git missing from PATH exits 127 with empty output where Go reports an exec error; both fail loudly, the text differs in a corner the backend never ships into. The logging seam is `cpp/log`: an abstract `Logger` with the four severities the Go backend emits, messages preformatted by the call sites as space-separated `key=value` text (slog's quoting rules are not part of any wire contract), and a spdlog-backed default (stderr, info threshold, mirroring `slog.Default()`); spdlog 1.17.0 joins the module. The `Store` constructor takes the logger optionally (nullptr resolves to the default eagerly, mirroring Go's nil handling), and the deferred log lines now fire: `note committed` inside persist's successful-commit block ONLY (Delete and DeleteBuffers commit via the VCS directly, bypassing persist, and stay silent by design), `note claimed` after Claim's persist, `step failed, retry scheduled` (INFO, with the attempt/next_retry_at/err attributes) or `step failed permanently` (WARN, note Go's rename of attempt to attempts) after FailStep's persist, and `note re-armed after boot` after ResetToPending's persist. The git-level lines follow the Go split: init/add/commit failures ERROR, the no-op-commit skip DEBUG, every successful command DEBUG with its duration.

### Phase 3: Index (4-5 slices)

Vendor the SQLite amalgamation with FTS5. Build the schema from DESIGN.md section 9 (notes, tags, entries_fts, embeddings), transactional upserts coupled to store mutations, the cursor-paginated list query with filters, the worker discovery query, tag aggregation, and reindex. Pin the pragmas (foreign keys, busy timeout) so modernc-versus-C-SQLite differences cannot leak in.

Port `index_test.go` (572 lines).

Gate: index suite green; FTS query results match the Go queries on the same corpus.

Slice 3.1 landed the vendored engine and the write side. The SQLite amalgamation 3.55.0 is vendored at `cpp/third_party/sqlite/` (checksum-verified against the sqlite.org manifest; public domain; provenance recorded in the directory's PROVENANCE.md) and compiled with FTS5 on, extension loading off and serialized threading, the capability surface pinned to what the Go backend's modernc engine offers. `Index::Open` (index.go) creates the parent chain privately at 0700 (the store's `CreatePrivateChain` semantics replicated in the index translation unit), opens the file read-write-create, pins the pragmas journal_mode=WAL, synchronous=NORMAL, busy_timeout=5000 (the Go set) plus foreign_keys=ON (this plan's pin; a no-op over the FK-free DESIGN.md 9 schema), and applies the eleven schema statements verbatim. One engine fact shapes the test seam: busy_timeout, foreign_keys and synchronous are PER-CONNECTION pragmas, invisible to any other connection, so `Index::PragmaValue` (letters-and-underscore-whitelisted) reads them on the Index's own connection; journal_mode is persistent and observable from anywhere. The write side mirrors index.go:110-213: `Upsert` and `Remove` run inside one transaction each (BEGIN, the row surgery, COMMIT; best-effort ROLLBACK on any failure, mirroring Go's deferred rollback), `Upsert` replacing the note's tags and entry texts before the INSERT OR REPLACE (idempotent by construction), an empty-string url_hash storing NULL exactly as Go's dereference guard does, entry ids bound as decimal text for the read side's CAST ordering, and `Reindex` wiping all four tables and rebuilding from the supplied notes in one transaction, returning the row count. Database timestamps use UTC RFC3339 with the fraction DROPPED (Go's `time.RFC3339` has no fractional field; `floor<seconds>` keeps pre-epoch instants on Go's calendar-second footing). Errors carry the engine's own message text, Go surfacing driver errors raw on the write side; the store's seam wraps them as before. Eleven tests pin the schema, the pragma pins, the column-for-column upsert, the replacement semantics, Remove's four-table sweep (embeddings included, hand-planted), the reindex ghost-kill, the private parent chain, the junk-file failure path (no double-close), the timestamp formatter's fraction-drop and pre-epoch floor, the post-Close error coinage, and the PragmaValue whitelist.

Slice 3.2 landed the list query. `Query` (index.go:269-385) mirrors the condition builder statement for statement: states OR-combined into one IN list, tags AND-combined as individual subqueries, `q` as a plain LIKE over the FTS table's text column with the backslash-percent-underscore escaping and an explicit ESCAPE clause (phase 1 runs LIKE, not MATCH), the age window against `created`, the inclusive `modified >=` sync-cursor bound, the remind/defer due predicates (the NOT IN ('done','archived') carve-out attaching to remind_due ALONE, exactly as index.go:311-318 splits them), and the processing-status equality. The limit clamps into [1, 1000] through the defaults and a negative offset reads as zero. The total counts before limit/offset; the page orders by `modified DESC, id DESC` and MATERIALIZATES before the per-row tag and snippet reads, mirroring the single-connection cursor discipline. `tagsOf` replays tags by rowid (insertion order, never nil); `snippetOf` picks the lowest NUMERIC entry id via `CAST(entry_id AS INTEGER)` and mirrors Go's BRANCH: text fitting in 200 runes passes through as the ORIGINAL bytes (sanitization never engages), while longer text sanitizes invalid bytes to U+FFFD one byte at a time (overlongs, surrogates and out-of-range sequences rejected exactly as `utf8.DecodeRune` rejects them) before cutting to 200 code points. Timestamps read back through the codec's RFC3339 parser (the index joins `//store:codec` for it); a corrupt cell fails the query with the "index corrupt created/modified ..." wrap, the inner text being the codec's parse message where Go carries `time.Parse`'s. Eight tests cover the read side: the summary projection with the 250-rune snippet, replacement seen through Query, the numeric-id snippet ordering against insertion AND text order (ids 10/9 make all three orderings disagree), the LIKE metacharacter arms against decoys the ported matrix lacks, the fifteen-assertion filter matrix over the five-note fixture, the limit/offset/clamp behavior, the post-Close coinage extended to Query, and the corrupt-cell wrap pinned by planting garbage. Eighteen tests total; triple gate green: 11/11 plain, 7/7 ASan, 11/11 TSan.

Slice 3.3 landed discovery and tag aggregation. `DiscoverDue` (index.go:427-448, DESIGN.md 6) is the worker's discovery query verbatim: pending notes whose retry time has arrived (`next_retry_at IS NULL OR next_retry_at <= now`), rest-state notes excluded (`processing_step != 'none'`), oldest first by `created`, and a non-positive limit reading as the worker default 32; an empty result is an empty vector (Go's nil slice has no C++ counterpart). `EarliestRetry` (index.go:453-471) returns the soonest FUTURE `next_retry_at` among pending, discoverable notes — the worker's next wake-up deadline (DESIGN.md 6 rule 2) — or nullopt when no pending note carries a timer (Go's `sql.ErrNoRows` branch); the cell parses through the codec's RFC3339 parser (the same borrow as Query's read-back; the codec's canonical-shape policy — uppercase 'T', 'Z' or +/-HH:MM zones with zone hours 00..23, '.'-only fraction separator, and the representable-instant range — rejects a handful of shapes Go's bare `time.Parse` accepts, per codec.h's disclosures), and a corrupt cell fails with the "index: bad next_retry_at ..." wrap, the inner text being the codec's parse message where Go carries `time.Parse`'s and the quoted raw cell following the house "index corrupt ..." quoting shape. `Tags` (index.go:499-516) lists distinct tags with per-note counts (`COUNT(DISTINCT note_id)`), ordered count-descending then tag-ascending for a stable order, and never nil: an empty database yields an empty vector (the API serializes `[]` not null). All three ride the concrete `Index`, not the `store::Index` seam — Go's `notestore.Index` interface is `Upsert`/`Remove` only, and the worker and API reach these methods through the concrete type. Twelve tests: the three Go-suite ports (`TestDiscoverDue`, `TestEarliestRetry`, `TestTagsAggregation`, fixture-for-fixture), six fidelity pins (the limit clamp from both signs, the empty-discovery shape, the corrupt retry-cell wrap, the alphabetical tie-break on equal counts, the empty-tags shape, and the post-Close coinage across all three methods), and three folds of slice 3.2's round-two observations (the backslash LIKE arm end-to-end against a decoy pair, the snippet passthrough side with the exact 200/201 flip, and the U+FFFD re-encoding of damaged runes inside the truncation branch). Thirty tests total; triple gate green: 11/11 plain, 7/7 ASan, 11/11 TSan.

### Phase 4: API (8-10 slices)

httplib listener honoring the `addr=` stderr contract and the 10-second header timeout. Route table and auth middleware replicating the constant-time SHA-256 comparison. Handlers for the nine implemented routes, the `{"error": ...}` envelope, multipart upload with the size cap plus margin and the format whitelist (413 and 415 mappings), PATCH concurrency with 409, and graceful shutdown in the main.go order.

Port `tests/api/api_test.go` (405), `tests/system/api_test.go` (761) and `main_test.go` (80). Point the Playwright harness at the C++ binary. The committed `global-setup.ts` builds `./cmd/lucien` unconditionally and overwrites `LUCIEN_E2E_BACKEND_BIN`, so phase 4 includes one minimal `web/` change: `global-setup.ts` uses a preset `LUCIEN_E2E_BACKEND_BIN` when one is exported and otherwise keeps building the Go backend, preserving the default behavior. Specs, fixtures and frontend source stay untouched. One deferred item lands here too: the domain's `QuoteGo` escapes ASCII controls only; phase 4 upgrades it to rune-aware Go `%q` parity (non-printable Unicode runes as lowercase-hex `\uXXXX`, and malformed UTF-8 bytes as `\xNN` under a policy that matches the phase-2 codec's decode rule), deferred from slice 1.1 because the blast radius is error-text rendering only.

Gate: API and system suites green; the full committed Playwright suite (detail, edit, health, list, settings, vue) passes against the C++ backend through the preset-binary branch of `global-setup.ts`.

### Phase 5: Worker, whisper adapter, stub port (6-8 slices)

The chain runner: discovery through the index query, per-note claims, boot `ResetRunning`, backoff `min(base * factor^n, cap)` floored at one second, retry cap ten then terminal failure, oldest-first batches of 32, condition-variable wake. The whisper adapter: multipart POST, the language-omission rule (auto-detection means the field is absent, never the literal "auto"), the 10-minute request timeout, and failure classification where 4xx is permanent and 5xx retryable, with error text formatted as `whisper: status <code>: <snippet>`. Port `stub_whisper` to C++ with the same five modes and introspection endpoints, retiring the last Go build artifact.

Port `tests/worker/worker_test.go` (790), `tests/system/worker_test.go` (286), `stub_whisper/main_test.go` (234) and `logging_test.go` (143).

Gate: worker suites green; the upload and polling e2e specs pass, which also forces a decision on the parked web-5 failure (see section 7).

### Phase 6: Acceptance and retirement (2-3 slices)

Run the `docs/ACCEPTANCE-PHASE1.md` script verbatim against the C++ binary and record substitutions. Exercise the framework's definition of done: clean-checkout test run, logs showing every exercised transition, and a notes-repo git log with one commit per content mutation and none for bookkeeping. Update the root README, `web/README` and doc status sections. Archive or delete the Go tree per Stas's decision, and mark the map doc accordingly.

Gate: acceptance script passes; full `bazel test //...` plus the web e2e suite green; docs current.

Total: roughly 34 to 45 slices end to end.

## 6. Verification strategy

Four independent instruments, each catching what the others cannot:

1. Ported unit suites (GoogleTest) catch intra-module regressions, slice by slice.
2. Golden-file byte comparisons catch serialization drift that unit tests written after the fact would bless.
3. The Playwright suite, whose specs stay untouched, catches contract drift at the only boundary consumers cross.
4. AddressSanitizer and ThreadSanitizer Bazel configs catch the memory and data-race classes Go's runtime made impossible to introduce and C++ makes easy. TSan runs at every phase gate; ASan runs on the store and worker suites.

Determinism rules carry over unchanged: no live network in tests, fixed harness ports, temp directories for all state, fake clocks for scheduling tests.

## 7. Open items needing Stas's decision

1. Repo placement. Recommendation: keep the C++ tree inside this repository at `cpp/`, because DESIGN.md stays single-sourced, the web e2e harness stays adjacent, and retirement is one directory move. The alternative is a fresh `lucien-cpp` repository, which cleans the Bazel workspace but forks the docs.
2. Go retirement. Archive the Go tree under `legacy/go/` or delete it; git history survives either way.
3. The parked web-5 failure. The uncommitted `web/tests/e2e/upload.spec.ts` in the Go tree has two of four acceptances failing with an unexplained premature `failed` status in delay mode. Phase 5 must either diagnose it against the C++ worker or consciously carry the debt; it cannot be ignored silently.
4. Compiler. The plan pins the standard, not the compiler. Clang or GCC on the Arch workstation is Stas's call; a hermetic Bazel toolchain can follow later.
5. Sanitizer cadence. TSan at every gate is the recommendation; ASan nightly is the cheaper compromise.

## 8. Execution cadence

Stas reviews per commit; the agent implements. One slice, one commit, conventional subject, green suite before every commit, exactly as the Go project ran. No pushes, no branches without instruction. Every behavior change lands with its doc update in the same commit, and the map doc `docs/GOTO-CXX-MAP.md` is refreshed whenever a module lands, so the two languages never diverge in silence.
