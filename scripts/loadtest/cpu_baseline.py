#!/usr/bin/env python3
# Phase-0 CPU baseline: nexus-agent under thinklong, /proc-pinned sampling.
# Windows: idle (5s), three stream turns (15s thinklong each), settle (10s).
# Samples /proc/<pid>/stat utime+stime against wall time; reports per-window
# CPU% (user/sys split). The BEFORE table entry for the CPU offscreen plan.
# Manual harness, NOT part of ctest (tests stay pure-logic per AGENTS.md).
import os, pty, select, struct, subprocess, time, fcntl, termios

BIN = './build/nexus-agent'
CFG = 'scripts/loadtest/config.loadtest.json'

master, slave = pty.openpty()
fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 80, 0, 0))

env = dict(os.environ)
env['TERM'] = 'xterm-256color'
proc = subprocess.Popen([BIN, '--config', CFG], stdin=slave, stdout=slave,
                        stderr=slave, env=env, close_fds=True)
os.close(slave)

def read_drain(t):
    end = time.time() + t
    while time.time() < end:
        r, _, _ = select.select([master], [], [], 0.1)
        if r:
            try:
                os.read(master, 65536)
            except OSError:
                pass

def cpu_ticks(pid):
    try:
        line = open('/proc/%d/stat' % pid).read()
        rp = line.rindex(')')
        fields = line[rp+2:].split()
        utime, stime = int(fields[11]), int(fields[12])
        hz = os.sysconf('SC_CLK_TCK')
        return utime / hz, stime / hz
    except (FileNotFoundError, ProcessLookupError, ValueError, IndexError):
        return None

def sample_window(pid, label, seconds):
    a = cpu_ticks(pid)
    t0 = time.time()
    read_drain(seconds)
    b = cpu_ticks(pid)
    wall = time.time() - t0
    if not a or not b:
        print('%s: PROCESS DIED' % label)
        return
    u, s = b[0] - a[0], b[1] - a[1]
    if wall <= 0:
        wall = 0.001
    pct = 100.0 * (u + s) / wall
    print('%s: %.1f%%  (user %.1f%% sys %.1f%%, %.1fs wall)' % (label, pct, 100*u/wall, 100*s/wall, wall))

print('=== BASELINE (pre-offscreen, current render path) ===')
sample_window(proc.pid, 'idle-pre-submit', 5.0)
for turn in (1, 2, 3):
    os.write(master, ('stream a long reply now please' + chr(13)).encode())
    sample_window(proc.pid, 'stream-turn-%d' % turn, 16.0)
sample_window(proc.pid, 'settle-idle', 10.0)

proc.terminate()
try:
    proc.wait(timeout=3)
except subprocess.TimeoutExpired:
    proc.kill()
print('BASELINE-DONE')
