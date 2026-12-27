#!/bin/sh
# MARKDOWN RENDERING E2E (the 2026-12-26 full-rendering fix): the compaction
# summary's heading renders WITHOUT the literal "##" markers, and the
# heading/strong runs carry BOLD (the 2026-12-13 ledger's deferred
# observation: appendSpans dropped the flags — every markdown row rendered
# the roles by color only). MODE=compactmd answers the summarizer with a
# markdown body (a heading + a bold run) against config.compact.json's tiny
# window; the pane is captured WITH escapes (-e) so the SGR proof is in-band.
# Isolated db_path (scripts/loadtest/loadtest.db) — never the production DB.
#
# THE TURN LOOP (the 2026-12-26 harness fix): /compact on a SHORT history
# answers "nothing to compact yet" (no older span to summarize — the
# verbatim tail swallows everything), so the loop drives turns until
# AUTO-compaction fires (the tiny window guarantees it once a span exists),
# polling every second DURING the turn so the capture happens while the
# summary row is painted (the verbose reply scrolls slowly but surely).
set -u
cd /home/x1bncwn/claude/nexus-agent
OUT=/tmp/opencode/mdtest
rm -rf "$OUT"; mkdir -p "$OUT"
T="tmux -L mdtest"
pkill -f 'fake_sse_server\.py' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE=compactmd PORT=8078 \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/server.log" 2>&1 &
srv=$!
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done
$T kill-server 2>/dev/null

$T new-session -d -s mdr -x 100 -y 50 \
  "./build/nexus-agent --config scripts/loadtest/config.compact.json"
sleep 5

found=0
n=1
while [ "$n" -le 30 ] && [ "$found" -eq 0 ]; do
  $T send-keys -t mdr "turn $n" Enter
  i=0
  while [ "$i" -lt 45 ]; do
    sleep 1
    $T capture-pane -p -t mdr > "$OUT/pane.txt"
    if grep -q "Compaction harness summary" "$OUT/pane.txt"; then
      found=1
      break
    fi
    i=$((i+1))
  done
  n=$((n+1))
done
if [ "$found" -eq 1 ]; then
  $T capture-pane -e -p -t mdr > "$OUT/pane-esc.txt"
  echo "summary row hit on turn $((n-1))"
else
  echo "FAIL: no summary row after 30 turns"
fi
$T send-keys -t mdr q
sleep 1
$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null

echo "===== ASSERT 1: the summary is visible ====="
grep -c "Compaction harness summary" "$OUT/pane.txt"

echo "===== ASSERT 2: NO literal ## markers in the pane ====="
if [ "$found" -eq 1 ] && grep -n "##" "$OUT/pane.txt"; then
  echo "FAIL: literal ## present"
else
  if [ "$found" -eq 1 ]; then echo "PASS: no ## markers"; else echo "SKIP (no summary rendered)"; fi
fi

echo "===== ASSERT 3: the heading + strong runs carry BOLD (SGR proof) ====="
python3 - "$OUT/pane-esc.txt" <<'PY'
import sys, os
path = sys.argv[1]
if not os.path.exists(path):
    print("SKIP (no escape capture)")
    sys.exit(0)
raw = open(path, encoding="utf-8", errors="replace").read()
head_ok = False
strong_ok = False
for line in raw.splitlines():
    if "Compaction harness summary" in line and "\x1b[1m" in line:
        head_ok = True
    if "deploy window is" in line and "\x1b[1m" in line:
        strong_ok = True
print("PASS: the heading run is bold" if head_ok
      else "FAIL: heading not bold")
print("PASS: the strong run is bold" if strong_ok
      else "FAIL: strong run not bold")
PY
echo "MARKDOWN RENDER E2E DONE"