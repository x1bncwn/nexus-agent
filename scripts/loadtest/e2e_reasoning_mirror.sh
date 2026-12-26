#!/bin/sh
# THE REASONING MIRROR live e2e (2026-12-26 reasoning-mirror plan).
#
# MODE=think streams reasoning_content + text per turn; TWO turns so turn 2's
# request carries turn 1's assistant history. Reasoning carriage is UNIVERSAL
# (the operator's ruling 2026-12-26 — no per-provider knob: reasoning_content
# is part of the reply the provider emitted, so it threads back), so the
# assertion is: turn 2's request dump CARRIES reasoning_content — the
# persisted reasoning rides back into context, end to end.
#
# Standing rules honoured: a DEDICATED tmux socket, a SCOPED pkill (the
# server's port, never a name match that hits this script), a SEPARATE db
# (never the production or loadtest db), commands live in THIS file.
set -u
cd "$(dirname "$0")/../.."   # the repo root
OUT=/tmp/opencode/reasoningmirror
PORT=8081
T="tmux -L reasonmirror"

rm -rf "$OUT"; mkdir -p "$OUT/reqs"
$T kill-server 2>/dev/null
pkill -f "fake_sse_server\.py.*$PORT" 2>/dev/null
sleep 1
PYTHONUNBUFFERED=1 MODE=think PORT=$PORT \
  python3 scripts/loadtest/fake_sse_server.py \
  > "$OUT/server.log" 2>&1 &
srv=$!
i=0; while [ "$i" -lt 10 ]; do
  grep -q "loadtest server on" "$OUT/server.log" 2>/dev/null && break
  sleep 1; i=$((i+1))
done

SESSION="rmirror-$(date +%s)"
$T new-session -d -s rm -x 100 -y 34 \
  "LLAMA_DUMP_REQUEST_DIR=$OUT/reqs ./build/nexus-agent --config scripts/loadtest/config.reasoningmirror.json --session $SESSION"
sleep 5

# TURN 1 — its reasoning + reply persist.
$T send-keys -t rm "first prompt" Enter
i=0; while [ "$i" -lt 60 ]; do
  sleep 1
  bot=$($T capture-pane -p -t rm | tail -n 1)
  case "$bot" in *"●│"*) break ;; esac
  i=$((i+1))
done
sleep 1

# TURN 2 — its request carries turn 1's assistant history (with reasoning).
$T send-keys -t rm "second prompt" Enter
i=0; while [ "$i" -lt 60 ]; do
  sleep 1
  bot=$($T capture-pane -p -t rm | tail -n 1)
  case "$bot" in *"●│"*) break ;; esac
  i=$((i+1))
done
sleep 1

$T kill-server 2>/dev/null
kill "$srv" 2>/dev/null
pkill -f "fake_sse_server\.py.*$PORT" 2>/dev/null

reqs=$(ls "$OUT/reqs" 2>/dev/null | wc -l | tr -d ' ')
# THE PRECISE assertion: an ASSISTANT message in some request carries
# reasoning_content (the persisted reasoning threading back). A bare grep
# would FALSE-POSITIVE on the system prompt — nexus-agent injects AGENTS.md
# (which mentions reasoning_content) into the system context, so the string
# appears in EVERY request's system message. Only an assistant-message hit is
# the real signal.
hits=$(python3 -c '
import json, glob
n = 0
for f in glob.glob("'$OUT'/reqs/*.json"):
    try: d = json.load(open(f))
    except Exception: continue
    for m in d.get("messages", []):
        if m.get("role") == "assistant" and m.get("reasoning_content"):
            n += 1
            break
print(n)
' 2>/dev/null)
echo "== RESULT =="
echo "requests=$reqs requests_with_assistant_reasoning=$hits"
if [ "$hits" -gt 0 ]; then
  echo "PASS: an assistant message carried reasoning_content (universal carriage)"
  exit 0
fi
echo "FAIL: no assistant message carried reasoning_content"
exit 1