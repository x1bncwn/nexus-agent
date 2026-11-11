#!/usr/bin/env python3
"""Single-path sustained-stream CPU profile (the honest profile).

WHY SINGLE-PATH: the transcript has ONE render path since 2026-10-17 --
the offscreen machinery and the NEXUS_OFFSCREEN / NEXUS_MBUF flags are
GONE. An A/B harness that still flips those flags profiles the SAME path
three times and reads as a valid comparison. This harness profiles the
one path that exists.

WHY THE NUMBERS ARE TRUSTWORTHY (the 2026-10-15 invalidated runs are the
lesson -- their "4.1% CPU" was an idle app, not a rendering app):
  1. A TCP-connect PROOF that the fake server really bound the port
     before the turn (the earlier runs measured an idle app because
     another process held the port).
  2. Per-SECOND /proc/<pid>/stat sampling (utime+stime, all threads)
     DURING the stream -- sustained numbers, not post-hoc idle deltas.
  3. A PANE CAPTURE per turn, greped for the reasoning payload AND the
     final reply. A turn that did not render is reported INVALID and is
     never averaged into the summary.
  4. The reasoning body is made VISIBLE (Ctrl+T) -- the operator's usage
     mode. The collapsed state UNDERSTATES the cost: the visible body
     re-wraps on every delta, the collapsed header does not.
  5. One app across all turns -- the transcript grows turn over turn,
     which answers the O(N_rows) growth question.
  6. Idle windows before and after the turns (the 250ms tick at rest).

WHY THE TURN IS EVENT-DRIVEN (the 2026-10-31 first run was contaminated):
the fixed wall-clock window ended the sampling window while the turn was
STILL LIVE, the harness killed the fake server mid-stream, and the NEXT
prompt was therefore QUEUED instead of submitted ("queued (1)" in the
pane). Every turn after the first then measured the PREVIOUS turn's
stream. The turn now ENDS when the turn is actually SETTLED: the final
reply is on screen AND the status-bar spinner is gone (the spinner is the
busy signal). The server stays alive until then, so an engine-side
in-turn continuation (the length-continue path) can finish.

WHY THE SERVER LOG (THINKLOG): the app consumed a 500-delta stream in
~100s while a dumb curl consumer got the same stream in ~18s. The
per-chunk SEND timestamps separate the two possible causes: a blocked
server (the app is not reading) versus a fast server (the app is the
slow side).

Manual harness; NOT part of ctest (tests stay pure-logic per AGENTS.md).
"""
import os
import re
import socket
import subprocess
import sys
import time

BIN = './build/nexus-agent'
CFG = 'scripts/loadtest/config.cpu.json'
PORT = 8078
SOCK = 'nexus-cpu'          # private tmux socket: the operator's own
                            # sessions stay untouched
TURNS = int(os.environ.get('CPU_TURNS', '3'))
# CPU_THINK=0 measures the COLLAPSED header (the reasoning body hidden);
# CPU_THINK=1 measures the operator's real mode (body visible). The A/B
# isolates the cost of the visible body's re-wrap.
SHOW_THINKING = os.environ.get('CPU_THINK', '1') != '0'
TURN_CAP_S = float(os.environ.get('CPU_TURN_CAP', '300'))
MID_AT = 8.0               # mid-stream pane capture (the visual proof)
SETTLE_S = 4.0
IDLE_S = 6.0
HZ = os.sysconf('SC_CLK_TCK')
PROMPT = 'stream a long reply now please'
MARKER_REASON = 'long reasoning stream'
MARKER_FINAL = 'long think done'
MARKER_QUEUE = 'queued ('
MARKER_HEADER = 'Thinking'   # the live header ("∴ Thinking · N tok") --
                              # the COLLAPSED-mode reasoning proof (the
                              # body is hidden by design there, so the
                              # payload marker cannot be the proof)
