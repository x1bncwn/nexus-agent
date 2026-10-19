#!/bin/sh
# Edge-measurement harness: run the agent at a fixed 80-col width against
# the fake think-mode server, drive one prompt, capture the pane, and report
# per-row painted lengths so the right-edge truncation can be measured.
#
# Usage: sh scripts/loadtest/edge_measure.sh [PORT] [COLS]
# Requires: the fake server already running on PORT (default 8078) in MODE=think.
set -e
PORT="${1:-8078}"
COLS="${2:-80}"
SESSION=edge-$$

# Fresh session, exact width, no status line.
tmux kill-session -t "$SESSION" 2>/dev/null || true
tmux new-session -d -x "$COLS" -y 40 -s "$SESSION" "./build/nexus-agent --config scripts/loadtest/config.edge.json"
sleep 2

# Drive one prompt through it.
tmux send-keys -t "$SESSION" "Describe the project structure in detail." Enter

# Wait for the turn to finish (spinner settles, reply painted).
sleep 25

# Capture the pane exactly, byte-for-byte, and count painted cells per row.
tmux capture-pane -p -t "$SESSION" > /tmp/edge_pane.txt

echo "=== pane captured ($(wc -l < /tmp/edge_pane.txt) rows) ==="
# Longest painted line in cells (strip trailing whitespace; the terminal width is 80).
awk '{ n=length($0); gsub(/[ 	]+$/, "", $0); n=length($0); if (n>max) max=n } END { print "max painted cols: " max " (term width 80)" }' /tmp/edge_pane.txt
# Rows that run right up to the edge (possible clipped-glyph sites).
echo "=== rows at >= 78 cols ==="
awk '{ n=$0; gsub(/[ 	]+$/, "", n); if (length(n)>=78) print length(n) "|" $0 }' /tmp/edge_pane.txt | head -20

echo "=== rows 70-77 cols (near-edge wrap points) ==="
awk '{ n=$0; gsub(/[ 	]+$/, "", n); if (length(n)>=70 && length(n)<78) print length(n) "|" $0 }' /tmp/edge_pane.txt | head -20

# Show the last 12 rows verbatim for eyeballing artifacts.
echo "=== last 12 rows verbatim ==="
tail -12 /tmp/edge_pane.txt

# Leave the session alive for interactive inspection; kill with:
#   tmux kill-session -t $SESSION
