#!/bin/sh
# PARALLEL background subagent lanes + navigation live battery
# (the 2026-10-30 nav verification — the follow-up to
# e2e_subagent_lane.sh, which covers the SINGLE-child case).
#
# MODE=subbg2 (manual envelope transport — config.manual.json: port 8078,
# db scripts/loadtest/loadtest.db): the parent's FIRST request calls the
# subagent tool TWICE in one envelope (background:true) — the engine groups
# the same-round calls into ONE runBackground, so BOTH children run
# CONCURRENTLY and the UI has TWO lanes.
#
# The asserts:
#   PASS two lanes      — TWO child sessions carry their own tool rounds
#                          (the per-child transcript_events rows)
#   PASS affordance rows — the main transcript shows BOTH children's
#                          "↳ <desc> — running" rows
#   PASS picker         — Down shows the picker with both lanes
#   PASS nav beta       — the picker's Down + Enter focuses the SECOND
#                          (beta) lane: its reasoning + tool row paint
#   PASS nav sibling    — the RIGHT arrow walks to the alpha lane: its
#                          own reasoning + tool row paint
#   PASS esc            — Esc returns to the parent (the main transcript's
#                          own rows are back)
#   PASS per-lane focus — the parent's rows stay out of the focused lane
#                          (no cross-talk: the main lane's own content is
#                          NOT visible while a child lane is focused)
#
# PRIVATE TMUX SOCKET + banner poll (same fixes as e2e_subagent_lane.sh).
set -u
cd "$(dirname "$0")/../.."
PORT=8078
OUT=/tmp/opencode
mkdir -p "$OUT"
T="tmux -L nexus-lane2"

# Reap stale harness servers; wait for the port to drain. NEVER pkill by a
# pattern that appears in THIS script's own command line (the self-kill
# trap: the wrapper's cmdline matches the pattern).
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1

echo "===== ROUND B: two parallel background children + lane navigation ====="
PYTHONUNBUFFERED=1 LOG_REQ=1 MODE=subbg2 PORT=$PORT \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/lane2-server.log" 2>&1 &
srv=$!
banner_ok=0; i=0
while [ "$i" -lt 15 ]; do
  if grep -q "loadtest server on" "$OUT/lane2-server.log" 2>/dev/null; then
    banner_ok=1; break
  fi
  kill -0 "$srv" 2>/dev/null || break
  sleep 1; i=$((i+1))
done
if [ "$banner_ok" -ne 1 ]; then
  echo "FAIL: server did not bind (port $PORT) — aborting."
  cat "$OUT/lane2-server.log"
  kill "$srv" 2>/dev/null
  exit 1
fi

$T kill-server 2>/dev/null
$T new-session -d -s nexus-lane2 -x 110 -y 34 \
  "./build/nexus-agent --config scripts/loadtest/config.manual.json"
# READINESS POLL: the startup costs ~14s (the model-catalog refresh + the
# tool dlopen wave).
ready=0; i=0
while [ "$i" -lt 90 ]; do
  if $T capture-pane -p -t nexus-lane2 2>/dev/null | grep -q "nexus-agent ready"; then
    ready=1; break
  fi
  sleep 1; i=$((i+1))
done
if [ "$ready" -ne 1 ]; then
  echo "FAIL: the app never painted (not ready after 90s) — aborting."
  $T capture-pane -p -S -90 -t nexus-lane2 > "$OUT/lane2-pane-main.txt"
  cat "$OUT/lane2-pane-main.txt"
  $T kill-server 2>/dev/null
  kill "$srv" 2>/dev/null
  exit 1
fi

# Snapshot the child sessions BEFORE the run: the loadtest DB accumulates
# every prior run's children, so the "two lanes" assert must count only the
# sessions THIS run created (a historical count would pass vacuously).
python3 - <<'PY' > "$OUT/lane2-before-sessions.txt"
import sqlite3
db = sqlite3.connect("scripts/loadtest/loadtest.db")
try:
    rows = db.execute(
        "SELECT DISTINCT session_id FROM transcript_events "
        "WHERE session_id LIKE '%-sub-%'").fetchall()
except sqlite3.OperationalError:
    rows = []
for (sid,) in rows:
    print(sid)
PY

$T send-keys -t nexus-lane2 "launch two background children" Enter

