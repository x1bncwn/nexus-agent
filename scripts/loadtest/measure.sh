#!/bin/sh
# CPU sampler for load testing: samples /proc/<pid>/stat utime+stime over
# an interval and reports percent of one core. No perf needed.
#
# usage: measure.sh <pid> [interval_seconds=5]
PID=$1
INTERVAL=${2:-5}
[ -z "$PID" ] && { echo "usage: measure.sh <pid> [interval_seconds]"; exit 2; }

HZ=$(getconf CLK_TCK)
read_ticks() {
  awk '{print $14+$15}' /proc/$PID/stat 2>/dev/null
}

A=$(read_ticks)
[ -z "$A" ] && { echo "no such process: $PID"; exit 1; }
sleep "$INTERVAL"
B=$(read_ticks)
[ -z "$B" ] && { echo "process exited during sampling"; exit 1; }

awk -v a="$A" -v b="$B" -v hz="$HZ" -v i="$INTERVAL" \
  'BEGIN { printf "pid %s: %.1f%% of one core over %ss (utime+stime)\n", "'"$PID"'", (b-a)*100/(hz*i), i }'
