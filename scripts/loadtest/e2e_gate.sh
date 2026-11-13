#!/bin/sh
# THE MID-TURN COMPACTION GATE (2026-11-11) — live e2e.
#
# MODE=toolgate: every main request answers with a native tool call whose
# argument is FAT (8 KB), so the context grows ~2K tokens per round and
# crosses the ceiling INSIDE one turn. The summarizer's request (no tools,
# not streamed) gets prose, so the checkpoint records a sane summary.
#
# The assertions:
#   1. a [compaction] checkpoint was recorded DURING the turn — the log's
#      compaction line sits BETWEEN two request-build lines of the same turn
#      (the old code only checked at the turn's first assembly);
#   2. the request AFTER the compaction ships the checkpoint + a SHORT tail
#      (the token-priced keep: the request body shrinks);
#   3. the compaction is VISIBLE (the operator sees the summary).
set -u
cd "$(dirname "$0")/../.."   # the repo root (no hardcoded path)
OUT=/tmp/opencode/gatetest
DUMP="$OUT/reqs"
rm -rf "$OUT"; mkdir -p "$DUMP"
T="tmux -L gatetest"
T=$T
pkill -f 'fake_sse_server\.py.*8079' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE=toolgate PORT=8079 \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/server.log" 2>&1 &
srv=$!
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done
$T kill-server 2>/dev/null

# A FRESH session per run (the log accumulates — the assertion reads only
# this run's session). The loadtest DB's rows are NOT deleted (its WAL
# belongs to the live file).
SESSION="gate-test-$(date +%s)"
$T new-session -d -s gt -x 100 -y 34 \
  "NEXUS_CPU_PROBE=1 LLAMA_DUMP_REQUEST_DIR=$DUMP ./build/nexus-agent --config scripts/loadtest/config.gate.json --session $SESSION"
sleep 5
$T send-keys -t gt "grow the context until it compacts" Enter

# Wait for the turn to finish (the busy marker clears) — the tool loop runs
# six rounds, each with a summarizer round-trip.
i=0; while [ "$i" -lt 120 ]; do
  sleep 1
  bot=$($T capture-pane -p -t gt | tail -n 1)
  case "$bot" in *"●│"*) break ;; esac
  i=$((i+1))
done
sleep 2
$T capture-pane -p -t gt -S -200 > "$OUT/pane.txt"

LOG=$(ls -t nexus-agent-*.log | head -1)
echo "===== the log: $LOG ====="
grep -n "request-build\|compaction\|checkpoint recorded" "$LOG" | tail -20

echo "===== the CPU probe totals (the gate's cost on the real path) ====="
grep -h "CPU_PROBE" "$LOG" | tail -5

echo "===== ASSERT 1: the compaction fired MID-TURN ====="
python3 - "$DUMP" <<'PYEOF2'
import glob, json, os, sys
dump = sys.argv[1]
# The MAIN requests carry the tools array; the summarizer's nested call
# does not. Counting the log's [generate] lines would count the
# summarizer too, so the assertion works from the dumped bodies: the
# checkpoint must appear in a MAIN request LATER than the first one of the
# same turn — a checkpoint in the first main request would mean the
# compaction fired at the turn's first request (the old placement).
bodies = []
for f in sorted(glob.glob(os.path.join(dump, "req-*.json")),
                key=lambda p: int(p.rsplit("-", 1)[1].split(".")[0])):
    try:
        b = json.load(open(f))
    except Exception:
        continue
    if not b.get("tools"):
        continue
    bodies.append((os.path.basename(f), b))
print("main requests:", [n for n, _ in bodies])
found = []
for i, (name, b) in enumerate(bodies):
    ck = [m for m in b.get("messages", [])
          if "<conversation-checkpoint>" in (m.get("content") or "")]
    if ck:
        found.append((i, name, len(ck)))
if found and found[0][0] >= 1:
    print("PASS: the checkpoint appeared in main request #%d (a later "
          "request of the same turn) - the gate fired MID-TURN"
          % found[0][0])
    print("   ", found[0][1], "checkpoints:", found[0][2])
