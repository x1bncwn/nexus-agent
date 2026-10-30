#!/bin/sh
# DIALECT REPRO: MODE=dialect streams the .content-dialect envelope in
# a NATIVE session. Verify via LOG_REQ: the outbound nudge must be the
# NATIVE one ("Do NOT write tool calls as text"), never the manual
# envelope teaching ("Your previous envelope parsed...").
set -u
cd /home/x1bncwn/claude/nexus-agent
OUT=/tmp/opencode/replaytest
T="tmux -L replaytest"
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 LOG_REQ=1 MODE=dialect PORT=8078 \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/repro-dialect-server.log" 2>&1 &
srv=$!
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/repro-dialect-server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done
$T kill-server 2>/dev/null
$T new-session -d -s dl -x 80 -y 24 \
  "./build/nexus-agent --config scripts/loadtest/config.native.json"
sleep 2
$T send-keys -t dl hello Enter
i=0; while [ "$i" -lt 40 ]; do
  sleep 1
  bot=$($T capture-pane -p -t dl | tail -n 1)
  case "$bot" in *"●│"*) break ;; esac
  i=$((i+1))
done
$T capture-pane -p -t dl > "$OUT/repro-dialect-pane.txt"
$T send-keys -t dl q
sleep 1
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
echo "===== PANE ====="
cat "$OUT/repro-dialect-pane.txt"
echo "===== NUDGE TEXT SHIPPED (server request log) ====="
grep -o "Do NOT write tool calls as text\|Your previous envelope parsed but every messages" "$OUT/repro-dialect-server.log" | sort | uniq -c
