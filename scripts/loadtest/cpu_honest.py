#!/usr/bin/env python3
# Honest sustained-stream CPU profile for the three render paths:
#   OFF               -- stock widget-tree walk (upstream ScrollableVertical)
#   NEXUS_OFFSCREEN=1 -- widget tree painted into off_ + viewport blit
#   NEXUS_MBUF=1      -- TranscriptBuffer parts (spans-as-source) + window read
#
# Protocol (fixes the invalidated 2026-10-15 runs, see
# .superpowers/sdd/2026-10-14-messagebuffer-plan/progress.md):
#   1. Port 8078 + a TCP-connect PROOF before every turn -- the earlier runs
#      silently measured idle because another server held the port.
#   2. Per-SECOND /proc/<pid>/stat sampling DURING the stream -- sustained
#      numbers (utime+stime, all threads), not post-hoc idle deltas.
#   3. Drained pty byte counts per second = the stream-flow proof; the turn
#      also greps its drained bytes for the reasoning payload and the final
#      content marker so a path that skips rendering is not averaged in.
#   4. One app per path across all turns -- the transcript grows turn over
#      turn, which answers the O(N_rows) growth question honestly.
#   5. Idle windows before/after each path (the 250ms tick + event loop at
#      rest) -- the honest baseline the CPU audit needs.
# Manual harness; NOT part of ctest (tests stay pure-logic per AGENTS.md).
import fcntl
import os
import pty
import select
import socket
import struct
import subprocess
import sys
import termios
import time

PORT = 8078
BIN = './build/nexus-agent'
CFG = 'scripts/loadtest/config.cpu.json'
TURNS = 6
STREAM_S = 15.5   # thinklong: 500 deltas x 30ms + final envelope
SETTLE_S = 3.5
IDLE_S = 5.0
HZ = os.sysconf('SC_CLK_TCK')
PROMPT = b'stream a long reply now please'
MARKER_REASON = b'reasoning stream'
MARKER_FINAL = b'long think done'

PATHS = [
    ('OFF (stock widget-tree walk)', {}),
    ('NEXUS_OFFSCREEN=1 (offscreen blit)', {'NEXUS_OFFSCREEN': '1'}),
    ('NEXUS_MBUF=1 (parts path)', {'NEXUS_MBUF': '1'}),
]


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


def start_server():
    env = dict(os.environ)
    env['MODE'] = 'thinklong'
    env['PORT'] = str(PORT)
    log = open('/tmp/cpu_honest_srv.log', 'ab')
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


def cpu_seconds(pid):
    try:
        line = open('/proc/%d/stat' % pid).read()
        f = line[line.rindex(')') + 2:].split()
        return (int(f[11]) + int(f[12])) / HZ
    except (FileNotFoundError, ProcessLookupError, ValueError, IndexError):
        return None


def rss_kb(pid):
    try:
        line = open('/proc/%d/stat' % pid).read()
        f = line[line.rindex(')') + 2:].split()
        return int(f[21]) * (os.sysconf('SC_PAGE_SIZE') // 1024)
    except (FileNotFoundError, ProcessLookupError, ValueError, IndexError):
        return -1


class App:
    def __init__(self, env_extra):
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 80, 40, 0, 0))
        env = dict(os.environ)
        env['TERM'] = 'xterm-256color'
        env.update(env_extra)
        self.proc = subprocess.Popen([BIN, '--config', CFG], stdin=slave,
                                     stdout=slave, stderr=slave, env=env)
        os.close(slave)
        self.master = master

    def drain(self, seconds, sink=None):
        end = time.time() + seconds
        total = 0
        while time.time() < end:
            r, _, _ = select.select([self.master], [], [], 0.1)
            if r:
                try:
                    chunk = os.read(self.master, 1 << 20)
                except OSError:
                    return total
                total += len(chunk)
                if sink is not None:
                    sink.append(chunk)
        return total

    def cpu(self):
        return cpu_seconds(self.proc.pid)

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=2)


def sample(app, seconds, sink=None):
    """Per-second (cpu-seconds, wall-seconds, bytes) samples."""
    rows = []
    t0 = time.time()
    while time.time() - t0 < seconds:
        c0 = app.cpu()
        nbytes = app.drain(1.0, sink)
        c1 = app.cpu()
        if c0 is None or c1 is None:
            return None
        rows.append((c1 - c0, time.time() - t0, nbytes))
    return rows


def pct(rows):
    wall = sum(r[1] for r in rows)
    return 100.0 * sum(r[0] for r in rows) / wall if wall > 0 else 0.0


def run_path(label, env_extra):
    print('=== PATH: %s ===' % label, flush=True)
    app = App(env_extra)
    app.drain(2.0)
    pre = sample(app, IDLE_S)
    if pre is None:
        print('  PROCESS DIED in idle-pre'); app.stop(); return
    print('  idle-pre : %5.1f%%' % pct(pre), flush=True)
    for turn in range(1, TURNS + 1):
        srv = start_server()
        sink = []
        os.write(app.master, PROMPT + b'\r')
        stream = sample(app, STREAM_S, sink)
        if stream is None:
            print('  turn %d: PROCESS DIED mid-stream' % turn)
            srv.terminate(); srv.wait(timeout=2)
            break
        settle = sample(app, SETTLE_S, sink)
        srv.terminate()
        try:
            srv.wait(timeout=2)
        except subprocess.TimeoutExpired:
            srv.kill()
        if settle is None:
            print('  turn %d: PROCESS DIED in settle' % turn)
            break
        blob = b''.join(sink)
        sbytes = sum(r[2] for r in stream)
        peak = max((100.0 * r[0] / r[1] for r in stream), default=0.0)
        print('  turn %d: stream %5.1f%% avg, peak %5.1f%% | settle %4.1f%% | '
              'bytes %6.0fK rss %5dM | reasoning=%s final=%s | s-by-s %s' % (
                  turn, pct(stream), peak, pct(settle), sbytes / 1024.0,
                  rss_kb(app.proc.pid) // 1024,
                  'Y' if MARKER_REASON in blob else 'N',
                  'Y' if MARKER_FINAL in blob else 'N',
                  ' '.join('%.0f' % (100.0 * r[0] / r[1]) for r in stream)),
              flush=True)
    post = sample(app, IDLE_S)
    if post is None:
        print('  PROCESS DIED in idle-post')
    else:
        print('  idle-post: %5.1f%%' % pct(post), flush=True)
    app.stop()
    time.sleep(1.0)


def main():
    for label, env_extra in PATHS:
        run_path(label, env_extra)
    print('HONEST-PROFILE-DONE')


if __name__ == '__main__':
    main()
