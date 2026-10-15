#!/usr/bin/env python3
# Live-endpoint sustained-stream CPU profile (the HONEST numbers).
#
# Why live: the fake-server pty harness was proven void on 2026-10-15 — its
# turns drained ~0 bytes and never rendered the payload (the old "4.1% CPU"
# claims were this idle noise). NIM is also the real cadence: slower TTFB,
# longer streams. Protocol:
#   - tmux sessions (real terminal, the sanctioned live-test medium), 80x40.
#   - config = the operator's live config verbatim with db_path swapped to
#     the harness DB (scripts/loadtest/loadtest.db) — production DB untouched.
#   - per-SECOND /proc/<pid>/stat sampling (utime+stime, all threads).
#   - ADAPTIVE turn windows: NIM's TTFB is slow, so the stream-start sample
#     (>1.5% CPU) marks TTFB; the turn ends after 20 consecutive <0.5%
#     samples once streaming began. Caps: 120s no-start abort, 240s wall.
#   - capture-pane at mid-stream (turn 1) and end of every turn = the
#     visual proof the path actually rendered reasoning + reply.
#   - one app per path across all turns: the transcript grows, which
#     answers the O(N_rows) growth question.
# Manual harness; NOT part of ctest (tests stay pure-logic per AGENTS.md).
import os
import subprocess
import sys
import time

CFG = '/tmp/opencode/config.livecpu.json'
BIN = './build/nexus-agent'
PANEDIR = '/tmp/opencode/panes'
TURNS = 1
MID_AT = (30, 120, 300)  # mid-stream captures, samples after stream start
START_PCT = 1.5     # stream-start sample threshold (3 CONSECUTIVE samples)
QUIET_PCT = 0.5     # turn-end quiescence threshold
QUIET_N = 45        # consecutive quiet samples = turn done (NIM has mid-stream
                    # pauses >20s; the first live run ended a live turn on one)
NO_START_CAP = 150  # abort the turn if the stream never began (probe: ttfb 55s)
WALL_CAP = 480      # hard per-turn cap (probe: 55s ttfb + 253s+ stream, cut)
SETTLE_S = 5
IDLE_S = 6
HZ = os.sysconf('SC_CLK_TCK')

PATHS = {
    'off': ('OFF (stock widget-tree walk)', ''),
    'offscreen': ('NEXUS_OFFSCREEN=1 (offscreen blit)', 'NEXUS_OFFSCREEN=1 '),
    'mbuf': ('NEXUS_MBUF=1 (parts path)', 'NEXUS_MBUF=1 '),
}

PROMPT = ('Plan the implementation of a lock-free MPSC queue in C++17 with a '
          'complete memory-ordering analysis for every operation. Think '
          'through every design decision in detail before answering.')


def sh(cmd):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True).stdout


def cpu_seconds(pid):
    try:
        line = open('/proc/%d/stat' % pid).read()
        f = line[line.rindex(')') + 2:].split()
        return (int(f[11]) + int(f[12])) / HZ
    except (FileNotFoundError, ProcessLookupError, ValueError, IndexError):
        return None


def rss_mb(pid):
    try:
        line = open('/proc/%d/stat' % pid).read()
        f = line[line.rindex(')') + 2:].split()
        return int(f[21]) * os.sysconf('SC_PAGE_SIZE') // (1024 * 1024)
    except (FileNotFoundError, ProcessLookupError, ValueError, IndexError):
        return -1


def sample_idle(pid, seconds):
    rows = []
    t0 = time.time()
    while time.time() - t0 < seconds:
        c0 = cpu_seconds(pid)
        w0 = time.time()
        time.sleep(1.0)
        c1 = cpu_seconds(pid)
        if c0 is None or c1 is None:
            return None
        rows.append(((c1 - c0) / (time.time() - w0)) * 100.0)
    return rows


def run_turn(pid, sess, turn):
    """Adaptive window; returns (samples, start_idx) or None if dead.
    Stream start = 3 CONSECUTIVE samples over threshold: the single 5%
    submission paint must not read as TTFB end (first live run logged
    ttfb=0 that way)."""
    samples = []
    start_idx = None
    consec_active = 0
    quiet = 0
    mid_i = 0
    t0 = time.time()
    while True:
        wall = time.time() - t0
        if wall > WALL_CAP:
            break
        if start_idx is None and wall > NO_START_CAP:
            break
        c0 = cpu_seconds(pid)
        w0 = time.time()
        time.sleep(1.0)
        c1 = cpu_seconds(pid)
        if c0 is None or c1 is None:
            return None
        pctv = ((c1 - c0) / (time.time() - w0)) * 100.0
        samples.append(pctv)
        if start_idx is None:
            if pctv > START_PCT:
                consec_active += 1
                if consec_active >= 3:
                    start_idx = len(samples) - 3
            else:
                consec_active = 0
        else:
            if pctv < QUIET_PCT:
                quiet += 1
            else:
                quiet = 0
            if quiet >= QUIET_N:
                break
            if (mid_i < len(MID_AT)
                    and len(samples) - start_idx >= MID_AT[mid_i]):
                sh('tmux capture-pane -p -t %s > %s/%s-t%d-mid%d.txt'
                   % (sess, PANEDIR, sess, turn, MID_AT[mid_i]))
                mid_i += 1
    return samples, start_idx


