#!/usr/bin/env bash
# C++ acceptance walkthrough (mirror of docs/cards/phase-1-mvp.md
# §Acceptance script, executed against the REAL binaries: the lucien
# process and the stub_whisper binary). Steps: text note, audio
# transcription end to end, whisper outage retry, killed-mid-
# transcription boot recovery (the DoD variant), concurrency 409,
# filters, delete/auth, commit hygiene.
#
# Usage: LUCIEN_BIN=... STUB_BIN=... ./acceptance.sh
# Defaults point at the bazel-bin outputs of the cpp workspace.
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$HERE/../.." && pwd)"
LUCIEN_BIN="${LUCIEN_BIN:-$REPO_ROOT/cpp/bazel-bin/app/lucien}"
STUB_BIN="${STUB_BIN:-$REPO_ROOT/cpp/bazel-bin/testing/stub_whisper/stub_whisper}"
FIXTURE="$REPO_ROOT/tests/fixtures/sample.m4a"

for b in "$LUCIEN_BIN" "$STUB_BIN" "$FIXTURE"; do
    [ -x "$b" ] || [ -f "$b" ] || { echo "MISSING: $b" >&2; exit 2; }
done
for t in curl jq git sha256sum; do
    command -v "$t" >/dev/null || { echo "MISSING TOOL: $t" >&2; exit 2; }
done

WORK="$(mktemp -d)"
NOTES_DIR="$WORK/notes"
mkdir -p "$NOTES_DIR"

PASS_COUNT=0
FAIL_COUNT=0
declare -a RESULTS
BACKEND_PID=""
STUB_PID=""
B=""
STUB_ADDR=""
STUB_PORT=""
TOKEN="e2e-token-not-a-secret"

teardown() {
    [ -n "$BACKEND_PID" ] && kill "$BACKEND_PID" 2>/dev/null
    [ -n "$STUB_PID" ] && kill "$STUB_PID" 2>/dev/null
    wait 2>/dev/null
    return 0
}
trap teardown EXIT

step() { # step NAME OK_FLAG
    if [ "$2" = "0" ]; then
        RESULTS+=("PASS  $1")
        PASS_COUNT=$((PASS_COUNT + 1))
    else
        RESULTS+=("FAIL  $1")
        FAIL_COUNT=$((FAIL_COUNT + 1))
    fi
}

start_stub() { # start_stub [extra flags...] ; sets STUB_ADDR, STUB_PORT
    # First launch binds an ephemeral port and RECORDS it; every later
    # launch rebinds that SAME port, so the whisper_url baked into
    # lucien.toml stays valid across stub restarts (the outage step
    # kills and restarts the stub).
    local port_arg="--port"
    local port_val="0"
    if [ -n "$STUB_PORT" ]; then
        port_val="$STUB_PORT"
    fi
    "$STUB_BIN" "$port_arg" "$port_val" "$@" 2> "$WORK/stub.err" &
    STUB_PID=$!
    local i
    for i in $(seq 1 100); do
        if grep -q "addr=" "$WORK/stub.err" 2>/dev/null; then
            STUB_ADDR="$(sed -n 's/.*addr=\([^ ]*\).*/\1/p' "$WORK/stub.err" | head -1)"
            STUB_PORT="${STUB_ADDR##*:}"
            return 0
        fi
        sleep 0.05
    done
    echo "stub failed to announce addr" >&2
    return 1
}

stop_stub() {
    if [ -n "$STUB_PID" ]; then
        kill "$STUB_PID" 2>/dev/null
        wait "$STUB_PID" 2>/dev/null
    fi
    STUB_PID=""
}

start_backend() { # start_backend ; sets B
    "$LUCIEN_BIN" --config "$WORK/lucien.toml" 2> "$WORK/backend.err" &
    BACKEND_PID=$!
    local i
    for i in $(seq 1 200); do
        if grep -q "^addr=" "$WORK/backend.err" 2>/dev/null; then
            B="$(sed -n 's/^addr=\([^ ]*\)/\1/p' "$WORK/backend.err" | head -1)"
            return 0
        fi
        sleep 0.05
    done
    echo "backend failed to announce addr" >&2
    cat "$WORK/backend.err" >&2
    return 1
}

stop_backend_hard() { # kill -9, simulating a crash
    if [ -n "$BACKEND_PID" ]; then
        kill -9 "$BACKEND_PID" 2>/dev/null
        wait "$BACKEND_PID" 2>/dev/null
    fi
    BACKEND_PID=""
    # Preserve the first instance's log: start_backend truncates.
    [ -f "$WORK/backend.err" ] && mv "$WORK/backend.err" "$WORK/backend.err.first"
}

