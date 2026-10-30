#!/bin/sh
# Plan C step-2 verify (manual harness, NOT ctest): boot against
# MODE=tool (manual envelope transport — config.manual.json: port 8078,
# db scripts/loadtest/loadtest.db), one turn, quit, then dump
# transcript_events from the LOADTEST db (never the production db).
# Expect in seq order: line{you,hello}, tool_start{shell}, tool_end,
# tool_start{glob}, tool_end, line{agent,final reply}.
#
# Round-3 fixes (2026-10-22, from round-2 forensics):
#  - pkill leftover fake_sse_server.py BEFORE bind: round-2's app talked
#    to a STALE nativetool server still holding port 8078 (its pass
#    counters were spent, so the app got pass-2 prose with ZERO tool
#    rows — the harness's own server had failed to bind silently).
#  - BIND ASSERTION: abort unless the harness's own log shows the
#    "loadtest server on" banner — a failed bind can never masquerade
#    as a pass again.
#  - PRIVATE TMUX SOCKET (`-L nexus-rec`): the shared default socket
#    answers "access not allowed" from this process tree.
#  - BOOT EVIDENCE via a stamp file + find -newer: the live operator
#    session's per-run log is written CONTINUOUSLY, so mtime-sorted
#    "newest log" is always the LIVE session's, never the dead loadtest
#    app's (round-2's false negative).
#  - Dump carries session_id: loadtest.db accumulates a fresh session
#    per boot; seq restarts at 0 each, so cross-session rows interleave
#    in a seq-only dump.
set -u
cd "$(dirname "$0")/../.."
PORT=8078
OUT=/tmp/opencode
mkdir -p "$OUT"
T="tmux -L nexus-rec"

# Reap leftover harness servers so OUR server owns the port (these are
# disposable loadtest scratch processes; nothing else runs this script).
pkill -f fake_sse_server.py 2>/dev/null
sleep 1

# PYTHONUNBUFFERED=1: the banner print is block-buffered when stdout is a
# file (not a tty) — the 1s bind-assert grep read an EMPTY log on rounds
# 4-7 and aborted on a server that had actually bound. Unbuffered makes
# the banner hit the file immediately.
PYTHONUNBUFFERED=1 LOG_REQ=1 MODE=tool PORT=$PORT \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/record-server.log" 2>&1 &
srv=$!
# BANNER POLL (round-9 fix): the old fixed 1s wait + single grep aborted on
# a server that was still STARTING — the direct bind test passes at 2s, so
# rounds 4-8 raced python's cold start and then killed the server themselves.
# Poll up to 15s; break early if the process DIED (a bind failure leaves a
# traceback in the log — surface it, don't guess).
banner_ok=0
i=0
while [ "$i" -lt 15 ]; do
  if grep -q "loadtest server on" "$OUT/record-server.log" 2>/dev/null; then
    banner_ok=1
    break
  fi
  if ! kill -0 "$srv" 2>/dev/null; then
    break  # process gone: fall through with whatever the log holds
  fi
  sleep 1
  i=$((i+1))
done
if [ "$banner_ok" -ne 1 ]; then
  echo "SERVER FAILED TO BIND (port $PORT) — aborting."
  cat "$OUT/record-server.log"
  kill "$srv" 2>/dev/null
  exit 1
fi

# Boot-evidence stamp: app log files created after this moment belong to
# the loadtest app's own run.
STAMP="$OUT/record-boot-stamp"
touch "$STAMP"

$T kill-server 2>/dev/null
$T new-session -d -s nexus-rec -x 100 -y 30 \
  "./build/nexus-agent --config scripts/loadtest/config.manual.json"
sleep 2
$T ls > "$OUT/record-tmux-ls.txt" 2>&1
$T send-keys -t nexus-rec hello Enter
# TURN-COMPLETE POLL (round-12 fix): rounds 9/11 raced the engine's ~9s
# inter-round latency with a fixed 10s window — round 11 captured MID-TURN
# (shell started, no result; status bar still spinning). Poll instead:
# while a braille spinner occupies the status bar's leftmost cell the turn
# is live; the idle dot means BusyChanged 0 landed and every row is
# painted. Bounded at 30s.
i=0
while [ "$i" -lt 30 ]; do
  sleep 1
  bot=$($T capture-pane -p -t nexus-rec | tail -n 1)
  case "$bot" in
    *"●│"*) break ;;
  esac
  i=$((i+1))
done
sleep 1
$T capture-pane -p -S -80 -t nexus-rec > "$OUT/record-pane.txt"
$T kill-session -t nexus-rec 2>/dev/null
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
wait "$srv" 2>/dev/null

echo "===== PANE ====="
cat "$OUT/record-pane.txt"
echo "===== tmux ls (private socket) ====="
cat "$OUT/record-tmux-ls.txt"
echo "===== app boot evidence ====="
new_log=$(find . -maxdepth 1 -name 'nexus-agent-*.log' -newer "$STAMP" | sort | tail -1)
if [ -n "$new_log" ]; then
  echo "app log: $new_log"
  tail -n 15 "$new_log"
else
  echo "NO NEW APP LOG — the app may not have booted"
fi
echo "===== transcript_events (loadtest.db, newest session) ====="
python3 - <<'PY'
import sqlite3
db = sqlite3.connect("scripts/loadtest/loadtest.db")
try:
    rows = db.execute(
        "SELECT session_id, seq, kind, substr(payload,1,140) FROM transcript_events"
        " ORDER BY session_id, seq").fetchall()
except sqlite3.OperationalError as e:
    print("TABLE MISSING:", e)
else:
    if not rows:
        print("(no rows)")
    latest = rows[-1][0] if rows else None
    shown = 0
    for r in rows:
        if r[0] == latest:
            print(r)
            shown += 1
    print("(", shown, "rows in newest session", latest, ")")
PY
echo "RECORD VERIFY DONE"
