#!/bin/sh
# E2E live battery for the native tool path (plan 2026-10-19 A.5 plus the
# 2026-10-17 crash repro). Drives TWO fake-server modes against the shipped
# binary under tmux, one prompt each:
#   nativetool - pass 0: native tool_calls round (shell executes);
#               pass 1: the poisoned-history shape - the manual envelope
#               written as PLAIN TEXT with a garbage tail (the leak). Must
#               be routed to the nudge and RECOVER, never accepted as the
#               final reply; pass 2: prose final.
#   nativemix  - content deltas + native tool_calls fragments in ONE stream
#               (the live jsoncpp objectValue crash shape), then prose final.
# Captures the pane (with history), the server request log (LOG_REQ=1 so
# pass counts are visible), and the newest per-run app log tail. Tears
# everything down; bounded ~50s. Manual harness, NOT part of ctest.
# Run: sh scripts/loadtest/e2e_native.sh
set -u
cd "$(dirname "$0")/../.."
PORT=8078

run_mode() {
  mode=$1
  session="nexus-e2e-$mode"
  LOG_REQ=1 MODE=$mode PORT=$PORT python3 scripts/loadtest/fake_sse_server.py \
    > /tmp/nexus-e2e-$mode-server.log 2>&1 &
  srv=$!
  sleep 1
  tmux kill-session -t "$session" 2>/dev/null
  tmux new-session -d -s "$session" -x 100 -y 30 \
    "./build/nexus-agent --config scripts/loadtest/config.native.json"
  sleep 2
  tmux send-keys -t "$session" hello Enter
  sleep 20
  tmux capture-pane -p -S -200 -t "$session" > /tmp/nexus-e2e-$mode-pane.txt
  tmux kill-session -t "$session" 2>/dev/null
  kill $srv 2>/dev/null
  wait $srv 2>/dev/null
  echo "===== MODE=$mode SERVER LOG (one line per request = one pass) ====="
  cat /tmp/nexus-e2e-$mode-server.log
  echo "===== MODE=$mode PANE (current + scrollback) ====="
  cat /tmp/nexus-e2e-$mode-pane.txt
  echo "===== MODE=$mode APP LOG (newest per-run, tail) ====="
  log=$(ls -t nexus-agent-*.log 2>/dev/null | head -1)
  if [ -n "$log" ]; then
    tail -n 120 "$log"
  else
    echo "(no app log found)"
  fi
}

# MODES="nativemix" re-runs a subset (default: both modes).
for m in ${MODES:-nativetool nativemix}; do
  run_mode "$m"
done
echo "E2E DONE"
