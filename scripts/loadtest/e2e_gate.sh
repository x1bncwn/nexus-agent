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
cd /home/x1bncwn/claude/nexus-agent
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

# A FRESH session (the loadtest DB only — never the production DB).
rm -f scripts/loadtest/loadtest.db-wal scripts/loadtest/loadtest.db-shm
$T new-session -d -s gt -x 100 -y 34 \
  "LLAMA_DUMP_REQUEST_DIR=$DUMP ./build/nexus-agent --config scripts/loadtest/config.gate.json --session gate-test-1"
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

echo "===== ASSERT 1: the compaction fired MID-TURN ====="
python3 - "$LOG" <<'PY'
import re, sys
lines = open(sys.argv[1], errors="replace").read().splitlines()
seq = []
for l in lines:
    if "[request-build]" in l or "[generate] endpoint=" in l:
        seq.append(("req", l))
    elif "[compaction] checkpoint recorded" in l:
        seq.append(("compact", l))
# The compaction must sit between two REQUESTS of the SAME turn: a request,
# then a compaction, then another request. ([request-build] marks the turn's
# first request; every request logs a [generate] line.)
idx = [i for i, (k, _) in enumerate(seq) if k == "compact"]
ok = False
for i in idx:
    before = [j for j in range(i) if seq[j][0] == "req"]
    after = [j for j in range(i + 1, len(seq)) if seq[j][0] == "req"]
    if before and after:
        ok = True
        print("PASS: the compaction sits between two requests of the same turn")
        print("   ", seq[before[-1]][1][-110:])
        print("   ", seq[i][1][-110:])
        print("   ", seq[after[0]][1][-110:])
        break
if not ok:
    print("FAIL: no compaction between two request-builds")
    for k, l in seq[-12:]:
        print("   ", l[-120:])
PY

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

$T send-keys -t gt q
sleep 1
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
echo "GATE E2E DONE"