# Poll for BOTH affordance rows in the main transcript.
lanes=0; i=0
while [ "$i" -lt 60 ]; do
  pane=$($T capture-pane -p -t nexus-lane2 2>/dev/null)
  if echo "$pane" | grep -q "alpha" && echo "$pane" | grep -q "beta"; then
    lanes=1; break
  fi
  sleep 1; i=$((i+1))
done
sleep 2
$T capture-pane -p -t nexus-lane2 > "$OUT/lane2-pane-main.txt"

# THE CURRENT KEY PATH (the 2026-11-22 opencode bundle): the PLAIN Down
# arrow opens the SUBAGENT PICKER (opencode's `session.child.first` - a
# picker, not a direct lane focus). It reaches the picker through the D6
# refusal fallback: the input's caret takes the key first, then the prompt
# history, and only a REFUSAL opens the picker (an EMPTY input refuses).
# The ALT arrow family is GONE (the old M-Right here drove a dead key - the
# 2026-12-01 finding).
#
# The picker lists both lanes (live first); the picker's own up/down move
# its selection (one press, one move); Enter focuses the selected one; the
# RIGHT arrow walks the siblings; Esc returns to the parent (the lane's
# "Esc to return" marker).
$T send-keys -t nexus-lane2 Down
sleep 2
$T capture-pane -p -t nexus-lane2 > "$OUT/lane2-pane-tree.txt"

# Down in the picker: select the SECOND lane (beta); Enter focuses it.
$T send-keys -t nexus-lane2 Down
sleep 1
$T send-keys -t nexus-lane2 Enter
sleep 2
$T capture-pane -p -t nexus-lane2 > "$OUT/lane2-pane-beta.txt"

# The RIGHT arrow walks to the sibling lane (the alpha one) - capture it.
$T send-keys -t nexus-lane2 Right
sleep 2
$T capture-pane -p -t nexus-lane2 > "$OUT/lane2-pane-alpha.txt"

# Esc: back to the parent (opencode's `session.parent` - the lane view's
# "Esc to return" marker).
$T send-keys -t nexus-lane2 Escape
sleep 2
$T capture-pane -p -t nexus-lane2 > "$OUT/lane2-pane-back.txt"

$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
wait "$srv" 2>/dev/null

echo "===== CHILD SESSION EVENTS (loadtest.db) ====="
python3 - <<'PY'
import sqlite3
db = sqlite3.connect("scripts/loadtest/loadtest.db")
try:
    rows = db.execute(
        "SELECT session_id, seq, kind FROM transcript_events "
        "WHERE session_id LIKE '%-sub-%' ORDER BY session_id, seq").fetchall()
except sqlite3.OperationalError as e:
    print("TABLE MISSING:", e)
    rows = []
sessions = {}
for sid, seq, kind in rows:
    sessions.setdefault(sid, []).append((seq, kind))
for sid, evs in sessions.items():
    print(sid, "->", [k for _, k in evs])
print("CHILD_SESSIONS=%d" % len(sessions))
PY

echo "===== PANE ASSERTS ====="
PASS=0
TOTAL=8

# 1) TWO NEW child sessions carry their OWN tool rounds (the parallel
#    spawn registered two children; each ran its shell round). Only the
#    sessions created AFTER the before-snapshot count — the DB keeps every
#    prior run's children.
two_children=$(python3 - <<'PY'
import sqlite3
before = set(l.strip() for l in
            open("/tmp/opencode/lane2-before-sessions.txt") if l.strip())
db = sqlite3.connect("scripts/loadtest/loadtest.db")
try:
    rows = db.execute(
        "SELECT session_id, kind FROM transcript_events "
        "WHERE session_id LIKE '%-sub-%' ORDER BY seq").fetchall()
except sqlite3.OperationalError:
    rows = []
new_with_tools = set(sid for sid, kind in rows
                      if kind in ("tool_start", "tool_end")
                      and sid not in before)
print("yes" if len(new_with_tools) >= 2 else "no")
PY
)
if [ "$two_children" = "yes" ]; then
  echo "PASS two lanes: two child sessions carry their own tool rounds"
  PASS=$((PASS+1))
else
  echo "FAIL two lanes: fewer than two child sessions with tool rounds"
fi