SPINNER = re.compile('[\u2800-\u28ff]')
READY_MARKER = 'provider(s) configured'  # the app's ready banner --
                                          # the startup gate: the model
                                          # catalog fetch takes ~20s, and
                                          # a prompt typed BEFORE the app
                                          # is ready is SWALLOWED (the
                                          # first turn of the 2026-10-31
                                          # run sat 300s and never
                                          # submitted)
READY_CAP_S = 90.0
FINAL_GRACE_S = 30.0       # after the final text appears, wait this long
                           # for the spinner to clear (the engine's
                           # in-turn continuation); then accept the turn


def tmux(*args):
    """Run tmux on the PRIVATE socket; return stdout (list argv, no shell)."""
    r = subprocess.run(['tmux', '-L', SOCK] + list(args),
                       capture_output=True, text=True)
    return r.stdout


def tcp_bound(port):
    s = socket.socket()
    s.settimeout(1.0)
    try:
        s.connect(('127.0.0.1', port))
        return True
    except OSError:
        return False
    finally:
        s.close()


def start_server(thinklog=None):
    """Fresh thinklong server with a BIND PROOF (never measure an idle app).

    A FRESH process per turn: the fake server's thinklong stream is
    gated once per process (_thinklong_sent), so a reused server would
    answer the second turn with the final envelope only -- no stream.
    """
    env = dict(os.environ)
    env['MODE'] = 'thinklong'
    env['PORT'] = str(PORT)
    if thinklog:
        env['THINKLOG'] = thinklog
    log = open('/tmp/cpu_profile_srv.log', 'ab')
    p = subprocess.Popen(['python3', 'scripts/loadtest/fake_sse_server.py'],
                         stdout=log, stderr=log, env=env)
    for _ in range(50):
        if tcp_bound(PORT):
            return p
        if p.poll() is not None:
            break
        time.sleep(0.1)
    p.kill()
    sys.exit('ABORT: fake server never bound 127.0.0.1:%d' % PORT)


def stop_server(p):
    p.terminate()
    try:
        p.wait(timeout=2)
    except subprocess.TimeoutExpired:
        p.kill()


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


def pct(rows):
    wall = sum(r[1] for r in rows)
    return 100.0 * sum(r[0] for r in rows) / wall if wall > 0 else 0.0


def sample(pid, seconds):
    """Per-second (cpu-seconds, wall-seconds) samples."""
    rows = []
    t0 = time.time()
    while time.time() - t0 < seconds:
        c0 = cpu_seconds(pid)
        w0 = time.time()
        time.sleep(1.0)
        c1 = cpu_seconds(pid)
        if c0 is None or c1 is None:
            return None
        rows.append((c1 - c0, time.time() - w0))
    return rows


def pane_text(sess):
    """The live pane contents (the render proof source)."""
    return tmux('capture-pane', '-p', '-t', sess)


def pane_save(sess, path, text):
    try:
        with open(path, 'w') as f:
            f.write(text)
    except OSError:
        pass
    return path


def turn_busy(text):
    """True while the turn is live: the status bar's spinner glyph.

    The spinner is the app's own busy indicator (it rides the status
    bar's last non-blank line). The FINAL TEXT alone is NOT enough: the
    fake server's stream ends without the SSE [DONE] marker, so the
    engine treats the envelope as cut and runs an in-turn continuation --
    the final text is on screen while the turn is still running.
    """
    lines = [l for l in text.splitlines() if l.strip()]
    if not lines:
        return False
    return bool(SPINNER.search(lines[-1]))