auth() { printf 'Authorization: Bearer %s' "$TOKEN"; }

note_json() { # note_json ID FIELD
    curl -s "http://$B/v1/notes/$1" -H "$(auth)" | jq -r ".$2"
}

wait_for() { # wait_for SECONDS FN ARGS... ; polls every 0.2s
    local deadline=$((SECONDS + $1))
    shift
    while [ $SECONDS -lt $deadline ]; do
        if "$@"; then return 0; fi
        sleep 0.2
    done
    return 1
}

# Git-log checks CONSUME BEFORE TESTING: `git log | grep -q` lets grep
# exit on the first match while git is still writing, git dies of
# SIGPIPE (141), and pipefail propagates that as a pipeline failure
# even though the pattern matched (reproduced 20/20 on the newest
# commit). Dump the log to a file once, then grep the file.
refresh_gitlog() {
    git -C "$NOTES_DIR" log --oneline > "$WORK/gitlog.txt"
}
log_has() { # log_has PATTERN
    grep -q "$1" "$WORK/gitlog.txt"
}

# Predicate functions (globals B/TOKEN are visible to them).
has_transcript() { # has_transcript ID
    curl -s "http://$B/v1/notes/$1" -H "$(auth)" |
        jq -e '[.entries[] | select(.kind=="transcript")] | length > 0' >/dev/null
}
retry_ge() { # retry_ge ID N
    [ "$(note_json "$1" processing.retry_count)" -ge "$2" ] 2>/dev/null
}
status_is() { # status_is ID STATUS
    [ "$(note_json "$1" processing.status)" = "$2" ]
}

# ---------------------------------------------------------------- setup
HASH="$(printf '%s' "$TOKEN" | sha256sum | awk '{print $1}')"

start_stub --mode ok || exit 2
WHISPER_URL="http://${STUB_ADDR}/v1/audio/transcriptions"

cat > "$WORK/lucien.toml" <<EOF
bind = "127.0.0.1"
port = 0
notes_dir = "$NOTES_DIR"
index_path = "$WORK/index.sqlite"
whisper_url = "$WHISPER_URL"
whisper_language = "auto"
backoff_base_seconds = 1
backoff_factor = 2
backoff_cap_seconds = 4
max_retries = 10
worker_idle_poll_seconds = 1
trash_retention_days = 30
max_upload_mb = 5

[[clients]]
name = "e2e"
token_sha256 = "$HASH"
EOF

start_backend || exit 2

# ------------------------------------------------------- 1. text note
RESP=$(curl -s -X POST "http://$B/v1/notes" -H "$(auth)" \
    -H 'Content-Type: application/json' -d '{"text":"buy milk"}')
ID1="$(echo "$RESP" | jq -r .id)"
ok=0
refresh_gitlog
{ [ -n "$ID1" ] && [ "$ID1" != "null" ] &&
    [ -f "$NOTES_DIR/$ID1.json" ] &&
    [ "$(jq -r .state "$NOTES_DIR/$ID1.json")" = "inbox" ] &&
    log_has "add note $ID1"; } || ok=1
step "1.text-note-file-state-commit" $ok

# ------------------------------------- 2. audio note transcribes e2e
cp "$FIXTURE" "$WORK/sample.m4a"
RESP=$(curl -s -X POST "http://$B/v1/notes" -H "$(auth)" \
    -F "file=@$WORK/sample.m4a")
ID2="$(echo "$RESP" | jq -r .id)"
ok=0
LAND_STEP="$(note_json "$ID2" processing.step)"
{ [ -n "$ID2" ] && [ "$ID2" != "null" ] &&
    { [ "$LAND_STEP" = "transcribe" ] || [ "$LAND_STEP" = "tag" ]; } &&
    wait_for 30 has_transcript "$ID2" &&
    refresh_gitlog &&
    [ ! -f "$NOTES_DIR/$ID2.1.m4a" ] &&
    log_has "transcribe $ID2"; } || ok=1
step "2.audio-transcribe-e2e" $ok

# ------------- 3. outage retry + killed-mid-transcription boot recovery
# 3a. stub down: a new audio note books a retry.
stop_stub
RESP=$(curl -s -X POST "http://$B/v1/notes" -H "$(auth)" \
    -F "file=@$WORK/sample.m4a")
ID3="$(echo "$RESP" | jq -r .id)"
ok=0
wait_for 15 retry_ge "$ID3" 1 || ok=1
step "3a.outage-books-retry" $ok

