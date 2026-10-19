#!/usr/bin/env python3
# Phase-3 A/B: contiguous sustained windows with a GROWING transcript.
# One app per path across all windows (30s/60s/120s nominal); a FRESH
# thinklong server per turn (the once-per-process gate = one stream per
# server). Answers the O(N_rows) question: does per-frame cost climb with
# session length on either path? Prints both tables back-to-back.
# Manual harness, NOT part of ctest (tests stay pure-logic per AGENTS.md).
import os, pty, select, struct, subprocess, time, fcntl, termios

BIN = './build/nexus-agent'
CFG = 'scripts/loadtest/config.loadtest.json'

def start_server():
    env = dict(os.environ)
    env['MODE'] = 'thinklong'
    env['PORT'] = '8077'
    log = open('/tmp/p3_srv.log', 'ab')
    p = subprocess.Popen(['python3', 'scripts/loadtest/fake_sse_server.py'],
                         stdout=log, stderr=log, env=env)
    time.sleep(0.8)
    return p

def cpu_ticks(pid):
    try:
        line = open('/proc/%d/stat' % pid).read()
        rp = line.rindex(')')
        f = line[rp+2:].split()
        hz = os.sysconf('SC_CLK_TCK')
        return int(f[11]) / hz, int(f[12]) / hz
    except (FileNotFoundError, ProcessLookupError, ValueError, IndexError):
        return None

def run_path(label, offscreen):
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 80, 40, 0, 0))
    env = dict(os.environ)
    env['TERM'] = 'xterm-256color'
    if offscreen:
        env['NEXUS_OFFSCREEN'] = '1'
    proc = subprocess.Popen([BIN, '--config', CFG], stdin=slave,
                            stdout=slave, stderr=slave, env=env)
    os.close(slave)
    def drain(t):
        end = time.time() + t
        while time.time() < end:
            r, _, _ = select.select([master], [], [], 0.1)
            if r:
                try:
                    os.read(master, 65536)
                except OSError:
                    pass
    print('=== %s ===' % label)
    drain(2.0)
    for window, turns in (('win-30s', 2), ('win-60s', 4), ('win-120s', 8)):
        a = cpu_ticks(proc.pid)
        t0 = time.time()
        for _ in range(turns):
            srv = start_server()
            os.write(master, b'stream a long reply now please' + bytes([13]))
            drain(16.0)
            srv.terminate()
            try:
                srv.wait(timeout=2)
            except subprocess.TimeoutExpired:
                srv.kill()
        b = cpu_ticks(proc.pid)
        wall = time.time() - t0
        if not a or not b:
            print('%s: PROCESS DIED' % window)
            break
        u, s = b[0] - a[0], b[1] - a[1]
        if wall <= 0:
            wall = 0.001
        print('%s: %.1f%% (user %.1f sys %.1f, %.0fs wall)' %
              (window, 100.0 * (u + s) / wall, 100 * u / wall, 100 * s / wall, wall))
    proc.terminate()
    try:
        proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        proc.kill()

run_path('OFF (upstream render path)', False)
run_path('ON (NEXUS_OFFSCREEN=1)', True)
print('PHASE3-AB-DONE')