def pane_stats(path):
    """Non-blank rows + honest live/settled state of the thinking block:
    live = spinner glyph + 'Thinking' (turn still running); settled =
    'Thought' (the ± settled header) — the first live run's 'idle-post'
    was actually a live stream because the detector quit mid-turn."""
    try:
        rows = open(path).read().splitlines()
    except FileNotFoundError:
        return 0, 'N', 'MISSING'
    nonblank = sum(1 for r in rows if r.strip())
    blob = '\n'.join(rows)
    if 'Thinking' in blob:
        return nonblank, 'Y', 'LIVE'
    if 'Thought' in blob or '\u2234' in blob:
        return nonblank, 'Y', 'SETTLED'
    return nonblank, 'N', 'none'


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in PATHS:
        sys.exit('usage: cpu_live.py <off|offscreen|mbuf> [turns]')
    label, envprefix = PATHS[sys.argv[1]]
    turns = int(sys.argv[2]) if len(sys.argv) > 2 else TURNS
    os.makedirs(PANEDIR, exist_ok=True)
    sess = 'livecpu-%s-%d' % (sys.argv[1], int(time.time()))
    sh('tmux kill-session -t %s 2>/dev/null' % sess)
    cmd = '%sexec %s --config %s --session %s' % (envprefix, BIN, CFG, sess)
    # NB: the command MUST be one quoted arg — tmux exec's unquoted
    # multi-arg commands directly (no shell), so a bare `exec ...` would
    # try to execvp a binary named "exec" and the pane dies instantly.
    sh("tmux new-session -d -x 80 -y 40 -s %s '%s'" % (sess, cmd))
    pid = ''
    for _ in range(20):
        pid = sh("tmux display-message -p -t %s '#{pane_pid}'" % sess).strip()
        if pid:
            break
        time.sleep(0.25)
    if not pid:
        sys.exit('ABORT: session never came up. tmux ls: %s' % sh('tmux ls').strip())
    try:
        comm = open('/proc/%s/comm' % pid).read().strip()
    except FileNotFoundError:
        sys.exit('ABORT: app died at startup (pane_pid=%s)' % pid)
    if 'nexus-agent' not in comm:
        sys.exit('ABORT: pane pid %s is %r, not the app' % (pid, comm))
    print('=== %s | session %s | pid %s ===' % (label, sess, pid), flush=True)
    time.sleep(10)  # startup: catalog fetch, history load
    # Ctrl+T: show the live reasoning BODY (operator usage mode). Default
    # is hidden (showThinking=false) — the first live run measured the
    # collapsed state and proved cost grows with INVISIBLE content.
    sh('tmux send-keys -t %s C-t' % sess)
    time.sleep(1)
    idle_pre = sample_idle(int(pid), IDLE_S)
    if idle_pre is None:
        sys.exit('ABORT: app died in idle-pre')
    print('  idle-pre : %4.1f%% (%s)' % (sum(idle_pre) / len(idle_pre),
                                         ' '.join('%.0f' % x for x in idle_pre)),
          flush=True)
    for turn in range(1, turns + 1):
        sh("tmux send-keys -t %s -l '%s'" % (sess, PROMPT))
        sh('tmux send-keys -t %s Enter' % sess)
        r = run_turn(int(pid), sess, turn)
        if r is None:
            print('  turn %d: PROCESS DIED' % turn, flush=True)
            break
        samples, start_idx = r
        settle = sample_idle(int(pid), SETTLE_S)
        if settle is None:
            print('  turn %d: PROCESS DIED in settle' % turn, flush=True)
            break
        endcap = '%s/%s-t%d.txt' % (PANEDIR, sess, turn)
        sh('tmux capture-pane -p -t %s > %s' % (sess, endcap))
        nonblank, think, state = pane_stats(endcap)
        wall = len(samples)
        if start_idx is None:
            print('  turn %d: NO STREAM within %ds (server/model issue?)'
                  % (turn, wall), flush=True)
            continue
        stream = samples[start_idx:]
        avg = sum(stream) / len(stream)
        peak = max(stream)
        print('  turn %d: wall %3ds ttfb %3ds stream %3ds avg %5.1f%% '
              'peak %5.1f%% settle %4.1f%% rss %4dM pane rows %3d '
              'thinking %s(%s) | s-by-s %s' % (
                  turn, wall, start_idx, len(stream), avg, peak,
                  sum(settle) / len(settle), rss_mb(int(pid)), nonblank,
                  think, state,
                  ' '.join('%.0f' % x for x in
                           samples[max(0, start_idx - 5):])), flush=True)
    # Esc: cancel any still-live turn (streams outlive the WALL cap at high
    # reasoning effort) so the idle windows measure AT REST, not a live tail.
    sh('tmux send-keys -t %s Escape' % sess)
    time.sleep(2)
    postcap = '%s/%s-post.txt' % (PANEDIR, sess)
    sh('tmux capture-pane -p -t %s > %s' % (sess, postcap))
    cancel = sample_idle(int(pid), 8)
    idle_post = sample_idle(int(pid), IDLE_S)
    if cancel is None or idle_post is None:
        print('  PROCESS DIED post-cancel', flush=True)
    else:
        print('  post-cancel settle: %4.1f%% (%s)' % (
            sum(cancel) / len(cancel),
            ' '.join('%.0f' % x for x in cancel)), flush=True)
        print('  idle-post: %4.1f%% (%s)' % (sum(idle_post) / len(idle_post),
                                             ' '.join('%.0f' % x for x in idle_post)),
              flush=True)
    sh('tmux kill-session -t %s 2>/dev/null' % sess)
    print('PATH-DONE %s' % sys.argv[1], flush=True)


if __name__ == '__main__':
    main()
