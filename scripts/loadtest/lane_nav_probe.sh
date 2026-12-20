#!/bin/sh
# LANE NAVIGATION PROBE (the 2026-12-01 live observation).
#
# WHY THIS FILE EXISTS: scripts/loadtest/e2e_subagent_lane2.sh drives the
# lane navigation with the OLD key path (Alt+Right to open the picker, per
# the 2026-11-20 ruling). The CURRENT key path (the 2026-11-22 opencode
# bundle) is:
#
#   - the ALT arrow family is GONE (src/tui/lane_keys.h) ✓;
#   - the PLAIN Down arrow opens the subagent picker ✓ — but ONLY through
#     the D6 fallback: the input's caret takes the key first ✓, then the
#     prompt history ✓, and only a REFUSAL opens the picker ✓ (an EMPTY
#     input with an EMPTY history refuses ✓ — so Down on an empty line
#     opens the picker ✓ — the status bar teaches it: "↓ N subagents" ✓);
#   - the picker's ↑/↓ move its selection ✓ (the app's registration routes
#     them ✓ — one press, one move ✓);
#   - Enter focuses the selected lane ✓;
#   - ←/→ walk the sibling lanes while a lane is focused ✓;
#   - Esc returns to the parent ✓.
#
# This probe drives exactly that path and captures EVERY intermediate pane
# so the navigation can be OBSERVED (not inferred from asserts).
#
# It asserts NOTHING (the battery script does that) — it PRINTS the panes
# and the key markers, so a human can read the navigation state.
set -u
cd "$(dirname "$0")/../.."
PORT=8078
OUT=/tmp/opencode
mkdir -p "$OUT"
T="tmux -L nexus-probe"

# Reap stale harness servers; wait for the port to drain. NEVER pkill by a
# pattern that appears in THIS script's own command line (the self-kill
# trap: the wrapper's cmdline matches the pattern).
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1

echo "===== LANE NAV PROBE: two parallel background children ====="
PYTHONUNBUFFERED=1 LOG_REQ=1 MODE=subbg2 PORT=$PORT \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/probe-server.log" 2>&1 &
srv=$!
banner_ok=0; i=0
while [ "$i" -lt 15 ]; do
  if grep -q "loadtest server on" "$OUT/probe-server.log" 2>/dev/null; then
    banner_ok=1; break
  fi
  kill -0 "$srv" 2>/dev/null || break
  sleep 1; i=$((i+1))
done
if [ "$banner_ok" -ne 1 ]; then
  echo "FAIL: server did not bind (port $PORT) — aborting."
  cat "$OUT/probe-server.log"
  kill "$srv" 2>/dev/null
  exit 1
fi

$T kill-server 2>/dev/null
$T new-session -d -s nexus-probe -x 110 -y 34 \
  "./build/nexus-agent --config scripts/loadtest/config.manual.json"
# READINESS POLL (the startup costs ~14s: the model-catalog refresh + the
# tool dlopen wave).
ready=0; i=0
while [ "$i" -lt 90 ]; do
  if $T capture-pane -p -t nexus-probe 2>/dev/null | grep -q "nexus-agent ready"; then
    ready=1; break
  fi
  sleep 1; i=$((i+1))
done
if [ "$ready" -ne 1 ]; then
  echo "FAIL: the app never painted (not ready after 90s) — aborting."
  $T capture-pane -p -S -90 -t nexus-probe > "$OUT/probe-pane-boot.txt"
  cat "$OUT/probe-pane-boot.txt"
  $T kill-server 2>/dev/null
  kill "$srv" 2>/dev/null
  exit 1
fi

$T send-keys -t nexus-probe "launch two background children" Enter

# Poll for the BOTH-children affordance rows in the main transcript.
lanes=0; i=0
while [ "$i" -lt 60 ]; do
  pane=$($T capture-pane -p -t nexus-probe 2>/dev/null)
  if echo "$pane" | grep -q "alpha" && echo "$pane" | grep -q "beta"; then
    lanes=1; break
  fi
  sleep 1; i=$((i+1))
done
sleep 2
$T capture-pane -p -t nexus-probe > "$OUT/probe-main.txt"
echo "LANES=$lanes"

# STEP 1: the PLAIN Down arrow on the empty input — the D6 refusal
# fallback opens the picker (the status bar's "↓ N subagents" teaches it).
$T send-keys -t nexus-probe Down
sleep 2
$T capture-pane -p -t nexus-probe > "$OUT/probe-picker.txt"

# STEP 2: Down again — the picker's OWN selection moves to the second row.
$T send-keys -t nexus-probe Down
sleep 2
$T capture-pane -p -t nexus-probe > "$OUT/probe-picker-2.txt"

# STEP 3: Enter — focus the selected lane.
$T send-keys -t nexus-probe Enter
sleep 3
$T capture-pane -p -t nexus-probe > "$OUT/probe-focused.txt"

# STEP 4: the RIGHT arrow — walk to the sibling lane.
$T send-keys -t nexus-probe Right
sleep 3
$T capture-pane -p -t nexus-probe > "$OUT/probe-sibling.txt"

# STEP 5: Esc — back to the parent.
$T send-keys -t nexus-probe Escape
sleep 2
$T capture-pane -p -t nexus-probe > "$OUT/probe-back.txt"

$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
wait "$srv" 2>/dev/null

echo "===== MARKERS ====="
for f in main picker picker-2 focused sibling back; do
  p="$OUT/probe-$f.txt"
  printf '%-10s picker=%s viewing=%s readonly=%s alpha=%s beta=%s\n' "$f" \
    "$(grep -c 'subagents — Enter focuses' "$p" 2>/dev/null || echo 0)" \
    "$(grep -c 'viewing' "$p" 2>/dev/null || echo 0)" \
    "$(grep -c 'child lane is read-only' "$p" 2>/dev/null || echo 0)" \
    "$(grep -c 'alpha' "$p" 2>/dev/null || echo 0)" \
    "$(grep -c 'beta' "$p" 2>/dev/null || echo 0)"
done

for f in main picker picker-2 focused sibling back; do
  echo "===== PANE ($f) ====="
  cat "$OUT/probe-$f.txt"
done
echo "LANE PROBE DONE"
