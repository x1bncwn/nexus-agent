#!/bin/sh
# STEER-WINDOW E2E (the live ordering report, 2026-10-24): steer DURING
# a tool round; the tool END row (a NEW part created while the marker is
# pinned) must paint ABOVE the marker, directly below its call row —
# never beneath an active steer turn. Then the drain echo lands below.
set -u
cd /home/x1bncwn/claude/nexus-agent
OUT=/tmp/opencode/replaytest
T="tmux -L replaytest"
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE=steerwindow PORT=8078 \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/sw-server.log" 2>&1 &
srv=$!
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/sw-server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done
$T kill-server 2>/dev/null
$T new-session -d -s sw -x 80 -y 30 \
  "./build/nexus-agent --config scripts/loadtest/config.native.json"
sleep 2
$T send-keys -t sw hello Enter
sleep 4   # the request fires + the shell(sleep 4) tool row paints
$T send-keys -t sw "STEERTEST" C-s
sleep 1
$T capture-pane -p -t sw > "$OUT/sw-pending.txt"
sleep 5   # the tool completes: tool_end paints while pinned
$T capture-pane -p -t sw > "$OUT/sw-hoisted.txt"
i=0; while [ "$i" -lt 40 ]; do
  sleep 1
  bot=$($T capture-pane -p -t sw | tail -n 1)
  case "$bot" in *"●│"*) break ;; esac
  i=$((i+1))
done
$T capture-pane -p -t sw > "$OUT/sw-final.txt"
$T send-keys -t sw q
sleep 1
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
echo "===== HOISTED (tool_end above the marker, below its call) ====="
cat "$OUT/sw-hoisted.txt" | sed -n '1,14p'
echo "===== ASSERT ====="
python3 - <<'PY'
def idx(path, needle):
    for i, l in enumerate(open(path)):
        if needle in l: return i
    return -1
h = "/tmp/opencode/replaytest/sw-hoisted.txt"
lines = [l.rstrip("\n") for l in open(h)]
call = idx(h, "● shell(")
end = idx(h, "↳")
mark = idx(h, "steering the current turn")
you = idx(h, "STEERTEST")
ok = 0 <= call < end < you < mark
# Segment gaps travel WITH the steer block: a blank row between the
# tool result and the you-row, and between the you-row and the marker
# (the stranded-gap bug glued the marker to the row above).
gap1 = you > 0 and lines[you - 1].strip() == ""
gap2 = mark > 0 and lines[mark - 1].strip() == ""
print("PASS: call=%d end=%d you=%d marker=%d gaps=%s%s" % (
    call, end, you, mark, gap1, gap2)
    if ok and gap1 and gap2 else
    "FAIL: call=%d end=%d you=%d marker=%d gap1=%s gap2=%s" % (
        call, end, you, mark, gap1, gap2))
PY
echo "===== FINAL (drain echo below the marker) ====="
grep -n "steering the current turn\|steered into the turn\|Steer window round complete" "$OUT/sw-final.txt"
