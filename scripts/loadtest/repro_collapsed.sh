#!/bin/sh
# COLLAPSED-CALL REPRO: MODE=collapsed streams the bare flattened tool
# call ({"bin":...,"id":...,"type":"shell"}) as content in a NATIVE
# session. Expected AFTER the fix: nudged (never painted as the reply),
# pass-2 prose becomes the final reply.
set -u
cd /home/x1bncwn/claude/nexus-agent
OUT=/tmp/opencode/replaytest
T="tmux -L replaytest"
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE=collapsed PORT=8078 python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/repro-collapsed-server.log" 2>&1 &
srv=$!
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/repro-collapsed-server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done
$T kill-server 2>/dev/null
$T new-session -d -s cp -x 80 -y 24 \
  "./build/nexus-agent --config scripts/loadtest/config.native.json"
sleep 2
$T send-keys -t cp hello Enter
i=0; while [ "$i" -lt 40 ]; do
  sleep 1
  bot=$($T capture-pane -p -t cp | tail -n 1)
  case "$bot" in *"●│"*) break ;; esac
  i=$((i+1))
done
$T capture-pane -p -t cp > "$OUT/repro-collapsed-pane.txt"
$T send-keys -t cp q
sleep 1
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
LOG=$(ls -t nexus-agent-*.log | head -1)
echo "===== PANE ====="
cat "$OUT/repro-collapsed-pane.txt"
echo "===== ENGINE LOG ($LOG) ====="
grep -E "llm-branch|llm-nudge|llm-raw" "$LOG" | head -8
