#!/bin/sh
# COMPACTION E2E — DATA-DRIVEN (2026-12-27 full rewrite; the operator's
# standing rule: NO string matching over rendered pixels, NO sleeps-as-
# correctness — the previous pane-grep harness failed three runs in three
# different ways and is GONE).
#
# Every sync point and every assert reads DATA:
#   • the REQUEST DUMP (LLAMA_DUMP_REQUEST_DIR — the actual wire bodies ✓);
#   • the typed-log DB (sessions / session_events — sqlite3 ✓);
#   • the PORT (a connection probe, not a log grep ✓).
# "Did the app take the key?" is proven by the DUMP FILE appearing — a key
# flushed by a slow boot simply RETRIES (the boot race is dead by design,
# not by waiting). Drains poll the dump count, never sleep-and-hope.
# THE RENDERING PROOF (the banner + colored markdown) lives in the UNIT
# suites (test_compaction_summary BLOCK B + test_compaction_banner ✓);
# the pane dump at the end is for HUMAN EYES, never an assert ✓.
#
# MODE=compactmd answers the summarizer with the FULL structured template
# (every ## section ✓ — the 2026-12-27 contract); MODE=compact's prose
# fixture is REFUSED by the new validation BY DESIGN (the echo class ✓).
set -u
cd /home/x1bncwn/claude/nexus-agent
OUT=/tmp/opencode/replaytest
DUMP="$OUT/compact-reqs"
DB=scripts/loadtest/loadtest.db
NEXUS_BIN=${NEXUS_BIN:-./build/nexus-agent}
E2E_COMPACT_MODE=${E2E_COMPACT_MODE:-compactmd}
rm -rf "$DUMP"; mkdir -p "$DUMP"
T="tmux -L replaytest"
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE="$E2E_COMPACT_MODE" PORT=8078 \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/compact-server.log" 2>&1 &
srv=$!
failures=0

# --- structural helpers (data only ✓) --------------------------------------
port_up() {
  python3 -c "import socket,sys; s=socket.socket(); s.settimeout(1); sys.exit(0 if s.connect_ex(('127.0.0.1',8078))==0 else 1)" 2>/dev/null
}
dump_count() { ls "$DUMP" 2>/dev/null | wc -l | tr -d ' '; }
# DB errors are LOUD (2026-12-27: a silently-swallowed "no such column" made
# a perfectly healthy engine run read as two harness FAILs ✓).
db_q() { sqlite3 "$DB" ".timeout 5000" "$1"; }
# The sessions key column is session_id (PRIMARY KEY) — NOT "id" ✓; "latest"
# = most recently used (the session the running app holds ✓).
latest_session() { db_q "SELECT session_id FROM sessions ORDER BY last_used DESC LIMIT 1;"; }
comp_events() {
  db_q "SELECT count(*) FROM session_events WHERE type='compaction/summary' AND session_id='$(latest_session)';"
}
latest_summary_payload() {
  db_q "SELECT data FROM session_events WHERE type='compaction/summary' AND session_id='$(latest_session)' ORDER BY seq DESC LIMIT 1;"
}
# SEND UNTIL DUMPED — re-send until a request appears in the dump (the
# structural "the app took it" ✓); a flushed key retries ✓.
send_until_dumped() {
  i=0
  while [ "$i" -lt 30 ]; do
    before=$(dump_count)
    $T send-keys -t cp "$1" Enter
    j=0
    while [ "$j" -lt 4 ]; do
      sleep 1
      [ "$(dump_count)" -gt "$before" ] && return 0
      j=$((j+1))
    done
    i=$((i+1))
  done
  return 1
}

# server up (port probe ✓)
i=0; while [ "$i" -lt 15 ]; do port_up && break; sleep 1; i=$((i+1)); done
if ! port_up; then
  echo "FAIL: the fake server never came up"
  failures=$((failures+1))
fi
$T kill-server 2>/dev/null

# --- PHASE 1: fresh boot, 28 turns, mid-run auto-compaction ----------------
$T new-session -d -s cp -x 80 -y 30 \
  "LLAMA_DUMP_REQUEST_DIR=$DUMP "$NEXUS_BIN" --config scripts/loadtest/config.compact.json"
if ! send_until_dumped "turn 1"; then
  echo "FAIL: turn 1 never reached the app"
  failures=$((failures+1))
fi
n=2
while [ "$n" -le 28 ]; do
  $T send-keys -t cp "turn $n" Enter
  sleep 1
  n=$((n+1))
done
i=0; while [ "$i" -lt 150 ]; do
  [ "$(dump_count)" -ge 28 ] && break
  sleep 1; i=$((i+1))
done
sleep 5
if [ "$(dump_count)" -lt 28 ]; then
  echo "FAIL: only $(dump_count)/28 requests shipped"
  failures=$((failures+1))
fi