def thinklog_stats(path):
    """(chunks, span_s, max_gap_s, p50_gap_s) from the server's send log."""
    try:
        rows = [l.split() for l in open(path).read().splitlines()
                if l and not l.startswith('#')]
    except (FileNotFoundError, OSError):
        return None
    ts = [float(r[1]) for r in rows if len(r) >= 2]
    if len(ts) < 2:
        return None
    gaps = sorted(ts[i + 1] - ts[i] for i in range(len(ts) - 1))
    return (len(ts), ts[-1] - ts[0], gaps[-1], gaps[len(gaps) // 2])


def main():
    if not os.path.exists(BIN):
        sys.exit('ABORT: %s missing (build first)' % BIN)
    sess = 'cpuprof-%d' % int(time.time())
    tmux('kill-session', '-t', sess)
    # The command MUST be one quoted arg -- tmux exec's unquoted
    # multi-arg commands directly (no shell).
    cmd = 'exec %s --config %s --session %s' % (BIN, CFG, sess)
    subprocess.run(['tmux', '-L', SOCK, 'new-session', '-d',
                    '-x', '80', '-y', '40', '-s', sess, cmd],
                   capture_output=True, text=True)
    pid = ''
    for _ in range(20):
        pid = tmux('display-message', '-p', '-t', sess,
                   '#{pane_pid}').strip()
        if pid:
            break
        time.sleep(0.25)
    if not pid:
        sys.exit('ABORT: session never came up. tmux ls: %s'
                 % tmux('ls').strip())
    try:
        comm = open('/proc/%s/comm' % pid).read().strip()
    except (FileNotFoundError, ProcessLookupError):
        sys.exit('ABORT: app died at startup (pane_pid=%s)' % pid)
    if 'nexus-agent' not in comm:
        sys.exit('ABORT: pane pid %s is %r, not the app' % (pid, comm))
    pid = int(pid)
    print('=== single-path CPU profile | session %s | pid %d | think=%s ==='
          % (sess, pid, 'shown' if SHOW_THINKING else 'collapsed'),
          flush=True)

    # Startup gate: wait for the app's READY banner. The model catalog
    # fetch takes ~20s; a prompt typed before the app is ready is
    # SWALLOWED (the first turn of the 2026-10-31 run sat 300s and
    # never submitted -- the prompt never reached the engine).
    t_ready = time.time()
    ready = False
    while time.time() - t_ready < READY_CAP_S:
        if READY_MARKER in pane_text(sess):
            ready = True
            break
        time.sleep(0.5)
    if not ready:
        sys.exit('ABORT: app never reached the ready banner in %ds '
                 '(the prompt would be swallowed)' % READY_CAP_S)
    time.sleep(2)  # let the ready banner settle so the capture is clean

    # Ctrl+T: show the reasoning BODY (the operator's usage mode). Without
    # it the profile measures the collapsed header, which hides the cost.
    # CPU_THINK=0 skips the toggle -- the A/B isolates the visible body.
    if SHOW_THINKING:
        tmux('send-keys', '-t', sess, 'C-t')
        time.sleep(1.5)

    pre = sample(pid, IDLE_S)
    if pre is None:
        sys.exit('ABORT: app died in idle-pre')
    print('  idle-pre : %5.1f%%' % pct(pre), flush=True)

    valid = []
    for turn in range(1, TURNS + 1):
        thinklog = '/tmp/cpu_think_%s_t%d.log' % (sess, turn)
        srv = start_server(thinklog)
        tmux('send-keys', '-t', sess, '-l', PROMPT)
        tmux('send-keys', '-t', sess, 'Enter')
        rows = []
        mid_done = False
        final_seen = False
        t_final = None
        t0 = time.time()
        while True:
            c0 = cpu_seconds(pid)
            w0 = time.time()
            time.sleep(1.0)
            c1 = cpu_seconds(pid)
            w1 = time.time()
            if c0 is None or c1 is None:
                print('  turn %d: PROCESS DIED mid-stream' % turn)
                break
            rows.append((c1 - c0, w1 - w0))
            text = pane_text(sess)
            if not mid_done and (w1 - t0) >= MID_AT:
                pane_save(sess, '/tmp/cpu_profile_%s_t%d-mid.txt'
                          % (sess, turn), text)
                mid_done = True
            if MARKER_FINAL in text:
                if t_final is None:
                    t_final = w1
                if not turn_busy(text):
                    final_seen = True
                    break
                if (w1 - t_final) > FINAL_GRACE_S:
                    # the turn is still busy long after the final text --
                    # accept it (the continuation finished or stalled)
                    final_seen = True
                    break
            if (w1 - t0) > TURN_CAP_S:
                break
        wall = time.time() - t0
        # The server dies only now: killing it earlier starved the engine's
        # in-turn continuation (the 2026-10-31 "curl=7" invalidation).
        stop_server(srv)
        settle = sample(pid, SETTLE_S)
        end_text = pane_text(sess)
        pane_save(sess, '/tmp/cpu_profile_%s_t%d-end.txt' % (sess, turn),
                  end_text)
        if settle is None:
            print('  turn %d: PROCESS DIED in settle' % turn)
            break
        mr = MARKER_REASON in end_text
        mf = MARKER_FINAL in end_text
        queued = MARKER_QUEUE in end_text
        mh = MARKER_HEADER in end_text
        # The reasoning proof reads the MID-STREAM capture: at the turn's
        # END the thinking block is PARKED (collapsed to a one-line "Thought"
        # summary), so the body text is gone by then -- the end capture can
        # never prove the body rendered. The mid capture is taken while the
        # body is still live.
        mid_text = ''
        try:
            with open('/tmp/cpu_profile_%s_t%d-mid.txt' % (sess, turn)) as f:
                mid_text = f.read()
        except (FileNotFoundError, OSError):
            pass
        mrm = MARKER_REASON in mid_text
        mhm = MARKER_HEADER in mid_text
        # The reasoning proof depends on the mode: the VISIBLE body shows
        # the payload text; the COLLAPSED header shows only the live header
        # (the body is hidden by design).
        reason_ok = mrm if SHOW_THINKING else (mhm or mh)
        peak = max((100.0 * r[0] / r[1] for r in rows), default=0.0)
        avg = pct(rows)
        if not final_seen:
            state = 'INVALID(turn never finished)'
        elif not (reason_ok and mf):
            state = 'INVALID(no render proof)'
        elif queued:
            state = 'INVALID(prompt was queued, not submitted)'
        else:
            state = 'VALID'
        st = thinklog_stats(thinklog)
        if st:
            print('  turn %d: wall %5.1fs | stream %5.1f%% avg, peak %5.1f%% | '
                  'settle %4.1f%% | rss %4dM | reason=%s final=%s | %s | '
                  'server: %d chunks span %5.1fs max-gap %4.2fs | '
                  's-by-s %s' % (
                      turn, wall, avg, peak, pct(settle), rss_mb(pid),
                      'Y' if mr else 'N', 'Y' if mf else 'N', state,
                      st[0], st[1], st[2],
                      ' '.join('%.0f' % (100.0 * r[0] / r[1]) for r in rows)),
                  flush=True)
        else:
            print('  turn %d: wall %5.1fs | stream %5.1f%% avg, peak %5.1f%% | '
                  'settle %4.1f%% | rss %4dM | reason=%s final=%s | %s | '
                  's-by-s %s' % (
                      turn, wall, avg, peak, pct(settle), rss_mb(pid),
                      'Y' if mr else 'N', 'Y' if mf else 'N', state,
                      ' '.join('%.0f' % (100.0 * r[0] / r[1]) for r in rows)),
                  flush=True)
        if state == 'VALID':
            valid.append(avg)

    post = sample(pid, IDLE_S)
    if post is None:
        print('  PROCESS DIED post-turn')
    else:
        print('  idle-post: %5.1f%%' % pct(post), flush=True)

    if valid:
        print('  SUMMARY: valid turns %d/%d | stream avg %.1f%% | '
              'peak-of-turns %.1f%%' % (
                  len(valid), TURNS, sum(valid) / len(valid), max(valid)),
              flush=True)
    else:
        print('  SUMMARY: NO VALID TURNS (render proof failed -- the numbers '
              'above are idle noise, not a rendering profile)', flush=True)
    tmux('kill-session', '-t', sess)
    print('CPU-PROFILE-DONE', flush=True)


if __name__ == '__main__':
    main()
