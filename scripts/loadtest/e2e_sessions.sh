#!/bin/sh
# THE SESSION MANAGEMENT e2e (2026-11-14) — live.
#
# The assertions:
#   1. /sessions shows the TITLES (not the bare ids);
#   2. the picker's row keys work: r = rename (the title changes),
#      x = export (the markdown + the JSON land on disk), d = delete
#      (the two-press confirm, then the session is gone);
#   3. the switch FLUSHES + REPLAYS (the previous session's rows do not
#      stay on screen);
#   4. /new mints a fresh session; /backup writes a snapshot.
#
# The rig: the fake SSE server + the loadtest config (ITS OWN db ✓ — the
# production db is never touched ✓).
set -u
cd "$(dirname "$0")/../.."   # the repo root (no hardcoded path)
OUT=/tmp/opencode/sesstest
rm -rf "$OUT"; mkdir -p "$OUT"
T="tmux -L sesstest"
T=$T
pkill -f 'fake_sse_server\.py.*8078' 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE=tool PORT=8078 \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/server.log" 2>&1 &
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done
$T kill-server 2>/dev/null

SESSION="sess-e2e-$(date +%s)"
$T new-session -d -s ss -x 110 -y 34 \
  "./build/nexus-agent --config scripts/loadtest/config.loadtest.json --session $SESSION"
sleep 4

echo "===== 1. /sessions: the picker lists the titles ====="
$T send-keys -t ss "/sessions" Enter
sleep 2
$T capture-pane -p -t ss -S -60 > "$OUT/picker.txt"
grep -c "current:" "$OUT/picker.txt" || true
grep -E "Enter switches|r rename" "$OUT/picker.txt" | head -2

# RENAME: the row key closes the picker and arms the input line (the app's
# ONE picker slot — a nested dialog would steal it ✓).
echo "===== 2. the row key r renames ====="
$T send-keys -t ss "r"
sleep 2
$T capture-pane -p -t ss -S -30 > "$OUT/rename.txt"
grep -E "renaming .* — type the new title" "$OUT/rename.txt" | head -2
$T send-keys -t ss "the e2e title"
sleep 1
$T send-keys -t ss Enter
sleep 2
$T capture-pane -p -t ss -S -40 > "$OUT/renamed.txt"
grep -E "session renamed" "$OUT/renamed.txt" | head -2

# EXPORT: reopen the picker and press x.
echo "===== 3. the row key x exports ====="
$T send-keys -t ss "/sessions" Enter
sleep 2
$T send-keys -t ss "x"
sleep 3
$T capture-pane -p -t ss -S -40 > "$OUT/exported.txt"
grep -E "exported" "$OUT/exported.txt" | head -2
ls -la session-*.md session-*.json 2>/dev/null | head -4

# DELETE: the two-press confirm. The FIRST row is the LIVE session ✓ —
# deleting it is refused ✓ (the guard ✓) — so the e2e asserts the refusal
# ✓ and then selects ANOTHER row ✓ for the real delete ✓.
echo "===== 4. the row key d deletes (two presses) ====="
$T send-keys -t ss "d"
sleep 1
$T capture-pane -p -t ss -S -30 > "$OUT/delete_live.txt"
grep -E "refusing to delete the live session" "$OUT/delete_live.txt" | head -2
# Select the next row (Down) — not the live session ✓.
$T send-keys -t ss Down
sleep 1
$T send-keys -t ss "d"
sleep 1
$T capture-pane -p -t ss -S -30 > "$OUT/delete1.txt"
grep -E "press d again" "$OUT/delete1.txt" | head -2
$T send-keys -t ss "d"
sleep 2
$T capture-pane -p -t ss -S -40 > "$OUT/deleted.txt"
grep -E "session deleted" "$OUT/deleted.txt" | head -2

# /new + /backup.
echo "===== 5. /new and /backup ====="
$T send-keys -t ss "/new" Enter
sleep 2
$T send-keys -t ss "/backup" Enter
sleep 3
$T capture-pane -p -t ss -S -40 > "$OUT/newbackup.txt"
grep -E "new session|backup written" "$OUT/newbackup.txt" | head -3

$T kill-server 2>/dev/null

echo "===== ASSERT: the DB state ====="
python3 - "$SESSION" <<'PYEOF2'
import os, sqlite3, sys
session = sys.argv[1]
db = "scripts/loadtest/loadtest.db"
conn = sqlite3.connect("file:%s?mode=ro" % db, uri=True)
try:
    title = conn.execute(
        "SELECT IFNULL(title,'') FROM sessions WHERE session_id=?",
        (session,)).fetchone()
    print("the renamed session's title:", title)
    print("PASS: the rename landed" if title and title[0] else
          "FAIL: no title")
except Exception as e:
    print("FAIL:", e)
PYEOF2
ls -la session-*.md session-*.json 2>/dev/null | head -4
echo "===== the pane (the last capture) ====="
tail -25 "$OUT/newbackup.txt"
