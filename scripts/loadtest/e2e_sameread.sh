#!/bin/sh
# Live probe: the operator's grouping case (2026-12-30) — FOUR read_file
# calls to the SAME file in ONE round (the parallel batch). Captures the
# LIVE pane (the default render) AND the RESUMED pane (the replay
# re-derives the groups). The contract: BOTH panes show the collapsed
# exploration label ("Explored: 4 reads") as ONE line — the call lines
# are children (hidden while collapsed). (Expanding needs a mouse event —
# tmux cannot inject one.) The harness creates the scratch file (40
# lines); the probe file is removed at teardown.
#
# Mirrors e2e_toolgroup.sh's proven mechanisms (the private tmux socket,
# the banner poll, the boot-evidence stamp, the app-ready poll, the
# turn-complete poll). MANUAL harness, NOT part of ctest. Port 8079
# (the config's apiUrl — the server MUST bind there).
# Run: sh scripts/loadtest/e2e_sameread.sh
set -u
cd "$(dirname "$0")/../.."
PORT=8079
OUT=/tmp/opencode-sameread
mkdir -p "$OUT"
T="tmux -L nexus-sameread"
SESSION=nexus-e2e-sameread

pkill -f fake_sse_server.py 2>/dev/null
sleep 1

python3 -c "open('/tmp/nexus-sameread-probe.txt','w').write(''.join('line %d\n' % i for i in range(1, 41)))"

PYTHONUNBUFFERED=1 MODE=sameread PORT=$PORT \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/server.log" 2>&1 &
srv=$!

banner_ok=0
i=0
while [ "$i" -lt 15 ]; do
  if grep -q "loadtest server on" "$OUT/server.log" 2>/dev/null; then
    banner_ok=1
    break
  fi
  if ! kill -0 "$srv" 2>/dev/null; then break; fi
  sleep 1
  i=$((i+1))
done
if [ "$banner_ok" -ne 1 ]; then
  echo "SERVER FAILED TO BIND (port $PORT) — aborting."
  cat "$OUT/server.log"
  kill "$srv" 2>/dev/null
  rm -f /tmp/nexus-sameread-probe.txt
  exit 1
fi

STAMP="$OUT/boot-stamp"
touch "$STAMP"
# The log oracle: the logs that EXIST before the first boot (the live
# operator session's included — written continuously, so an mtime filter
# never excludes them). The probe's logs are the NEW files.
ls nexus-agent-*.log 2>/dev/null | sort > "$OUT/logs-before"

boot_and_drive() {
  # $1 = the app's extra args ("" for the live boot, "--resume" for the
  # replay boot). $2 = the pane output file.
  $T new-session -d -s "$SESSION" -x 100 -y 30 \
    "./build/nexus-agent --config scripts/loadtest/config.toolgroup.json $1"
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
    echo "APP NEVER REACHED READY ($1) — aborting (pane dump:)"
    $T capture-pane -p -S -100 -t "$SESSION"
    return 1
  fi
  if [ -z "$1" ]; then
    $T send-keys -t "$SESSION" probe Enter
    i=0
    while [ "$i" -lt 60 ]; do
      sleep 1
      bot=$($T capture-pane -p -t "$SESSION" | tail -n 1)
      case "$bot" in
        *"●│"*) break ;;
      esac
      i=$((i+1))
    done
  fi
  sleep 2
  $T capture-pane -p -S -200 -t "$SESSION" > "$2"
  $T kill-session -t "$SESSION" 2>/dev/null
  return 0
}

$T kill-server 2>/dev/null
boot_and_drive "" "$OUT/pane-live.txt" || {
  kill "$srv" 2>/dev/null
  rm -f /tmp/nexus-sameread-probe.txt
  exit 1
}
boot_and_drive "--resume" "$OUT/pane-resume.txt"
kill "$srv" 2>/dev/null
wait "$srv" 2>/dev/null
rm -f /tmp/nexus-sameread-probe.txt

echo "===== PANE (live) ====="
cat "$OUT/pane-live.txt"
echo "===== PANE (resume) ====="
cat "$OUT/pane-resume.txt"
echo "===== APP LOGS (the NEW files since the first boot) ====="
ls nexus-agent-*.log 2>/dev/null | sort > "$OUT/logs-after"
comm -13 "$OUT/logs-before" "$OUT/logs-after" > "$OUT/logs-new"
if [ -s "$OUT/logs-new" ]; then
  while read -r lg; do
    echo "--- $lg (tail) ---"
    tail -n 40 "$lg"
  done < "$OUT/logs-new"
else
  echo "(no new app logs)"
fi
echo "E2E-SAMEREAD DONE"