else:
    print("FAIL: no checkpoint in a later main request (found: %s)" % found)
PYEOF2

echo "===== ASSERT 2: the request AFTER the compaction ships the checkpoint ====="
python3 - "$DUMP" <<'PY'
import glob, json, os, sys
files = sorted(glob.glob(os.path.join(sys.argv[1], "*")),
               key=os.path.getmtime)
if not files:
    print("FAIL: no requests captured")
    raise SystemExit
sizes = []
for f in files:
    try:
        body = json.load(open(f))
    except Exception:
        continue
    msgs = body.get("messages", [])
    ck = [m for m in msgs if "<conversation-checkpoint>" in (m.get("content") or "")]
    sizes.append((os.path.basename(f), len(msgs), len(ck)))
print("captured requests (name, messages, checkpoints):")
for s in sizes:
    print("   ", s)
last = sizes[-1]
print("PASS: the last request carries the checkpoint" if last[2] == 1
      else "FAIL: %d checkpoint messages in the last request" % last[2])
PY

echo "===== ASSERT 3: the compaction is VISIBLE to the operator ====="
python3 - "$OUT/pane.txt" <<'PY'
import sys
text = open(sys.argv[1], errors="replace").read()
flat = " ".join(text.split())
vis = "the context is now this summary" in flat
print("PASS: the summary row is visible" if vis
      else "FAIL: the compaction summary is not visible in the pane")
print("pane tail:", flat[-300:])
PY

echo "===== ASSERT 4: the checkpoint really COVERS the shadowed span ====="
# A second turn: its request must ship [the checkpoint][the rows after
# covers_id] — NOT the rows the summary already replaced. If the in-turn
# rows' durable ids were lost, covers_id would name a row short of the
# span and the covered rows would come back (the audit's finding 2.1).
$T send-keys -t gt "second turn" Enter
sleep 6
python3 - "$DUMP" <<'PYEOF2'
import glob, json, os, sys
dump = sys.argv[1]
bodies = []
for f in sorted(glob.glob(os.path.join(dump, "req-*.json")),
                key=lambda p: int(p.rsplit("-", 1)[1].split(".")[0])):
    try:
        b = json.load(open(f))
    except Exception:
        continue
    if not b.get("tools"):
        continue
    bodies.append((os.path.basename(f), b))
if not bodies:
    print("FAIL: no main requests captured")
    raise SystemExit
name, b = bodies[-1]
msgs = b.get("messages", [])
ck = [m for m in msgs if "<conversation-checkpoint>" in (m.get("content") or "")]
old_rows = [m for m in msgs
            if "gate 0 " in str(m.get("content") or "")]
print("the last main request:", name, "messages:", len(msgs),
      "checkpoints:", len(ck))
print("PASS: one checkpoint, no shadowed row came back" if len(ck) == 1 and not old_rows
      else "FAIL: checkpoints=%d shadowed-rows-returned=%d" % (len(ck), len(old_rows)))
PYEOF2

echo "===== ASSERT 5: the typed log holds the turn's events ====="
python3 - "$SESSION" <<'PYEOF2'
import sqlite3, sys
session = sys.argv[1]
db = sqlite3.connect('file:scripts/loadtest/loadtest.db?mode=ro', uri=True)
rows = db.execute(
    "SELECT seq, type FROM session_events WHERE session_id = ? ORDER BY seq",
    (session,)).fetchall()
types = [t for _, t in rows]
print("the log holds %d events" % len(rows))
print("   ", types[:14], "..." if len(types) > 14 else "")
want = ["turn/start", "system/message", "user/message", "step/start",
        "request/header", "request/context", "assistant/message",
        "tool/call", "tool/result", "turn/end"]
missing = [w for w in want if w not in types]
seqs = [s for s, _ in rows]
print("PASS: the log holds the turn's events" if not missing
      else "FAIL: missing %s" % missing)