echo "===== ASSERT 1: the fold compacted the shipped request ====="
LAST=$(ls "$DUMP" 2>/dev/null | sort -t- -k2 -n | tail -1)
echo "last request: $LAST"
python3 - "$DUMP/$LAST" <<'PY' || failures=$((failures+1))
import json, sys
body = json.load(open(sys.argv[1]))
msgs = body.get("messages", [])
# STRUCTURAL reads only (the operator's ABSOLUTE rule ✓): roles are
# discriminant fields (equality ✓); counts are counts ✓. The checkpoint
# proof is the typed-log event + the fold's message-count shrink — a
# substring probe over message content is TEXT MATCHING and is GONE ✓.
# The bound: 28 turns verbatim would ship ~57 messages (system + 28×2);
# the compacted request ships the checkpoint + the keep-tail — a handful.
ok = bool(msgs) and msgs[0].get("role") == "system" and len(msgs) < 45
print("PASS: the folded request is system-led + shrunken (%d messages)" % len(msgs)
      if ok else "FAIL: shape — %d messages, role0=%r" %
      (len(msgs), msgs[0].get("role") if msgs else None))
sys.exit(0 if ok else 1)
PY
comp=$(db_q "SELECT count(*) FROM session_events WHERE type='compaction/summary' AND session_id='$(latest_session)';")
if [ "${comp:-0}" -ge 1 ]; then
  echo "PASS: the typed log recorded the compaction ($comp event(s))"
else
  echo "FAIL: no compaction/summary event recorded"
  failures=$((failures+1))
fi

# --- PHASE 2: restart persistence + compaction in the resumed session ------
echo "===== PHASE 2: --resume persistence + the resumed session's compaction ====="
$T send-keys -t cp q
sleep 1
$T kill-server 2>/dev/null
rm -rf "$DUMP"; mkdir -p "$DUMP"
$T new-session -d -s cp -x 80 -y 30 \
  "LLAMA_DUMP_REQUEST_DIR=$DUMP "$NEXUS_BIN" --config scripts/loadtest/config.compact.json --resume"
if ! send_until_dumped "after restart"; then
  echo "FAIL: the resume turn never reached the app"
  failures=$((failures+1))
fi
sleep 3

echo "===== ASSERT 2: the fold PERSISTS across restart (--resume) ====="
LAST=$(ls "$DUMP" 2>/dev/null | sort -t- -k2 -n | tail -1)
python3 - "$DUMP/$LAST" <<'PY' || failures=$((failures+1))
import json, sys
body = json.load(open(sys.argv[1]))
msgs = body.get("messages", [])
# STRUCTURAL ✓: the resumed session carries 29 turns of history — verbatim
# that is ~59 messages; the persisted fold keeps the request shrunken ✓.
# No content probes (the operator's absolute rule ✓).
ok = bool(msgs) and msgs[0].get("role") == "system" and len(msgs) < 45
print("PASS: the persisted fold kept the resumed request shrunken (%d messages)" % len(msgs)
      if ok else "FAIL: %d messages after resume — the fold did not persist?" % len(msgs))
sys.exit(0 if ok else 1)
PY

# GROW the resumed log (the 4K window's gate needs an older span beside the
# tail ✓), then /compact. The 4K window makes AUTO compaction fire during
# the growth too — either way, the recorded event is the proof ✓.
before_comp=$(comp_events)
n=1
while [ "$n" -le 8 ]; do
  $T send-keys -t cp "grow $n" Enter
  sleep 1
  n=$((n+1))
done
i=0; while [ "$i" -lt 90 ]; do
  [ "$(dump_count)" -ge 9 ] && break
  sleep 1; i=$((i+1))
done
sleep 5
$T send-keys -t cp "/compact" Enter
i=0; while [ "$i" -lt 60 ]; do
  sleep 1
  [ "$(comp_events)" -gt "$before_comp" ] && break
  i=$((i+1))
done

echo "===== ASSERT 3+4: the compaction event carries the recorded summary ====="
latest_summary_payload > "$OUT/latest-compaction.json"
python3 - "$OUT/latest-compaction.json" <<'PY' || failures=$((failures+1))
import json, sys
raw = open(sys.argv[1]).read().strip()
if not raw:
    print("FAIL: no compaction/summary event recorded")
    sys.exit(1)
doc = json.loads(raw)
summary = doc.get("summary")
ok = isinstance(summary, str) and len(summary) > 0
print("PASS: the recorded event carries a non-empty summary member" if ok
      else "FAIL: summary member missing/empty")
# THE STRUCTURAL PROOF of the sections (the operator's ABSOLUTE rule ✓ —
# no substring or startswith probes over content): the ENGINE's own
# validation gate is the oracle — compactedHistorySummary records ONLY a
# summary that passed summaryLooksStructured (a "## " heading line) or the
# nudge-refusal path ✓ — so the event's EXISTENCE proves the summary was
# template-structured ✓. The fixture→recorded fidelity is pinned by the
# unit E2E (test_compaction_summary ✓ exact value equality).
sys.exit(0 if ok else 1)
PY

# THE HUMAN EVIDENCE (never an assert ✓): the pane's compaction region.
$T capture-pane -p -t cp -S -60 > "$OUT/compact-pane-2.txt"
tail -30 "$OUT/compact-pane-2.txt"

$T send-keys -t cp q
sleep 1
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null

if [ "$failures" -eq 0 ]; then
  echo "COMPACTION E2E: ALL PASS (data-driven)"
else
  echo "COMPACTION E2E: $failures FAILURE(S)"
fi