# 3b. stub back but SLOW (the stub sleeps only in Mode::Delay); claim
# ID4 and kill the backend MID-transcription. The deterministic
# evidence: at claim time the note holds NO transcript yet (the
# transcription is in flight), so a transcript appearing after the
# kill can only have come from re-arming and re-processing.
start_stub --mode delay --delay-ms 4000 || exit 2
RESP=$(curl -s -X POST "http://$B/v1/notes" -H "$(auth)" \
    -F "file=@$WORK/sample.m4a")
ID4="$(echo "$RESP" | jq -r .id)"
CLAIMED=0
EMPTY_AT_KILL=0
if wait_for 15 status_is "$ID4" running; then
    CLAIMED=1
    ENTRY_COUNT=$(curl -s "http://$B/v1/notes/$ID4" -H "$(auth)" |
        jq '[.entries[] | select(.kind=="transcript")] | length')
    [ "$ENTRY_COUNT" = "0" ] && EMPTY_AT_KILL=1
fi
stop_backend_hard
# 3c. restart: boot recovery re-arms the killed note. Intermediate
# statuses are NOT asserted: after re-arm the worker legitimately
# re-claims within milliseconds, so any mid-state poll races.
start_backend || exit 2
ok=0
{ [ "$CLAIMED" = "1" ] && [ "$EMPTY_AT_KILL" = "1" ]; } || ok=1
step "3b.killed-mid-transcription-evidence" $ok

# 3d. both stranded notes transcribe after recovery: ID4's transcript
# arriving POST-KILL (with zero transcripts at kill time) proves the
# re-arm + reprocess path end to end.
ok=0
{ wait_for 30 has_transcript "$ID3" &&
    wait_for 30 has_transcript "$ID4"; } || ok=1
step "3d.stranded-notes-transcribe-after-recovery" $ok

# ------------------------------------------------------ 4. concurrency
MOD="$(note_json "$ID1" modified)"
CODE=$(curl -s -o /dev/null -w '%{http_code}' -X PATCH "http://$B/v1/notes/$ID1" \
    -H "$(auth)" -H 'Content-Type: application/json' \
    -d '{"base_modified":"1970-01-01T00:00:00Z","state":"todo"}')
ok=0
NEW_STATE=$(curl -s -X PATCH "http://$B/v1/notes/$ID1" -H "$(auth)" \
    -H 'Content-Type: application/json' \
    -d "{\"base_modified\":\"$MOD\",\"state\":\"todo\"}" | jq -r .state)
{ [ "$CODE" = "409" ] && [ "$NEW_STATE" = "todo" ]; } || ok=1
step "4.concurrency-stale-409-then-applies" $ok

# --------------------------------------------------- 5. filters and cursor
ok=0
T0="$(date -u -d "@$(( $(date +%s) - 120 ))" '+%Y-%m-%dT%H:%M:%SZ')"
# Presence assertion via index(): jq -e on ".notes[].id == ..." exits on
# the LAST output value, and the list serves modified-descending order,
# so a satisfied ID sorting first would fail the assertion despite
# being present.
{ curl -s "http://$B/v1/notes?state=todo" -H "$(auth)" |
    jq -e --arg id "$ID1" '[.notes[].id] | index($id) != null' >/dev/null &&
    curl -s "http://$B/v1/notes?modified_since=$T0" -H "$(auth)" |
    jq -e --arg id "$ID1" '[.notes[].id] | index($id) != null' >/dev/null; } || ok=1
step "5.filters-state-and-modified-since" $ok

# ------------------------------------------------------------ 6. delete/auth
CODE=$(curl -s -o /dev/null -w '%{http_code}' "http://$B/v1/notes")
curl -s -X DELETE "http://$B/v1/notes/$ID1" -H "$(auth)" >/dev/null
ok=0
refresh_gitlog
{ [ "$CODE" = "401" ] &&
    [ -f "$NOTES_DIR/.trash/$ID1.json" ] &&
    log_has "delete $ID1"; } || ok=1
step "6.unauth-401-trash-commit" $ok

# --------------------------------------------- 7. no bookkeeping commits
refresh_gitlog
RETRY_COMMITS=$(grep -c "retry" "$WORK/gitlog.txt" || true)
COMMITS=$(git -C "$NOTES_DIR" rev-list --count HEAD)
ok=0
{ [ "$RETRY_COMMITS" = "0" ] && [ "$COMMITS" -gt 0 ]; } || ok=1
step "7.commit-hygiene-no-bookkeeping" $ok

# ---------------------------------------------------------------- summary
echo
echo "== C++ acceptance summary =="
for r in "${RESULTS[@]}"; do echo "$r"; done
echo "TOTAL: $PASS_COUNT passed, $FAIL_COUNT failed"
echo "workspace: $WORK"
[ "$FAIL_COUNT" = "0" ]
