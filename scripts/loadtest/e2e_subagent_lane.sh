#!/bin/sh
# Subagent lane + navigation live battery (the 2026-10-26 plan, Tasks 3-4;
# manual harness, NOT ctest).
#
# MODE=subbg (manual envelope transport — config.manual.json: port 8078,
# db scripts/loadtest/loadtest.db): the parent's first request calls the
# subagent tool with background:true — the call returns immediately, the
# child keeps working, and the child settles later as a notice.
#
# The asserts:
#   PASS lane rows       — the CHILD session's transcript_events carry the
#                           child's reasoning + tool rounds (the child's
#                           own session id, replayable via --session <child>)
#   PASS affordance row  — the main transcript shows "↳ bg lane — running"
#                           (the background child's affordance row)
#   PASS nav             — Down opens the picker + Enter focuses the
#                           child's lane: its thinking header + tool row
#   PASS esc             — Esc returns to the parent (the main transcript's
#                           own rows are back)
#
# PRIVATE TMUX SOCKET + banner poll (same fixes as e2e_resume.sh).
set -u
cd "$(dirname "$0")/../.."
PORT=8078
OUT=/tmp/opencode
mkdir -p "$OUT"
T="tmux -L nexus-lane"

# Reap stale harness servers; wait for the port to drain.
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1

echo "===== ROUND A: background child + lane navigation ====="
PYTHONUNBUFFERED=1 LOG_REQ=1 MODE=subbg PORT=$PORT \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/lane-server.log" 2>&1 &
srv=$!
banner_ok=0; i=0
while [ "$i" -lt 15 ]; do
  if grep -q "loadtest server on" "$OUT/lane-server.log" 2>/dev/null; then
    banner_ok=1; break
  fi
  kill -0 "$srv" 2>/dev/null || break
  sleep 1; i=$((i+1))
done
if [ "$banner_ok" -ne 1 ]; then
  echo "FAIL: server did not bind (port $PORT) — aborting."
  cat "$OUT/lane-server.log"
  kill "$srv" 2>/dev/null
  exit 1
fi

$T kill-server 2>/dev/null
$T new-session -d -s nexus-lane -x 110 -y 34 \
  "./build/nexus-agent --config scripts/loadtest/config.manual.json"
# READINESS POLL: the startup costs ~14s (the model-catalog refresh + the
# tool dlopen wave) — a fixed sleep captured a BLANK pane and sent the
# prompt into a TUI that had not started reading yet.
ready=0; i=0
while [ "$i" -lt 90 ]; do
  if $T capture-pane -p -t nexus-lane 2>/dev/null | grep -q "nexus-agent ready"; then
    ready=1; break
  fi
  sleep 1; i=$((i+1))
done
if [ "$ready" -ne 1 ]; then
  echo "FAIL: the app never painted (not ready after 90s) — aborting."
  $T capture-pane -p -S -90 -t nexus-lane > "$OUT/lane-pane-main.txt"
  cat "$OUT/lane-pane-main.txt"
  $T kill-server 2>/dev/null
  kill "$srv" 2>/dev/null
  exit 1
fi
# No child yet: the bar must NOT advertise the lane binding (operator ruling
# 2026-12-01: the bar teaches "\u2193 N subagents" only while a child RUNS).
$T capture-pane -p -t nexus-lane > "$OUT/lane-pane-idle.txt"

# Snapshot the child sessions BEFORE the run: the loadtest DB accumulates
# every prior run's children, so the "lane rows" assert must look at the
# session THIS run created (a historical row would pass vacuously).
python3 - <<'PY' > "$OUT/lane-before-sessions.txt"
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

$T send-keys -t nexus-lane "launch a background child" Enter

