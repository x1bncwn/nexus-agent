#!/bin/sh
# GAUGE REPRO (the operator's exact live sequence, 2026-10-25): build
# real history in a big window, /compact, QUIT, --resume, and capture
# the gauge at each stage. RED on the unfixed tree: the post-compact
# gauge stays at the last request's occupancy, and the resumed gauge
# restores the stale stored peak — both live reports.
set -u
cd /home/x1bncwn/claude/nexus-agent
OUT=/tmp/opencode/replaytest
T="tmux -L replaytest"
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE=compact PORT=8078 \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/gauge-server.log" 2>&1 &
srv=$!
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/gauge-server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done
$T kill-server 2>/dev/null

wait_idle() {
  i=0; while [ "$i" -lt 40 ]; do
    sleep 1
    bot=$($T capture-pane -p -t gg | tail -n 1)
    case "$bot" in *"●│"*) return 0 ;; esac
    i=$((i+1))
  done
  return 1
}
gauge() {  # parse "X/YK n%" from the status row -> tokens as a number
  $T capture-pane -p -t gg | tail -n 1 | \
    grep -oE '[0-9.]+[KM]/' | head -1 | tr -d '/KM'
}

# Run A: fresh session, 40 turns of real history.
$T new-session -d -s gg -x 80 -y 30 \
  "./build/nexus-agent --config scripts/loadtest/config.bigwindow.json"
sleep 5
n=1; while [ "$n" -le 40 ]; do
  $T send-keys -t gg "turn $n" Enter
  wait_idle || break
  n=$((n+1))
done
PRE=$(gauge)
echo "pre-compact gauge: $PRE"

# /compact (forced).
$T send-keys -t gg "/compact" Enter
i=0; while [ "$i" -lt 30 ]; do
  sleep 1
  $T capture-pane -p -t gg > "$OUT/gauge-pane-compact.txt"
  grep -q "context is now this summary" "$OUT/gauge-pane-compact.txt" && break
  i=$((i+1))
done
POST=$(gauge)
echo "post-compact gauge: $POST"

$T send-keys -t gg q
sleep 1
$T kill-server 2>/dev/null

# Run B: --resume, gauge captured BEFORE any request.
$T new-session -d -s gg -x 80 -y 30 \
  "./build/nexus-agent --config scripts/loadtest/config.bigwindow.json --resume"
sleep 6
RESUME=$(gauge)
echo "resumed (pre-request) gauge: $RESUME"

# /compact on the resumed session -> the refusal.
$T send-keys -t gg "/compact" Enter
sleep 4
$T capture-pane -p -t gg > "$OUT/gauge-pane-refusal.txt"
REFUSAL=$(grep -c "keep-recent tail" "$OUT/gauge-pane-refusal.txt")
REFUSAL_G=$(gauge)
echo "refusal painted: $REFUSAL; gauge after refusal: $REFUSAL_G"

$T send-keys -t gg q
sleep 1
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null

echo "===== ASSERTS ====="
python3 - "$PRE" "$POST" "$RESUME" "$REFUSAL" "$REFUSAL_G" <<'PY'
import sys
def num(s):
    try: return float(s)
    except: return -1.0
pre, post, resume, refusal, refg = (num(x) for x in sys.argv[1:6])
ok_post = 0 < post < pre * 0.6
ok_resume = 0 < resume < pre * 0.6
ok_ref = refusal == 1 and 0 < refg < pre * 0.6
print("PASS: post-compact %s < 0.6*pre %s" % (post, pre) if ok_post
      else "FAIL: post-compact gauge did NOT drop (pre=%s post=%s)" % (pre, post))
print("PASS: resumed gauge %s reflects the compacted shape" % resume if ok_resume
      else "FAIL: resumed gauge shows the stale peak (pre=%s resume=%s)" % (pre, resume))
print("PASS: refusal honest + gauge held at %s" % refg if ok_ref
      else "FAIL: refusal=%s gauge=%s (pre=%s)" % (refusal, refg, pre))
PY
echo "GAUGE REPRO DONE"