# 2) BOTH affordance rows in the main transcript.
if grep -q "↳ alpha" "$OUT/lane2-pane-main.txt" &&
   grep -q "↳ beta" "$OUT/lane2-pane-main.txt"; then
  echo "PASS affordance rows: both children have a main-transcript row"
  PASS=$((PASS+1))
else
  echo "FAIL affordance rows: missing an '↳ alpha' / '↳ beta' row"
fi

# 3) the SUBAGENT PICKER lists both lanes (the ↓ arrow's view — opencode's
#    `session.child.first` ✓).
if grep -q "alpha" "$OUT/lane2-pane-tree.txt" &&
   grep -q "beta" "$OUT/lane2-pane-tree.txt"; then
  echo "PASS picker: the subagent picker lists both lanes"
  PASS=$((PASS+1))
else
  echo "FAIL picker: the subagent picker does not list both lanes"
fi

# 4) the focused lane paints ITS OWN content (beta's thinking block + its
#    own tool row) — the picker's Enter really moved the focus.
#    The reasoning BODY is hidden by default (the main's hide mode ✓ — the
#    parity task 3: the lane's thinking IS the main's thinking block ✓), so
#    the assert pins the SETTLED HEADER (the "∴ ± Thought" form ✓ with the
#    duration ✓) + the tool round ✓.
#    The DURATION is real ✓ (the child's first reasoning delta → its settle
#    ✓ — the legacy "dur = -1" header carried no timer ✓).
if grep -qE "Thought: [0-9]" "$OUT/lane2-pane-beta.txt" &&
   grep -q "beta-tool-ok" "$OUT/lane2-pane-beta.txt"; then
  echo "PASS nav beta: the focused lane paints its thinking block + tool round"
  PASS=$((PASS+1))
else
  echo "FAIL nav beta: the focused lane did not paint its own content"
fi

# 5) NO CROSS-TALK: while a child lane is focused, the OTHER child's
#    content is not visible (the lanes are separate buffers).
if ! grep -q "alpha" "$OUT/lane2-pane-beta.txt"; then
  echo "PASS no cross-talk: the focused lane shows only its own content"
  PASS=$((PASS+1))
else
  echo "FAIL no cross-talk: the other child's content leaked into the lane"
fi

# 6) ESC returns to the parent (opencode's `session.parent`).
if ! grep -q "beta-tool-ok" "$OUT/lane2-pane-back.txt" &&
   grep -q "launch two background children" "$OUT/lane2-pane-back.txt"; then
  echo "PASS esc: the focus returned to the parent transcript"
  PASS=$((PASS+1))
else
  echo "FAIL esc: the focus did not return to the parent"
fi

# 7) THE LANE TOOL-ROW PARITY PIN (2026-11-16, the parity plan's task 2):
#    the lane's tool rows are the MAIN's rows — the arg MARQUEE (not the
#    raw args JSON) and the PARSED result preview (not the raw result
#    envelope). The lane's bespoke renderer painted the raw arg truncated
#    at 60 bytes and the raw result's first line.
if ! grep -q '"bin":"sh"' "$OUT/lane2-pane-beta.txt" &&
   ! grep -q '"exit_code"' "$OUT/lane2-pane-beta.txt"; then
  echo "PASS lane tool parity: the lane's tool rows are the main's (marquee + parsed result)"
  PASS=$((PASS+1))
else
  echo "FAIL lane tool parity: the lane's tool rows still carry the raw args/result"
fi

# 8) THE SIBLING WALK: the RIGHT arrow moved from beta to alpha — the
#    alpha lane paints its own tool round and beta's is gone.
if grep -q "alpha-tool-ok" "$OUT/lane2-pane-alpha.txt" &&
   ! grep -q "beta-tool-ok" "$OUT/lane2-pane-alpha.txt"; then
  echo "PASS nav sibling: Right walked to the alpha lane's own content"
  PASS=$((PASS+1))
else
  echo "FAIL nav sibling: the sibling walk did not reach the alpha lane"
fi

echo "===== $PASS/$TOTAL asserts passed ====="
echo "===== PANE (tree) ====="
cat "$OUT/lane2-pane-tree.txt"
echo "===== PANE (alpha lane) ====="
cat "$OUT/lane2-pane-alpha.txt"
echo "===== PANE (beta lane) ====="
cat "$OUT/lane2-pane-beta.txt"
echo "LANE2 E2E DONE"