# Let the parent launch the child, the child stream + settle, and the
# settle notice reach the parent. Poll for the lane AFFORDANCE ROW (the
# parent's "↳ bg lane — running") — the plain text "bg lane" also appears
# in the parent's own tool result, so it is not a lane signal.
lane=0; i=0
while [ "$i" -lt 60 ]; do
  if $T capture-pane -p -t nexus-lane 2>/dev/null | grep -q "bg lane — running"; then
    lane=1; break
  fi
  sleep 1; i=$((i+1))
done
sleep 4
$T capture-pane -p -t nexus-lane > "$OUT/lane-pane-main.txt"

# THE CURRENT KEY PATH (the 2026-11-22 opencode bundle): the PLAIN Down
# arrow opens the SUBAGENT PICKER ✓ — but only through the D6 refusal
# fallback ✓: the input's caret takes the key first ✓, then the prompt
# history ✓, and only a REFUSAL opens the picker ✓ (an EMPTY input with
# an EMPTY history slot refuses ✓). The ALT arrow family is GONE ✓ (the
# old M-Right here drove a dead key ✓ — the 2026-12-01 finding ✓).
$T send-keys -t nexus-lane Down
sleep 2
$T capture-pane -p -t nexus-lane > "$OUT/lane-pane-picker.txt"
$T send-keys -t nexus-lane Enter
sleep 3
$T capture-pane -p -t nexus-lane > "$OUT/lane-pane-child.txt"

# Esc: back to the parent (the main transcript's rows are back).
$T send-keys -t nexus-lane Escape
sleep 2
$T capture-pane -p -t nexus-lane > "$OUT/lane-pane-back.txt"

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
TOTAL=7

# 1) THIS RUN's child session rows exist (its tool rounds recorded under
#    the CHILD session id — the child's OWN tool round, which the
#    per-requester fake script gives to the child). Only sessions created
#    after the before-snapshot count — the DB keeps every prior run's rows.
child_rows=$(python3 - <<'PY'
import sqlite3
before = set(l.strip() for l in
             open("/tmp/opencode/lane-before-sessions.txt") if l.strip())
db = sqlite3.connect("scripts/loadtest/loadtest.db")
try:
    rows = db.execute(
        "SELECT session_id, kind FROM transcript_events "
        "WHERE session_id LIKE '%-sub-%' ORDER BY seq").fetchall()
except sqlite3.OperationalError:
    rows = []
new_tools = set(sid for sid, kind in rows
                if kind in ("tool_start", "tool_end") and sid not in before)
print("yes" if new_tools else "no")
PY
)
if [ "$child_rows" = "yes" ]; then
  echo "PASS lane rows: the child's tool rounds recorded under a NEW child session"
  PASS=$((PASS+1))
else
  echo "FAIL lane rows: no child-session tool_start/tool_end rows"
fi

# 1b) THE DUPLICATION PIN (2026-11-14): the child's INNER tool rounds
#     (shell/read_file/...) live in the CHILD's transcript ONLY ✓ — the
#     parent's transcript carries the parent's OWN `subagent` call ✓ and
#     nothing else from the child ✓ (the operator's report: "subagent
#     output still displaying in main display" ✓).
dup_state=$(python3 - <<'PY'
import json, os, re, sqlite3
# THIS RUN's parent session ✓ (the loadtest db accumulates every run's rows
# ✓ — the assert must look at the session this run booted with ✓).
log = max((os.path.join(".", f) for f in os.listdir(".")
           if re.match(r"nexus-agent-\d+\.log$", f)),
          key=os.path.getmtime)
parent = ""
for line in open(log, errors="replace"):
    m = re.search(r"\[usage-seed\] session=(\S+)", line)
    if m:
        parent = m.group(1)
        break
if not parent:
    # The usage seed only fires for a session with a stored snapshot ✓ —
    # the request build names the session ✓ (the fresh-session case ✓).
    for line in open(log, errors="replace"):
        m = re.search(r"\[request-build\] req=\d+ session=(\S+)", line)
        if m:
            parent = m.group(1)
            break
if not parent:
    print("nosession")
else:
    db = sqlite3.connect("scripts/loadtest/loadtest.db")
    try:
        rows = db.execute(
            "SELECT payload FROM transcript_events "
            "WHERE session_id = ? AND kind = 'tool_start'", (parent,)).fetchall()
    except sqlite3.OperationalError:
        rows = []
    dupes = []
    for (payload,) in rows:
        try:
            name = json.loads(payload).get("name", "")
        except Exception:
            name = ""
        # The parent's OWN subagent call is legitimate ✓; the child's
        # inner tools (shell/read_file/...) are the duplication ✗.
        if name and name != "subagent":
            dupes.append(name)
    print("clean" if not dupes else "dupes:%s" % ",".join(dupes[:5]))
PY
)
case "$dup_state" in
  clean)
    echo "PASS no duplication: the child's tool rows live under the child session only"
    PASS=$((PASS+1))
    ;;
  *)
    echo "FAIL no duplication: the parent's transcript carries the child's tool rows ($dup_state)"
    ;;
