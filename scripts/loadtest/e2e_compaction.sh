#!/bin/sh
# COMPACTION E2E (the memory-system fixes plan, Task 7): the durable
# checkpoint applied at request-build, persisting across restart, plus
# the forced /compact feedback. MODE=compact replies prose on every
# request (including the summarizer) against config.compact.json's tiny
# window; LLAMA_DUMP_REQUEST_DIR captures every outgoing body.
set -u
cd /home/x1bncwn/claude/nexus-agent
OUT=/tmp/opencode/replaytest
DUMP="$OUT/compact-reqs"
rm -rf "$DUMP"; mkdir -p "$DUMP"
T="tmux -L replaytest"
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE=compact PORT=8078 \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/compact-server.log" 2>&1 &
srv=$!
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/compact-server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done
$T kill-server 2>/dev/null

wait_idle() {
  i=0; while [ "$i" -lt 40 ]; do
    sleep 1
    bot=$($T capture-pane -p -t cp | tail -n 1)
    case "$bot" in *"●│"*) return 0 ;; esac
    i=$((i+1))
  done
  return 1
}

$T new-session -d -s cp -x 80 -y 30 \
  "LLAMA_DUMP_REQUEST_DIR=$DUMP ./build/nexus-agent --config scripts/loadtest/config.compact.json"
sleep 5
n=1; while [ "$n" -le 28 ]; do
  $T send-keys -t cp "turn $n" Enter
  wait_idle || break
  n=$((n+1))
done
$T capture-pane -p -t cp -S -120 > "$OUT/compact-pane-1.txt"

echo "===== ASSERT 1: a request shipped [checkpoint + tail] ====="
LAST=$(ls "$DUMP" | sort -t- -k2 -n | tail -1)
CKPT=$(grep -c "conversation-checkpoint" "$DUMP/$LAST" 2>/dev/null || echo 0)
echo "last request: $LAST, checkpoint occurrences: $CKPT"
python3 - "$DUMP/$LAST" <<'PY'
import json, sys
body = json.load(open(sys.argv[1]))
msgs = body.get("messages", [])
ck = [m for m in msgs if "<conversation-checkpoint>" in (m.get("content") or "")]
print("PASS: exactly ONE checkpoint message" if len(ck) == 1
      else "FAIL: %d checkpoint messages" % len(ck))
first_turn_absent = not any("Compaction harness reply 1:" in
                            (m.get("content") or "") for m in msgs
                            if "<conversation-checkpoint>" not in (m.get("content") or ""))
print("PASS: covered row (reply 1) excluded from the tail"
      if first_turn_absent else "FAIL: covered row still shipped")
PY

echo "===== ASSERT 2: the checkpoint PERSISTS across restart (--resume) ====="
$T send-keys -t cp q
sleep 1
$T kill-server 2>/dev/null
rm -rf "$DUMP"; mkdir -p "$DUMP"
$T new-session -d -s cp -x 80 -y 30 \
  "LLAMA_DUMP_REQUEST_DIR=$DUMP ./build/nexus-agent --config scripts/loadtest/config.compact.json --resume"
sleep 5
$T send-keys -t cp "after restart" Enter
wait_idle || true
LAST=$(ls "$DUMP" | sort -t- -k2 -n | tail -1)
python3 - "$DUMP/$LAST" <<'PY'
import json, sys
body = json.load(open(sys.argv[1]))
msgs = body.get("messages", [])
ck = [m for m in msgs if "<conversation-checkpoint>" in (m.get("content") or "")]
print("PASS: the checkpoint survived the restart" if len(ck) == 1
      else "FAIL: %d checkpoint messages after resume" % len(ck))
PY

echo "===== ASSERT 3: forced /compact feedback ====="
$T send-keys -t cp "/compact" Enter
sleep 2
i=0; while [ "$i" -lt 30 ]; do
  sleep 1
  $T capture-pane -p -t cp > "$OUT/compact-pane-2.txt"
  grep -q "tokens shadowed" "$OUT/compact-pane-2.txt" && break
  i=$((i+1))
done
grep -n "compact\|shadowed" "$OUT/compact-pane-2.txt" | head -5
echo "===== ASSERT 4: the summary is VISIBLE + the gauge dropped ====="
python3 - <<'PY'
lines = [l for l in open("/tmp/opencode/replaytest/compact-pane-2.txt")]
joined = " ".join("".join(lines).split())
vis = "the context is now this summary" in joined
body = any("Compaction harness summary" in l for l in lines)
print("PASS: the summary row is visible" if vis and body
      else "FAIL: vis=%s body=%s" % (vis, body))
import re
g = [l for l in lines if "/1M" in l or "│" in l and "%" in l]
print("status row:", g[-1].strip()[:60] if g else "(none)")
PY
$T send-keys -t cp q
sleep 1
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
echo "COMPACTION E2E DONE"
