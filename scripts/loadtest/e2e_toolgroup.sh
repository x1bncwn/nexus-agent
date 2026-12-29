#!/bin/sh
# Live probe for the TOOL GROUPING (plans/2026-12-28-tool-grouping-plan.md
# Task 2 + the 2026-12-28 one-click parity fix, the AGENTS.md live-test
# rule). MODE=toolgroup drives:
#   pass 0-2: one read_file EACH across THREE rounds (cross-round
#             adjacency must fold them: ONE "Explored: 3 reads" header
#             — born COLLAPSED, the summary line, opencode's low shape);
#   pass 3-4: edit_file to the SAME scratch path (the mutation group —
#             born EXPANDED: the "edit_file ×2 (/tmp/...)" header PLUS
#             both call rows PLUS both FULL diff bodies, no per-call
#             folds — the diffs are visible with zero clicks);
#   pass 5+:  the final prose ("grouping probe done.").
# The pane must show: the collapsed read header, the expanded mutation
# group with both diffs, + the final reply. (The exploration group's
# ONE-CLICK expansion needs a mouse event — tmux cannot inject one; that
# path is exercised by the operator's live session.) The harness creates
# the scratch file (alpha→beta→gamma); the probe file is removed at
# teardown.
#
# The harness flow MIRRORS verify_record.sh's proven mechanisms (the
# 2026-10-22 round-12 fixes): reap leftover servers before the bind;
# PYTHONUNBUFFERED + the SERVER BANNER poll; the PRIVATE tmux socket;
# BOOT-EVIDENCE via a stamp file (the live operator session's log is
# written continuously — `ls -t` newest-log always picks THAT one);
# turn-complete poll on the status bar's idle dot. PLUS the app-ready
# poll (the app takes ~5-8s to boot — DB migrations + 19 dlopens — and
# keys sent before the UI exists are LOST: the first toolgroup run's
# failure mode).
# MANUAL harness, NOT part of ctest. Port 8079 (8077/8078 stay free).
# Run: sh scripts/loadtest/e2e_toolgroup.sh
set -u
cd "$(dirname "$0")/../.."
PORT=8079
OUT=/tmp/opencode-toolgroup
mkdir -p "$OUT"
T="tmux -L nexus-toolgroup"
SESSION=nexus-e2e-toolgroup

# Reap leftover harness servers so OUR server owns the port (disposable
# loadtest scratch processes — the verify_record pattern).
pkill -f fake_sse_server.py 2>/dev/null
sleep 1

# The scratch file the edit passes mutate (alpha→beta→gamma).
printf 'alpha\n' > /tmp/nexus-toolgroup-probe.txt

PYTHONUNBUFFERED=1 LOG_REQ=1 MODE=toolgroup PORT=$PORT \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/server.log" 2>&1 &
srv=$!

# SERVER BANNER POLL (up to 15s; break early if the process died).
banner_ok=0
i=0
while [ "$i" -lt 15 ]; do
  if grep -q "loadtest server on" "$OUT/server.log" 2>/dev/null; then
    banner_ok=1
    break
  fi
  if ! kill -0 "$srv" 2>/dev/null; then
    break
  fi
  sleep 1
  i=$((i+1))
done
if [ "$banner_ok" -ne 1 ]; then
  echo "SERVER FAILED TO BIND (port $PORT) — aborting."
  cat "$OUT/server.log"
  kill "$srv" 2>/dev/null
  rm -f /tmp/nexus-toolgroup-probe.txt
  exit 1
fi

# Boot-evidence stamp: app logs created after this moment belong to the
# probe app's run (never the live operator session's).
STAMP="$OUT/boot-stamp"
touch "$STAMP"

$T kill-server 2>/dev/null
$T new-session -d -s "$SESSION" -x 100 -y 30 \
  "./build/nexus-agent --config scripts/loadtest/config.toolgroup.json"

# APP-READY POLL: the boot takes ~5-8s (DB migrations + 19 dlopens) —
# keys sent before the UI exists are LOST. Poll the pane for the ready
# banner (bounded 30s).
ready=0
i=0
while [ "$i" -lt 30 ]; do
  if $T capture-pane -p -t "$SESSION" 2>/dev/null | grep -q "nexus-agent ready"; then
    ready=1
    break
  fi
  sleep 1
  i=$((i+1))
done
if [ "$ready" -ne 1 ]; then
  echo "APP NEVER REACHED READY — aborting (pane dump:)"
  $T capture-pane -p -S -100 -t "$SESSION"
  $T kill-session -t "$SESSION" 2>/dev/null
  kill "$srv" 2>/dev/null
  rm -f /tmp/nexus-toolgroup-probe.txt
  exit 1
fi

$T send-keys -t "$SESSION" probe Enter

# TURN-COMPLETE POLL (the verify_record pattern): the status bar's idle
# dot means BusyChanged 0 landed. Bounded 60s (six passes).
i=0
while [ "$i" -lt 60 ]; do
  sleep 1
  bot=$($T capture-pane -p -t "$SESSION" | tail -n 1)
  case "$bot" in
    *"●│"*) break ;;
  esac
  i=$((i+1))
done
sleep 1
$T capture-pane -p -S -200 -t "$SESSION" > "$OUT/pane.txt"
$T kill-session -t "$SESSION" 2>/dev/null
kill "$srv" 2>/dev/null
wait "$srv" 2>/dev/null
rm -f /tmp/nexus-toolgroup-probe.txt

echo "===== SERVER LOG (one line per request = one pass) ====="
cat "$OUT/server.log"
echo "===== PANE (current + scrollback) ====="
cat "$OUT/pane.txt"
echo "===== APP LOG (stamp-newest per-run log, tail) ====="
log=$(find . -maxdepth 1 -name 'nexus-agent-*.log' -newer "$STAMP" 2>/dev/null | head -1)
if [ -n "$log" ]; then
  tail -n 80 "$log"
else
  echo "(no probe app log found)"
fi
echo "E2E-TOOLGROUP DONE"