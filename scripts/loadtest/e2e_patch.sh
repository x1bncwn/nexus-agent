#!/bin/sh
# Live probe for the PATCH TOOL (plans/2026-12-28-patch-tool-plan.md
# Task 3, the AGENTS.md live-test rule). MODE=patchcall drives:
#   pass 0: ONE patch call batching THREE edits across TWO files
#           (the same file twice + a second file — the batch is the
#           point); the pane must show the single patch call row
#           (marquee: first path + "(+2)"), the PER-FILE "Edited <path>
#           (…)" summary lines (the 2026-12-29 ruling: the EDIT wording
#           — NEVER a batch "Patched" count ✓), and the per-file diff
#           bodies through the diff coloring;
#   pass 1+: the final prose ("patch probe done.").
# The harness creates BOTH scratch files; after the run it cats them
# (the writes must have landed: beta/LINE TWO + y). The probe files
# are removed at teardown.
#
# The harness flow MIRRORS e2e_toolgroup.sh's proven mechanisms: reap
# leftover servers before the bind; PYTHONUNBUFFERED + the SERVER BANNER
# poll; the PRIVATE tmux socket; BOOT-EVIDENCE via a stamp file;
# turn-complete poll on the status bar's idle dot; PLUS the app-ready
# poll (the app takes ~5-8s to boot — DB migrations + 20 dlopens — and
# keys sent before the UI exists are LOST).
# MANUAL harness, NOT part of ctest. Port 8080 (8077-8079 stay free).
# Run: sh scripts/loadtest/e2e_patch.sh
set -u
cd "$(dirname "$0")/../.."
PORT=8080
OUT=/tmp/opencode-patch
mkdir -p "$OUT"
T="tmux -L nexus-patch"
SESSION=nexus-e2e-patch

# Reap leftover harness servers so OUR server owns the port (disposable
# loadtest scratch processes — the verify_record pattern).
pkill -f fake_sse_server.py 2>/dev/null
sleep 1

# The scratch files the patch edits mutate.
printf 'alpha\nline two\nline three\n' > /tmp/nexus-patch-probe.txt
printf 'x remains\n' > /tmp/nexus-patch-probe2.txt

PYTHONUNBUFFERED=1 LOG_REQ=1 MODE=patchcall PORT=$PORT \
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
  rm -f /tmp/nexus-patch-probe.txt /tmp/nexus-patch-probe2.txt
  exit 1
fi

# Boot-evidence stamp: app logs created after this moment belong to the
# probe app's run (never the live operator session's).
STAMP="$OUT/boot-stamp"
touch "$STAMP"

$T kill-server 2>/dev/null
$T new-session -d -s "$SESSION" -x 100 -y 30 \
  "./build/nexus-agent --config scripts/loadtest/config.patch.json"

# APP-READY POLL: the boot takes ~5-8s — keys sent before the UI exists
# are LOST. Poll the pane for the ready banner (bounded 30s).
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
  rm -f /tmp/nexus-patch-probe.txt /tmp/nexus-patch-probe2.txt
  exit 1
fi

$T send-keys -t "$SESSION" probe Enter

# TURN-COMPLETE POLL (the verify_record pattern): the status bar's idle
# dot means BusyChanged 0 landed. Bounded 60s (two passes).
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

echo "===== SERVER LOG (one line per request = one pass) ====="
cat "$OUT/server.log"
echo "===== PANE (current + scrollback) ====="
cat "$OUT/pane.txt"
echo "===== SCRATCH FILES AFTER THE RUN (writes must have landed) ====="
echo "--- /tmp/nexus-patch-probe.txt (expect beta / LINE TWO / line three) ---"
cat /tmp/nexus-patch-probe.txt
echo "--- /tmp/nexus-patch-probe2.txt (expect y remains) ---"
cat /tmp/nexus-patch-probe2.txt
rm -f /tmp/nexus-patch-probe.txt /tmp/nexus-patch-probe2.txt
echo "===== APP LOG (stamp-newest per-run log, tail) ====="
log=$(find . -maxdepth 1 -name 'nexus-agent-*.log' -newer "$STAMP" 2>/dev/null | head -1)
if [ -n "$log" ]; then
  tail -n 80 "$log"
else
  echo "(no probe app log found)"
fi
echo "E2E-PATCH DONE"