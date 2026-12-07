# SQLite amalgamation — provenance

Product/version: SQLite 3.55.0, vendored 2026-12-07.
Bundle: https://sqlite.org/2026/sqlite-amalgamation-3550000.zip
Size: 3,076,745 bytes.
SHA3-256: d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214
(matches the manifest published on https://sqlite.org/download.html; the
download was checksum-verified before vendoring).
License: PUBLIC DOMAIN. "Anyone is welcome to copy, modify, publish, use,
compile, sell, and distribute this software for any purpose" (the
sqlite.org copyright waiver). No LICENSE file accompanies a public-domain
dedication; this note is the licensing record.

Selection rationale (plan phase 3: "Vendor the SQLite amalgamation with
FTS5"): the Go backend uses modernc.org/sqlite, a transliteration of the C
source. The C amalgamation is the reference implementation; the pragmas
pinned at Index::Open (journal_mode=WAL, synchronous=NORMAL,
busy_timeout=5000, foreign_keys=ON) keep build differences from leaking
into behaviour.

Files: sqlite3.c, sqlite3.h, sqlite3ext.h, verbatim from the bundle.
shell.c is excluded (not needed by the backend).

Build defines (BUILD.bazel):
- SQLITE_ENABLE_FTS5 — the entries_fts virtual table (DESIGN.md 9).
- SQLITE_THREADSAFE=1 — serialized mode; defence in depth behind the
  Index class's own mutex (the Go side serializes with SetMaxOpenConns(1)).
- SQLITE_OMIT_LOAD_EXTENSION — modernc has no extension-loading facility;
  pinning the capability surface equal keeps the two engines comparable.