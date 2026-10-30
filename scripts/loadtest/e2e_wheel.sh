#!/bin/sh
# E2E live battery for the wheel-unpin contract (plan 2026-10-19 B).
# The bug: after a turn closes (BusyChanged "0"), wheel-up fell through to
# the vendored ScrollableVertical and never broke tail-follow — the
# position re-derivation in the live paint was delta-driven and dead with
# no stream, so the view snapped back to the tail; keys worked (scrollBy).
# The fix: TailScroll::on_event treats wheel as manual scroll (wheel-up
# breaks follow; wheel-down within 1 row of tail re-arms).
# This drives it against the shipped binary under tmux by injecting RAW
# SGR mouse sequences (the app enables DECSET 1006, so ESC[<64;..M parses
# as wheel-up) via `tmux send-keys -l`. MODE=longreply: every reply is a
# tall multi-screen body with marked head/tail rows.
# Manual harness, NOT part of ctest. Run: sh scripts/loadtest/e2e_wheel.sh
# Captures land in /tmp/opencode/wheel-*.txt (operator scratch).
set -u
cd "$(dirname "$0")/../.."
PORT=8078
OUT=/tmp/opencode
mkdir -p "$OUT"
ESC=$(printf '\033')
sess=nexus-e2e-wheel

LOG_REQ=1 MODE=longreply PORT=$PORT python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/e2e-wheel-server.log" 2>&1 &
srv=$!
sleep 1
tmux kill-session -t "$sess" 2>/dev/null
# Manual-envelope transport (config.manual.json): MODE=longreply streams
# its reply as the manual envelope — in native mode that shape is the
# leak the engine refuses (the first run died at the nudge budget before
# any reply painted; harness bug, not a wheel bug).
tmux new-session -d -s "$sess" -x 100 -y 30 \
  "./build/nexus-agent --config scripts/loadtest/config.manual.json"
sleep 2

cap() { tmux capture-pane -p -S -80 -t "$sess"; }
# Wheel-up (button 64) / wheel-down (65) press at row 10 — mid-transcript.
wheel_up() { i=0; while [ "$i" -lt "${1:-1}" ]; do tmux send-keys -t "$sess" -l "$ESC[<64;50;10M"; sleep 0.05; i=$((i+1)); done; }
wheel_down() { i=0; while [ "$i" -lt "${1:-1}" ]; do tmux send-keys -t "$sess" -l "$ESC[<65;50;10M"; sleep 0.05; i=$((i+1)); done; }

tmux send-keys -t "$sess" hello Enter
sleep 8                              # tall reply streams + turn CLOSES
cap > "$OUT/wheel-1-baseline.txt"     # expect: pinned at tail

wheel_up 12
sleep 0.5
cap > "$OUT/wheel-2-after-wheelup.txt"  # expect: unpinned — old rows on top

tmux send-keys -t "$sess" again Enter
sleep 3
cap > "$OUT/wheel-3-during-second-reply.txt"  # expect: at the TAIL — submit
                                    # re-arms follow BY DESIGN (main.cpp:2745,
                                    # "a submitted prompt = take me to the new
                                    # turn"). This step can NOT observe the
                                    # "stream snaps an unpinned view" bug in
                                    # isolation: every new reply requires a
                                    # submit, and submit re-arms. The unpinned-
                                    # under-stream contract is carried by
                                    # wheel-2 (no submit between wheel-up and
                                    # capture).

wheel_down 20
sleep 0.5
cap > "$OUT/wheel-4-after-wheeldown.txt"  # expect: tail rows visible again

tmux send-keys -t "$sess" third Enter
sleep 4
cap > "$OUT/wheel-5-during-third-reply.txt"  # expect: FOLLOWING (re-armed)

tmux kill-session -t "$sess" 2>/dev/null
kill "$srv" 2>/dev/null
wait "$srv" 2>/dev/null

echo "===== WHEEL E2E: server requests ====="
wc -l < "$OUT/e2e-wheel-server.log"
for f in "$OUT"/wheel-*.txt; do
  echo "--- $f (head 6 / tail 5) ---"
  head -6 "$f"
  echo "   ..."
  tail -5 "$f"
done
echo "WHEEL E2E DONE (full captures: $OUT/wheel-*.txt)"
