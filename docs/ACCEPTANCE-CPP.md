---
session: Lucien C++ port (fast-path phases 4-6)
session_id: ses_e4909094affekvmMDoy40CAqh0
tag: lucien-cpp-acceptance
---

# C++ Port Acceptance Report

Executed 2026-12-09 against the real binaries built from branch
cpp-port (product code at 2e880fc), the stub_whisper binary, and a
fresh mktemp workspace. Method: `cpp/testing/acceptance.sh` mirrors
`docs/cards/phase-1-mvp.md` §Acceptance script; the whole walk runs
against the real process (generated TOML, `addr=` announcements,
git-backed notes dir, sqlite index).

## Result

9/9 PASS, exit 0 (run 4; logs
/var/tmp/lucien-bazel-tmp/s4_build4.log and s4_acceptance4.log):

```
== C++ acceptance summary ==
PASS  1.text-note-file-state-commit
PASS  2.audio-transcribe-e2e
PASS  3a.outage-books-retry
PASS  3b.killed-mid-transcription-evidence
PASS  3d.stranded-notes-transcribe-after-recovery
PASS  4.concurrency-stale-409-then-applies
PASS  5.filters-state-and-modified-since
PASS  6.unauth-401-trash-commit
PASS  7.commit-hygiene-no-bookkeeping
TOTAL: 9 passed, 0 failed
```

## What each step proves

1. Text note: 201, note file on disk, state inbox, "add note" commit.
2. Audio end to end: multipart upload, chain starts at transcribe,
   transcript entry lands, buffer deleted, "transcribe" commits. Two
   commits per audio note (CompleteStep + DeleteBuffers sharing the
   message) is Go parity, internal/worker/worker.go:344-358.
3a. Outage: stub down, a new audio note books a retry.
3b. Killed mid-transcription (the DoD variant): stub delayed 4s, the
   note claimed (status running, zero transcript entries at kill
   time), backend kill -9'd, restarted.
3d. Recovery: both stranded notes transcribe after the restart. The
   killed note's post-kill transcript, against zero transcripts at
   kill time, proves boot re-arm and reprocessing.
4. Concurrency: stale base_modified answers 409; the current carrier
   applies (state todo).
5. Filters: state=todo and modified_since both include the patched
   note.
6. Auth and delete: unauthenticated GET answers 401; DELETE moves the
   note to .trash with a "delete" commit.
7. Hygiene: zero "retry" bookkeeping commits.

## Execution history: script defects, product exoneration

Runs 1-3 each failed on a defect in the acceptance script itself,
RCA'd and fixed; the product passed every step it was asked in every
run:

- Run 1 (7/9): the stub restarted on a new ephemeral port while the
  config kept the baked old URL (fix: the stub rebinds its recorded
  port across restarts); a fragile jq -e last-output filter assertion
  (fix: presence via index()).
- Run 2 (8/9): grep -q's early exit under pipefail turned git's
  SIGPIPE into a pipeline failure although the pattern matched
  (fix: consume the git log to a file before testing).
- Run 3 (7/9): the git log was dumped before the async transcribe
  commit landed (fix: refresh after the wait); the stub was launched
  with --mode ok plus a delay flag, but the stub sleeps only in
  Mode::Delay (fix: --mode delay; step 3b restructured to
  deterministic evidence, because mid-state status polls race the
  legitimate post-rearm re-claim).

## Disclosures inherited from the port

The stub's refuse mode answers 503 (httplib cannot close without a
response); malformed multipart never reaches the stub handler
(httplib's bare 400); no request drain at shutdown. Detail lives in
docs/GOTO-CXX-MAP.md and the worker feature review record.
