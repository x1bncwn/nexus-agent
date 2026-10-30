#!/bin/sh
# Live-vs-replay comparison at 61 cols: record one MODE=tool turn live,
# capture the LIVE pane, quit, --resume, capture the REPLAY pane.
set -u
cd /home/x1bncwn/claude/nexus-agent
OUT=/tmp/opencode/replaytest
T="tmux -L replaytest"
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE=tool PORT=8078 python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/server.log" 2>&1 &
srv=$!
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done
$T kill-server 2>/dev/null
$T new-session -d -s cmp -x 61 -y 24 \
  "./build/nexus-agent --config scripts/loadtest/config.manual.json"
sleep 2
$T send-keys -t cmp hello Enter
# wait for idle dot
i=0; while [ "$i" -lt 30 ]; do
  sleep 1
  bot=$($T capture-pane -p -t cmp | tail -n 1)
  case "$bot" in *"●│"*) break ;; esac
  i=$((i+1))
done
$T capture-pane -p -t cmp > "$OUT/live61.txt"
$T send-keys -t cmp q
sleep 1
$T kill-server 2>/dev/null
# replay round
$T new-session -d -s cmp -x 61 -y 24 \
  "./build/nexus-agent --config scripts/loadtest/config.manual.json --resume"
sleep 4
$T capture-pane -p -t cmp > "$OUT/replay61.txt"
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
echo done