print("PASS: the seqs are contiguous from 0"
      if seqs == list(range(len(seqs))) else "FAIL: the seqs are %s" % seqs[:8])
PYEOF2

echo "===== ASSERT 6: the compaction's BRACKET + the replacement ====="
# Phase 3: the compaction commits a bracket into the typed log —
# compaction/start -> compaction/summary -> the user/message REPLACEMENT
# (the replace-form surfaceOp) -> compaction/end. The shadowed rows stay
# in the log forever (the fold only decides what the model sees).
python3 - "$SESSION" <<'PYEOF2'
import json, sqlite3, sys
session = sys.argv[1]
db = sqlite3.connect('file:scripts/loadtest/loadtest.db?mode=ro', uri=True)
rows = db.execute(
    "SELECT seq, type, data FROM session_events WHERE session_id = ? ORDER BY seq",
    (session,)).fetchall()
types = [t for _, t, _ in rows]
bracket = ["compaction/start", "compaction/summary", "compaction/end"]
missing = [b for b in bracket if b not in types]
# The replacement: the user/message right after the compaction/summary
# that carries the replace-form surfaceOp.
repl = None
summary = None
for i, (_, t, d) in enumerate(rows):
    if t == "compaction/summary":
        summary = json.loads(d)
    if summary is not None and t == "user/message":
        payload = json.loads(d)
        op = payload.get("surfaceOp")
        if isinstance(op, dict) and op.get("op") == "replace":
            repl = (i, payload)
            break
ok = True
if missing:
    print("FAIL: the bracket is incomplete (missing %s)" % missing)
    ok = False
if repl is None:
    print("FAIL: no replace-form replacement event after the summary")
    ok = False
else:
    idx, payload = repl
    op = payload["surfaceOp"]
    cited = payload.get("sourceEventSeqs") or []
    print("the replacement at seq %d: op=%s range=%s..%s cited=%d"
          % (rows[idx][0], op.get("op"), op.get("startSeq"), op.get("endSeq"),
             len(cited)))
    if op.get("startSeq") is None or op.get("endSeq") is None:
        print("FAIL: the replacement has no range")
        ok = False
    if op.get("endSeq", 0) < op.get("startSeq", 0):
        print("FAIL: the replacement's range is inverted")
        ok = False
    if not cited:
        print("FAIL: the replacement cites no source events")
        ok = False
    if summary and summary.get("shadowedRange"):
        r = summary["shadowedRange"]
        if r.get("start") != op.get("startSeq") or r.get("end") != op.get("endSeq"):
            print("FAIL: the summary's shadowed range %s does not match the "
                  "replacement's %s" % (r, op))
            ok = False
    if types.index("compaction/end") < idx:
        print("FAIL: the replacement sits after the bracket's end")
        ok = False
if ok:
    print("PASS: the log holds the compaction's bracket and the replacement")
PYEOF2

echo "===== ASSERT 7: the legacy table stopped being written ====="
# Phase 3, Task 4: conversation_history is no longer written by the engine
# (the log is the record). The turn's rows must NOT be there — while the
# log holds the whole turn.
python3 - "$SESSION" <<'PYEOF2'
import sqlite3, sys
session = sys.argv[1]
db = sqlite3.connect('file:scripts/loadtest/loadtest.db?mode=ro', uri=True)
legacy = db.execute(
    "SELECT COUNT(*) FROM conversation_history WHERE session_id = ?",
    (session,)).fetchone()[0]
events = db.execute(
    "SELECT COUNT(*) FROM session_events WHERE session_id = ?",
    (session,)).fetchone()[0]
print("the legacy table holds %d row(s); the log holds %d event(s)"
      % (legacy, events))
if legacy == 0 and events > 0:
    print("PASS: the legacy table did not grow; the log holds the turn")
elif legacy > 0:
    print("FAIL: the legacy table still holds %d row(s) for the session" % legacy)
else:
    print("FAIL: the log holds no events")
PYEOF2

$T send-keys -t gt q
sleep 1
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
echo "GATE E2E DONE"