esac

# 2) the main transcript's background affordance row. The row flips to
#    "— done" when the child settles, so the stable part is the row itself
#    ("↳ bg lane —"), not the running/done word.
if grep -q "↳ bg lane —" "$OUT/lane-pane-main.txt"; then
  echo "PASS affordance row: the background child has a main-transcript row"
  PASS=$((PASS+1))
else
  echo "FAIL affordance row: no '↳ bg lane —' row in the main pane"
fi

# 3) the navigation: the child's lane paints its own thinking block AND its
#    own tool round (the tool row exists only if the CHILD ran the tool).
#    The reasoning BODY is hidden by default (the main's hide mode), so the
#    assert pins the SETTLED HEADER (the "Thought: <duration>" form) — the
#    same rule the two-child battery uses.
if grep -qE "Thought: [0-9]" "$OUT/lane-pane-child.txt" &&
   grep -q "subbg-tool-ok" "$OUT/lane-pane-child.txt"; then
  echo "PASS nav: the child's lane paints its thinking header + tool round"
  PASS=$((PASS+1))
else
  echo "FAIL nav: the child's lane did not paint its thinking header + tool round"
fi

# 4) the focus is on the child (the persistent '· viewing …' marker) and
#    Esc returns to the parent: the child's lane content is gone and the
#    parent's own rows are back.
if grep -q "viewing" "$OUT/lane-pane-child.txt" &&
   ! grep -q "viewing" "$OUT/lane-pane-back.txt" &&
   ! grep -q "subbg-tool-ok" "$OUT/lane-pane-back.txt" &&
   grep -q "launch a background child" "$OUT/lane-pane-back.txt"; then
  echo "PASS esc: Esc returned to the parent transcript"
  PASS=$((PASS+1))
else
  echo "FAIL esc: the focus did not return to the parent"
fi

# 5) idle bar: no subagent segment before any child exists (the bar
#    teaches ONE binding: "ctrl+p commands")
if ! grep -q "subagents" "$OUT/lane-pane-idle.txt"; then
  echo "PASS idle hint: no subagent segment before any child exists"
  PASS=$((PASS+1))
else
  echo "FAIL idle hint: the bar advertises the subagents segment with no child"
fi

# 6) with a child lane alive: the PICKER lists it (the durable navigation
#    affordance). The bar's "↓ N subagents" segment paints ONLY while a
#    child is still RUNNING — by this capture the child has settled, so it
#    is correctly absent and is not asserted here (the transient window is
#    too short for a settle-time pane grab).
if grep -q "subagents" "$OUT/lane-pane-picker.txt" &&
   grep -q "bg lane" "$OUT/lane-pane-picker.txt"; then
  echo "PASS lane hint: the picker lists the child lane"
  PASS=$((PASS+1))
else
  echo "FAIL lane hint: the picker does not list the child lane"
fi

echo "===== $PASS/$TOTAL asserts passed ====="
echo "===== PANE (child lane) ====="
cat "$OUT/lane-pane-child.txt"
echo "LANE E2E DONE"
