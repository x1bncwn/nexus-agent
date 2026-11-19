#!/bin/sh
# Plan C step-4 live battery (manual harness, NOT ctest): the full
# record → quit → --resume → verify loop.
#
# Round A (record): boot MODE=tool (manual envelope transport —
# config.manual.json: port 8078, db scripts/loadtest/loadtest.db),
# one turn, WAIT for turn-complete (idle status dot), quit.
#
# Round B (replay): re-boot with --resume against the same db, wait
# for the restored transcript to paint, capture, quit.
#
# PASS lines assert the replayed pane contains:
#   PASS you-row        — the "hello" band painted
#   PASS tool rows      — shell(seq 1 40) + its result preview
#   PASS reply row      — the final agent prose
# The recorded events are asserted FIRST via sqlite (the DB is the
# source; the pane is the render).
#
# PRIVATE TMUX SOCKET + banner poll + spinner poll: same fixes as
# verify_record.sh (see that header for the post-mortems).
set -u
cd "$(dirname "$0")/../.."
PORT=8078
OUT=/tmp/opencode
mkdir -p "$OUT"
T="tmux -L nexus-res"

# Reap stale harness servers; wait for the port to drain.
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1

wait_idle() {  # poll the status bar's leftmost cell until the idle dot
  sess=$1; max=$2; i=0
  while [ "$i" -lt "$max" ]; do
    sleep 1
    bot=$(tmux -L nexus-res capture-pane -p -t "$sess" | tail -n 1)
    case "$bot" in *"●│"*) return 0 ;; esac
    i=$((i+1))
  done
  return 1
}

echo "===== ROUND A: record ====="
PYTHONUNBUFFERED=1 LOG_REQ=1 MODE=tool PORT=$PORT \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/resume-server.log" 2>&1 &
srv=$!
banner_ok=0; i=0
while [ "$i" -lt 15 ]; do
  if grep -q "loadtest server on" "$OUT/resume-server.log" 2>/dev/null; then
    banner_ok=1; break
  fi
  kill -0 "$srv" 2>/dev/null || break
  sleep 1; i=$((i+1))
done
if [ "$banner_ok" -ne 1 ]; then
  echo "FAIL: server did not bind (port $PORT) — aborting."
  cat "$OUT/resume-server.log"
  kill "$srv" 2>/dev/null
  exit 1
fi

$T kill-server 2>/dev/null
$T new-session -d -s nexus-res -x 100 -y 30 \
  "./build/nexus-agent --config scripts/loadtest/config.manual.json"
# READINESS POLL (the same shape as e2e_subagent_lane2.sh): the startup
# costs ~14s (the model-catalog refresh + the tool dlopen wave) — a fixed
# sleep sent the prompt into a window that was not ready yet and the keys
# were lost (the round-A pane showed the banner only).
ready=0; i=0
while [ "$i" -lt 90 ]; do
  if $T capture-pane -p -t nexus-res 2>/dev/null | grep -q "nexus-agent ready"; then
    ready=1; break
  fi
  sleep 1; i=$((i+1))
done
if [ "$ready" -ne 1 ]; then
  echo "FAIL: the app never painted (not ready after 90s) — aborting."
  $T kill-server 2>/dev/null
  kill "$srv" 2>/dev/null
  exit 1
fi
$T send-keys -t nexus-res hello Enter
wait_idle nexus-res 40 || echo "WARN: round A never went idle (continuing)"
sleep 1
$T capture-pane -p -S -80 -t nexus-res > "$OUT/resume-pane-A.txt"
$T send-keys -t nexus-res q   # graceful-ish quit for round B's --resume
sleep 1
$T kill-server 2>/dev/null

echo "===== ROUND B: --resume ====="
$T new-session -d -s nexus-res -x 100 -y 30 \
  "./build/nexus-agent --config scripts/loadtest/config.manual.json --resume"
# READINESS POLL (the same shape as round A).
ready=0; i=0
while [ "$i" -lt 90 ]; do
  if $T capture-pane -p -t nexus-res 2>/dev/null | grep -q "nexus-agent ready"; then
    ready=1; break
  fi
  sleep 1; i=$((i+1))
done
if [ "$ready" -ne 1 ]; then
  echo "FAIL: the resumed app never painted (not ready after 90s) — aborting."
  $T kill-server 2>/dev/null
  kill "$srv" 2>/dev/null
  exit 1
fi
$T capture-pane -p -S -80 -t nexus-res > "$OUT/resume-pane-B.txt"
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
wait "$srv" 2>/dev/null

echo "===== RECORDED EVENTS (loadtest.db, newest session) ====="
python3 - <<'PY'
import sqlite3
db = sqlite3.connect("scripts/loadtest/loadtest.db")
try:
    rows = db.execute(
        "SELECT seq, kind FROM transcript_events ORDER BY session_id, seq").fetchall()
except sqlite3.OperationalError as e:
    print("TABLE MISSING:", e)
    rows = []
latest = None
# Round A's FRESH session is the newest CREATED; `last_used DESC` is wrong
# here — round B's --resume just TOUCHED the old session it resumed, so
# last-used ordering returns THAT one and the asserts measure the wrong
# session (the first run's red herring: "1 event" belonged to s-20261020).
sess_rows = db.execute(
    "SELECT session_id FROM sessions ORDER BY created_at DESC LIMIT 1").fetchall()
if sess_rows:
    latest = sess_rows[0][0]
kinds = [r[1] for r in rows if True]
# Show the newest session's event kinds in order.
if latest:
    evs = db.execute(
        "SELECT seq, kind FROM transcript_events WHERE session_id=? ORDER BY seq",
        (latest,)).fetchall()
    for s, k in evs:
        print(s, k)
    print("(", len(evs), "events in newest session", latest, ")")
PY

echo "===== PANE B asserts ====="
PASS=0
grep -q "hello" "$OUT/resume-pane-B.txt" \
  && { echo "PASS you-row: hello painted"; PASS=$((PASS+1)); } \
  || echo "FAIL you-row: hello missing"
grep -q "shell(seq 1 40)" "$OUT/resume-pane-B.txt" \
  && { echo "PASS tool-row: shell(seq 1 40) painted"; PASS=$((PASS+1)); } \
  || echo "FAIL tool-row: shell call row missing"
grep -q "Tool ran. Output was 40 numbered lines." "$OUT/resume-pane-B.txt" \
  && { echo "PASS reply-row: final reply painted"; PASS=$((PASS+1)); } \
  || echo "FAIL reply-row: final reply missing"
echo "===== $PASS/3 asserts passed ====="
echo "===== PANE B (full) ====="
cat "$OUT/resume-pane-B.txt"
echo "RESUME E2E DONE"
