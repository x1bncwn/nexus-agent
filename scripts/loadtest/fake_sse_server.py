#!/usr/bin/env python3
# Fake OpenAI-compatible server for nexus-agent load testing (manual
# harness, NOT part of ctest - tests stay pure-logic per AGENTS.md).
# Modes via env MODE or ?mode= query param (default: flood):
#   flood - ~200KB streamed reply, no inter-chunk delay (flush stress)
#   drip  - 50ms between chunks (idle behavior)
#   429   - always HTTP 429 (backoff-park path; Fix A verification)
#   ok    - small non-streaming completion (baseline)
#   stall - stream one reasoning delta then go SILENT (zombie-connection
#           repro: NIM LB idle-kill shape; verifies the LOW_SPEED_* guard
#           aborts + rotation recovers. Server holds the socket open —
#           NOT TCP_RST — exactly like a half-killed LB connection).
# Self-test: python3 fake_sse_server.py --self-test
import json
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(os.environ.get('PORT', '8077'))
MODEL = 'loadtest/fake'
_mcpcall_pass = 0
_selfcall_pass = 0
_dupe_pass = 0
_mixed_pass = 0
_toolslow_pass = 0
_thinklong_sent = False
_native_pass = 0  # nativetool mode: 0 = emit the tool round, 1 = prose final
_mix_pass = 0     # nativemix mode: 0 = the content+tool_calls mixed round, 1 = prose final
_collapsed_pass = 0  # collapsed mode: 0 = the bare flattened tool-call leak, 1 = prose final
_sublane_pass = 0   # sublane mode: the child's request counter (reasoning + tool + final)
_subbg_pass = {}    # subbg mode: PER-REQUESTER request counters
                     # ({"parent": n, "child": n}) — the old global
                     # counter handed the child's scripted tool call to
                     # the PARENT's follow-up request, so the child never
                     # ran a tool and its lane had no tool rows)
_subbg2_pass = {}   # subbg2 mode: the PARALLEL background children's
                     # per-requester counters ({"parent": n, "alpha": n,
                     # "beta": n}) — two concurrent lanes to navigate
_sublanenative_pass = {}  # sublanenative mode: the per-requester counters
                          # ({"parent": n, "child": n}) — the lane's 1:1
                          # parity proof (the long child reply ✓)
_dialect_pass = 0    # dialect mode: 0 = the .content-dialect envelope leak, 1 = prose final
_compact_pass = 0
_toolgate_pass = 0   # toolgate mode: the tool-round counter
_toolgate_summary = 0  # toolgate mode: the summarizer's counter
_steerwindow_pass = 0  # steerwindow mode: 0 = the sleep-4 tool round, 1 = prose final
_ordermix_pass = 0  # ordermix: 0 = message+tools round, 1 = reasoning round
_jobsnotice_pass = 0
_pass_lock = threading.Lock()  # M10: counters race under
                               # ThreadingHTTPServer otherwise
_length_pass = 0
_tool_pass = 0
_skillcall_pass = 0
_webcall_pass = 0
_jobcall_pass = 0
_badargs_pass = 0
_subcall_pass = 0
NL = chr(10)
CRLF = chr(13) + chr(10)


def envelope(text):
    return json.dumps({'messages': [{'message': text}], 'tool_calls': []})


def sse_chunk(content=None, finish=None, usage=None, reasoning=None,
              tool_calls=None):
    delta = {}
    if content is not None:
        delta['content'] = content
    if reasoning is not None:
        delta['reasoning_content'] = reasoning
    if tool_calls is not None:
        # OpenAI native tool_calls delta (the industry shape): the FIRST
        # fragment carries id + function.name; subsequent fragments append
        # to function.arguments by index.
        delta['tool_calls'] = tool_calls
    chunk = {'id': 'chatcmpl-loadtest', 'object': 'chat.completion.chunk',
             'created': int(time.time()), 'model': MODEL,
             'choices': [{'index': 0, 'delta': delta,
                          'finish_reason': finish}]}
    if usage is not None:
        chunk['usage'] = usage
    return 'data: ' + json.dumps(chunk) + NL + NL


def usage_payload(raw_body=b''):
    # Default: the canned shape (existing mode pins depend on it). With a
    # raw body: HONEST measurement — prompt_tokens proportional to the
    # request (bytes/4, the same estimate the client plans with) so
    # gauge-driven harnesses see real occupancy movement.
    n = max(1, len(raw_body) // 4) if raw_body else 1200
    return {'prompt_tokens': n, 'completion_tokens': 300,
            'total_tokens': n + 300,
            'prompt_tokens_details': {'cached_tokens': 0}}


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, fmt, *args):
        # Server-side request log (with flush) so E2E harnesses can watch
        # connections arrive in real time (tail -f the nohup log). Default
        # off to keep self-test output clean: LOG_REQ=1 enables.
        if os.environ.get('LOG_REQ'):
            try:
                print('%s [%s] %s' % (time.strftime('%H:%M:%S'),
                                      self.address_string(), fmt % args),
                      flush=True)
            except Exception:
                pass

    def _mode(self):
        if 'mode=' in self.path:
            return self.path.split('mode=')[1].split('&')[0]
        return os.environ.get('MODE', 'flood')

    def _send(self, data):
        self.wfile.write(('%x' % len(data)).encode() + CRLF.encode()
                         + data + CRLF.encode())

    def do_POST(self):
        mode = self._mode()
        if mode == '429':
            # DRAIN the request body BEFORE replying: the connection is
            # keep-alive (HTTP/1.1), and an unread body makes the NEXT
            # request on this socket parse as "Bad request syntax" — the
            # client then sees a self-inflicted 400 instead of the 429
            # storm this mode exists to simulate.
            length = int(self.headers.get('Content-Length', '0'))
            if length:
                self.rfile.read(length)
            body = json.dumps({'error': {
                'message': 'rate limited (loadtest)',
                'type': 'rate_limit_error'}}).encode()
            self.send_response(429)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Retry-After', '1')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        length = int(self.headers.get('Content-Length', '0'))
        raw = self.rfile.read(length) if length else b''
        self._raw_req = raw  # per-request stash for mode=skillcall's assert
        # DUMP_REQ=<path> mirrors each request body to <path>N.json — lets
        # tests assert what the app actually SENT (system prompt contents,
        # tools array) without a packet capture.
        dump_dir = os.environ.get('DUMP_REQ')
        if dump_dir:
            global _dump_count
            try:
                globals()['_dump_count'] = globals().get('_dump_count', 0) + 1
                os.makedirs(dump_dir, exist_ok=True)
                with open(os.path.join(dump_dir, '%03d.json' % globals()['_dump_count']), 'wb') as df:
                    df.write(raw)
            except OSError:
                pass
        try:
            want_stream = bool(json.loads(raw).get('stream'))
        except ValueError:
            want_stream = False
        mode = self._mode()
        # compact: EVERY request gets prose — streaming AND the
        # non-streaming one-shots (the compaction summarizer's generateRaw
        # sends stream:false; the ok-branch below used to swallow those
        # and hand the summarizer canned JSON).
        if mode == 'compact' and not want_stream:
            global _compact_pass
            _compact_pass += 1
            body = ('Compaction harness summary %d: a durable prose '
                    'checkpoint of the session so the next request can '
                    'build on this established background — the deploy '
                    'window is Friday, the merge freeze holds, and every '
                    'open thread carries forward without restating the '
                    'context behind it.' % _compact_pass) * 2
            payload = json.dumps({
                'id': 'chatcmpl-loadtest',
                'object': 'chat.completion',
                'created': int(time.time()),
                'model': MODEL,
                'choices': [{'index': 0,
                             'message': {'role': 'assistant',
                                         'content': body},
                             'finish_reason': 'stop'}],
                'usage': usage_payload()}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return
        if mode == 'toolgate':
            # THE MID-TURN COMPACTION GATE (2026-11-11): the main turn
            # returns a native tool call with a FAT argument (the context
            # grows by the echo of the call), so the ceiling is crossed
            # INSIDE one turn — the gate has to fire between two requests
            # of the SAME turn. The summarizer's request carries no tools
            # and is not streamed: it gets prose, so the checkpoint
            # records a sane summary instead of a tool-call envelope.
            if not want_stream:
                global _toolgate_summary
                with _pass_lock:
                    _toolgate_summary += 1
                    which_summary = _toolgate_summary
                body = ('Compaction harness summary %d: a durable prose '
                        'checkpoint of the session — the deploy window is '
                        'Friday, the merge freeze holds, and every open '
                        'thread carries forward without restating the '
                        'context behind it.' % which_summary)
                payload = json.dumps({
                    'id': 'chatcmpl-loadtest',
                    'object': 'chat.completion',
                    'created': int(time.time()),
                    'model': MODEL,
                    'choices': [{'index': 0,
                                 'message': {'role': 'assistant',
                                             'content': body},
                                 'finish_reason': 'stop'}],
                    'usage': usage_payload(self._raw_req)}).encode()
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
                return
            global _toolgate_pass
            with _pass_lock:
                which = _toolgate_pass
                _toolgate_pass += 1
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                if which < 6:
                    args = json.dumps({'thought': 'gate %d ' % which +
                                       'x' * 8000})
                    self._send(sse_chunk(tool_calls=[
                        {'index': 0, 'id': 'call_gate', 'type': 'function',
                         'function': {'name': 'think',
                                      'arguments': args}}]).encode())
                    self._send(sse_chunk(finish='tool_calls',
                                         usage=usage_payload(self._raw_req)).encode())
                else:
                    body = ('Gate round complete — the compaction fired '
                            'inside the turn and the reply is prose.')
                    self._send(sse_chunk(content='').encode())
                    for i in range(0, len(body), 24):
                        self._send(sse_chunk(content=body[i:i+24]).encode())
                        time.sleep(0.01)
                    self._send(sse_chunk(finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'ok' or not want_stream:
            payload = json.dumps({
                'id': 'chatcmpl-loadtest',
                'object': 'chat.completion',
                'created': int(time.time()),
                'model': MODEL,
                'choices': [{'index': 0,
                             'message': {'role': 'assistant',
                                         'content': envelope('loadtest ok')},
                             'finish_reason': 'stop'}],
                'usage': usage_payload()}).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return
        mode = self._mode()
        if mode == 'length':
            # finish_reason="length" auto-continuation test: the FIRST
            # request streams half an envelope and reports length; the
            # SECOND (the engine's continuation nudge) streams the rest and
            # reports stop. Exercises the join-then-validate path.
            global _length_pass
            first = (_length_pass == 0)
            _length_pass += 1
            part_a = '{"messages": [{"message": "Part one of the'
            part_b = ' reply, continued after the token-limit cut."}], "tool_calls": []}'
            payload = (part_a if first else part_b)
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = payload[:-frag], payload[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                    time.sleep(0.03)
                # NIM terminal shape: last fragment + finish_reason together.
                self._send(sse_chunk(content=tailfrag,
                                     finish=('length' if first else 'stop'),
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'sublanelong':
            # The CHILD's lane with a LONG stream (2026-11-14): the CPU
            # measurement rig ✓ — the lane's live paragraphs re-render the
            # whole accumulated text ✓, so a long child stream is the
            # O(n^2) probe ✓ (the operator's live report: two subagents →
            # 45%+ CPU and a hung UI ✓).
            import textwrap as _tw
            global _sublane_pass
            which = _sublane_pass
            _sublane_pass += 1
            if which == 0:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_lane', 'name': 'shell',
                         'arguments': json.dumps(
                             {'bin': 'sh',
                              'args': ['-c', 'echo sublane-tool-ok']})}
                    ]})
            else:
                paras = []
                for i in range(60):
                    paras.append(_tw.wrap(
                        'Child lane section %d: prose that wraps at word '
                        'boundaries and covers several viewport heights so '
                        'the lane has something to scroll and the live '
                        'render has something to measure.' % i, 72))
                call = envelope('CHILD-HEAD-LONG\n\n' + '\n\n'.join(paras) +
                                '\n\nCHILD-TAIL-LONG-END')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                for i in range(0, len(call), 24):
                    self._send(sse_chunk(content=call[i:i + 24]).encode())
                    time.sleep(0.001)
                self._send(sse_chunk(content='', finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'sublane':
            # Subagent child-event lane (2026-10-26 plan, Task 1): the
            # CHILD's requests (manual transport — the harness parent
            # config has no send_native_tools) stream REASONING deltas
            # before each envelope: round 0 = a shell tool-call envelope
            # (fast echo), round 1 = the final reply. Gives the ChildEvent
            # sink the full Reason -> ToolStart/ToolEnd -> Reason ->
            # Settled sequence.
            which = _sublane_pass
            _sublane_pass += 1
            reason = ('planning the lane work, round %d: decide the '
                      'tool, then wrap up' % which)
            if which == 0:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_lane', 'name': 'shell',
                         'arguments': json.dumps(
                             {'bin': 'sh',
                              'args': ['-c', 'echo sublane-tool-ok']})}
                    ]})
            else:
                call = envelope('sublane child reply')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                for i in range(0, len(reason), 24):
                    self._send(sse_chunk(
                        reasoning=reason[i:i + 24]).encode())
                    time.sleep(0.01)
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'subbg':
            # BACKGROUND subagent (the 2026-10-26 plan, Task 3/4): the
            # parent's FIRST request calls the subagent tool with
            # background:true — the call returns immediately and the child
            # keeps working (the registry drives it). The child's own
            # requests stream REASONING + a tool round + a final, so the
            # child's lane has content to navigate into; the parent's
            # post-settle request answers plainly.
            global _subbg_pass
            # PER-REQUESTER scripting: the child's request carries its own
            # prompt text, so the child's scripted rounds (the tool call +
            # the final) stay with the child. The parent keeps its own
            # counter (the launch call, then the settle replies).
            # The parent's follow-up request carries the child's prompt
            # TEXT in its history (the subagent call's arguments), so the
            # child's own prompt alone does not identify the child — the
            # harness's parent prompt is the discriminator.
            is_child = (b'do the background work' in raw and
                        b'launch a background child' not in raw)
            key = 'child' if is_child else 'parent'
            which = _subbg_pass.get(key, 0)
            _subbg_pass[key] = which + 1
            reason = ('background child reasoning, round %d: decide the '
                      'tool, then wrap up' % which)
            if is_child:
                if which == 0:
                    call = json.dumps({
                        'messages': [],
                        'tool_calls': [
                            {'id': 'call_lane_bg', 'name': 'shell',
                             'arguments': json.dumps(
                                 {'bin': 'sh',
                                  'args': ['-c', 'echo subbg-tool-ok']})}
                        ]})
                else:
                    call = envelope('background child reply')
            else:
                if which == 0:
                    call = json.dumps({
                        'messages': [],
                        'tool_calls': [
                            {'id': 'call_subbg', 'name': 'subagent',
                             'arguments': json.dumps(
                                 {'description': 'bg lane',
                                  'prompt': 'do the background work',
                                  'background': True})}
                        ]})
                else:
                    call = envelope('parent saw the background child settle')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                for i in range(0, len(reason), 24):
                    self._send(sse_chunk(
                        reasoning=reason[i:i + 24]).encode())
                    time.sleep(0.01)
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'subbg2':
            # PARALLEL background children (the 2026-10-30 nav verification):
            # the parent's FIRST request calls the subagent tool TWICE in
            # one envelope (background:true, two descriptions) — the engine
            # groups the same-round calls into ONE runBackground (the P3
            # grouping path), so BOTH children run CONCURRENTLY and the UI
            # has TWO lanes to navigate (the ctrl+x tree, the per-lane
            # focus, the per-lane content).
            #
            # PER-REQUESTER scripting: each child's request carries ITS OWN
            # prompt text; the parent's requests carry the launch prompt
            # (and the echoed tool-call arguments), so the launch prompt is
            # the discriminator (the same rule as the subbg mode).
            global _subbg2_pass
            if b'launch two background children' in raw:
                key = 'parent'
            elif b'do the alpha work' in raw:
                key = 'alpha'
            elif b'do the beta work' in raw:
                key = 'beta'
            else:
                key = 'unknown'
            which = _subbg2_pass.get(key, 0)
            _subbg2_pass[key] = which + 1
            delay = 0.01
            if key == 'parent':
                reason = ('parent reasoning, round %d: launch the children'
                          % which)
                if which == 0:
                    call = json.dumps({
                        'messages': [],
                        'tool_calls': [
                            {'id': 'call_subbg_alpha', 'name': 'subagent',
                             'arguments': json.dumps(
                                 {'description': 'alpha',
                                  'prompt': 'do the alpha work',
                                  'background': True})},
                            {'id': 'call_subbg_beta', 'name': 'subagent',
                             'arguments': json.dumps(
                                 {'description': 'beta',
                                  'prompt': 'do the beta work',
                                  'background': True})}
                        ]})
                else:
                    call = envelope('parent saw the background children settle')
            elif key in ('alpha', 'beta'):
                if which == 0:
                    # The tool round streams FAST: the lane's tool row must
                    # exist BEFORE the operator navigates into it.
                    reason = ('%s child reasoning, round 0: decide the tool'
                              % key)
                    delay = 0.05
                    call = json.dumps({
                        'messages': [],
                        'tool_calls': [
                            {'id': 'call_lane_' + key, 'name': 'shell',
                             'arguments': json.dumps(
                                 {'bin': 'sh',
                                  'args': ['-c', 'echo %s-tool-ok' % key]})}
                        ]})
                else:
                    # The final round streams SLOWLY: the child stays LIVE
                    # (unsettled) through the whole navigation sequence — a
                    # child that settles mid-navigation REORDERS the nav
                    # tree (live first, settled after) and the lane order
                    # flips under the operator's cursor.
                    reason = ('%s child reasoning, round %d: decide the '
                              'tool, then wrap up %s' %
                              (key, which, '- work the steps' * 30))
                    delay = 0.8
                    call = envelope('%s child reply' % key)
            else:
                reason = 'unknown requester reasoning'
                call = envelope('unknown requester reply')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                for i in range(0, len(reason), 24):
                    self._send(sse_chunk(
                        reasoning=reason[i:i + 24]).encode())
                    time.sleep(delay)
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'sublanenative':
            # THE LANE'S 1:1 PARITY PROOF (2026-11-19): the child's lane
            # renders EXACTLY like the parent ✓ — the parent NEVER shows the
            # "…[earlier text hidden]" marker ✓ (the live window's marker ✓).
            # This mode streams a CHILD reply that EXCEEDS the window's caps
            # (60 lines / 16 KiB ✓) so the BEFORE build shows the marker ✓
            # and the AFTER build shows the FULL body ✓.
            #
            # NATIVE transport (config.native.json ✓ — send_native_tools ✓):
            # the child's reply is PROSE ✓ — the manual envelope's raw shape
            # is SUPPRESSED by childSettledBody ✓ (the lane would have
            # nothing to compare ✓).
            #
            # PER-REQUESTER scripting (the subbg rule ✓): the PARENT's
            # request carries the launch prompt ✓ — that is the
            # discriminator ✓ (the child inherits only the history up to the
            # last COMPLETE turn ✓, so the child's request never carries the
            # launch prompt ✓).
            global _sublanenative_pass
            if b'launch a native child' in raw:
                key = 'parent'
            elif b'do the native child work' in raw:
                key = 'child'
            elif b'do the background child work' in raw:
                key = 'bgchild'
            else:
                key = 'unknown'
            with _pass_lock:
                which = _sublanenative_pass.get(key, 0)
                _sublanenative_pass[key] = which + 1
            # THE LANE-VIEW RIG'S DISTINCT USAGE (2026-11-20): each CHILD
            # reports a DIFFERENT occupancy than the parent (45000 / 60000
            # prompt tokens vs the parent's honest bytes/4 estimate ~17K), so
            # the live gauge proof is UNAMBIGUOUS: a focused lane must read
            # ITS own number ("45K/128K 35%" / "60K/128K 46%") while the
            # main reads the parent's number. The number is a rig constant,
            # not a measurement (the fake server's usage is an estimate
            # anyway).
            def lane_usage(raw_body, requester):
                if requester == 'child':
                    return {'prompt_tokens': 45000, 'completion_tokens': 600,
                            'total_tokens': 45600,
                            'prompt_tokens_details': {'cached_tokens': 0}}
                if requester == 'bgchild':
                    return {'prompt_tokens': 60000, 'completion_tokens': 900,
                            'total_tokens': 60900,
                            'prompt_tokens_details': {'cached_tokens': 0}}
                return usage_payload(raw_body)
            # THE LONG CHILD REPLY ✓ — 120 SHORT lines (one screen row each ✓
            # so the window's cut head is VISIBLE in a tall pane ✓) over the
            # window's LINE cap (60 ✓); the byte cap (16 KiB ✓) stays out of
            # the way ✓ (the short lines keep the body under it ✓).
            reply_lines = []
            for i in range(120):
                reply_lines.append('Child parity line %03d: full body, no cut'
                                   % i)
            long_reply = ('\n'.join(reply_lines) +
                          '\nCHILD-PARITY-TAIL-END')
            tool_calls = None
            prose = None
            reason = None
            if key == 'parent':
                if which == 0:
                    # THE PARENT'S THOUGHT (the 2026-11-20 lane-view rig):
                    # a titled reasoning block BEFORE the tool call, so the
                    # MAIN parks a "∴ + Thought: <title>" row too (the
                    # /thinking master must flip the main's blocks AND the
                    # lane's).
                    reason = ('**Parent thought**\n\nThe parent decides to '
                              'launch a native child lane and then waits '
                              'for the child to settle.')
                    # TWO CHILDREN IN ONE ROUND (the lane-view rig): a
                    # FOREGROUND child ✓ (the parent's turn waits for it ✓)
                    # and a BACKGROUND child ✓ (the call returns at once ✓
                    # → the parent's turn ENDS while the child still works ✓
                    # → the lane's SPINNER must keep spinning ✓ — the live
                    # report's case ✓).
                    tool_calls = [
                        ('call_subnative', 'subagent',
                         json.dumps({'description': 'native lane',
                                     'prompt': 'do the native child work'})),
                        ('call_subbg', 'subagent',
                         json.dumps({'description': 'background lane',
                                     'prompt': 'do the background child work',
                                     'background': True})),
                    ]
                else:
                    prose = 'parent saw the native child settle'
            elif key in ('child', 'bgchild'):
                label = 'Lane thought' if key == 'child' else 'BG thought'
                label2 = 'Lane thought 2' if key == 'child' else 'BG thought 2'
                tag = 'the foreground child' if key == 'child' else \
                    'the background child'
                if which == 0:
                    # THE CHILD'S FIRST ROUND: a titled thought + a NATIVE
                    # tool call (the lane-view rig): the lane gets its own
                    # parked thought row (the per-block disclosure proof)
                    # and its own tool row + result (the click-to-expand
                    # proof).
                    reason = ('**%s**\n\n%s thinks inside its lane: it runs '
                              'one shell command, then streams the long '
                              'parity body.' % (label, tag))
                    tool_calls = [
                        ('call_lanetool', 'shell',
                         json.dumps({'bin': 'echo',
                                     'args': ['lane-tool-ok']})),
                    ]
                else:
                    # THE CHILD'S SECOND ROUND: a second thought + the long
                    # body (the lane's SECOND parked row — the two blocks
                    # must toggle INDEPENDENTLY).
                    reason = ('**%s**\n\n%s now streams the long body so the '
                              'lane scrolls and pins exactly.'
                              % (label2, tag))
                    prose = long_reply
            else:
                prose = 'unknown requester reply'
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                # THE THINKING FIRST (the lane-view rig): the reasoning
                # deltas precede the tool call / the prose, so the app
                # opens a live thinking block and parks it at the segment
                # boundary (the tool boundary for the first round, the
                # turn end for the second).
                if reason is not None:
                    for i in range(0, len(reason), 24):
                        self._send(sse_chunk(
                            reasoning=reason[i:i + 24]).encode())
                        time.sleep(0.05)
                if tool_calls is not None:
                    # THE TOOL-CALL DELTAS (the native shape): the FIRST
                    # fragment of each call carries its id + name ✓; every
                    # call gets its own index ✓ (the engine groups the
                    # same-round calls into ONE parallel run ✓).
                    for idx, (call_id, name, args) in enumerate(tool_calls):
                        self._send(sse_chunk(tool_calls=[
                            {'index': idx, 'id': call_id, 'type': 'function',
                             'function': {'name': name,
                                          'arguments': args}}]).encode())
                    self._send(sse_chunk(finish='tool_calls',
                                         usage=lane_usage(
                                             self._raw_req, key)).encode())
                else:
                    self._send(sse_chunk(content='').encode())
                    frag = 24
                    for i in range(0, len(prose), frag):
                        self._send(sse_chunk(
                            content=prose[i:i + frag]).encode())
                        # SLOW on purpose ✓ — the child stays LIVE ✓ while the
                        # operator navigates into the lane ✓ and captures it ✓.
                        time.sleep(0.25)
                    self._send(sse_chunk(content='', finish='stop',
                                         usage=lane_usage(
                                             self._raw_req, key)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'subcall':
            # Subagent fork live check (plans/2026-09-22 #6): pass 0 -> the
            # model calls the subagent tool; the child's own request also
            # lands here (pass 1) and gets a plain reply; the parent's
            # post-tool request (pass 2) must carry the child's result
            # (assertable via DUMP_REQ: "Subagent '<d>' completed").
            global _subcall_pass
            which = _subcall_pass
            _subcall_pass += 1
            if which == 0:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_sub', 'name': 'subagent',
                         'arguments': json.dumps({'description': 'research',
                                                  'prompt': 'go research'})}
                    ]})
            else:
                call = envelope('child reply %d' % which)
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'compact':
            # Compaction e2e (2026-10-25, the memory-system fixes plan):
            # every request replies with PROSE (native transport + the
            # tiny window in config.compact.json) — the auto trigger fires
            # at request-build and the summarizer call ALSO gets a usable
            # prose summary (>= 32 non-space chars, letter-first, no
            # JSON), so the checkpoint records and the next request ships
            # [checkpoint + tail]. (_compact_pass is declared global at the
            # non-stream branch above — one declaration per function.)
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                _compact_pass += 1
                body = ('Compaction harness reply %d: the session continues '
                        'with decisions noted — the deploy window is '
                        'Friday, the merge freeze holds until then, and '
                        'the summary must carry who said what plus every '
                        'open thread so the next request can build on '
                        'this established background without restating '
                        'any of it. ' % _compact_pass) * 3
                self._send(sse_chunk(content='').encode())
                frag = 40
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i+frag]).encode())
                    time.sleep(0.01)
                self._send(sse_chunk(finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'steerwindow':
            # Pending-steer hoist pin (2026-10-24, live ordering report):
            # pass 0 = a native tool call running `sleep 4` — a 4-second
            # window to steer mid-tool. The tool END row (painted AFTER
            # the steer marker) must hoist ABOVE the marker (nothing
            # beneath an active steer turn) and hug its call row; pass 1
            # = clean prose so the post-drain round recovers.
            global _steerwindow_pass
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                if _steerwindow_pass == 0:
                    _steerwindow_pass = 1
                    args = json.dumps({
                        'bin': 'sh',
                        'args': ['-c', 'sleep 4; echo steer-window-done']})
                    self._send(sse_chunk(tool_calls=[
                        {'index': 0, 'id': 'call_sw1', 'type': 'function',
                         'function': {'name': 'shell',
                                      'arguments': args}}]).encode())
                    self._send(sse_chunk(finish='tool_calls',
                                         usage=usage_payload(self._raw_req)).encode())
                else:
                    body = ('Steer window round complete — this prose is '
                            'the final reply.')
                    self._send(sse_chunk(content='').encode())
                    for i in range(0, len(body), 24):
                        self._send(sse_chunk(content=body[i:i+24]).encode())
                        time.sleep(0.01)
                    self._send(sse_chunk(finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'dialect':
            # Empty-msg dialect pin (2026-10-23, live 2026-10-22 13:38):
            # pass 0 streams a manual-envelope-shaped reply whose
            # messages use the .content dialect (not .message) plus a
            # tool call — in a NATIVE session every .message reads empty
            # so the classifier fires empty_msg. The nudge must teach
            # the NATIVE mechanism (never the manual envelope shape);
            # pass 1 is clean prose so the turn recovers. Verify via the
            # server's LOG_REQ request log: the outbound nudge must say
            # "Do NOT write tool calls as text", NOT "Your previous
            # envelope parsed but every messages[].message".
            global _dialect_pass
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                if _dialect_pass == 0:
                    _dialect_pass = 1
                    call = json.dumps({
                        'messages': [{'content': 'dialect leak round'}],
                        'tool_calls': [
                            {'id': 'call_d1', 'name': 'shell',
                             'arguments': json.dumps(
                                 {'bin': 'echo', 'args': ['dialect']})}]})
                    self._send(sse_chunk(content='').encode())
                    frag = 64
                    body, tailfrag = call[:-frag], call[-frag:]
                    for i in range(0, len(body), frag):
                        self._send(sse_chunk(content=body[i:i+frag]).encode())
                    self._send(sse_chunk(content=tailfrag, finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                else:
                    body = ('Dialect round complete — this prose is the '
                            'final reply.')
                    self._send(sse_chunk(content='').encode())
                    for i in range(0, len(body), 24):
                        self._send(sse_chunk(content=body[i:i+24]).encode())
                        time.sleep(0.01)
                    self._send(sse_chunk(finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'collapsed':
            # Collapsed tool-call leak pin (2026-10-23; the live 2026-10-24
            # shape): pass 0 streams ONLY the tool's arguments object —
            # {"bin":...,"args":...,"background":true}, no envelope keys,
            # no id/type entry keys. The native final gate must reject it
            # (nudge), never paint it as the reply; pass 1 is clean prose
            # so the turn recovers.
            global _collapsed_pass
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                if _collapsed_pass == 0:
                    _collapsed_pass = 1
                    leak = json.dumps({
                        'bin': 'sh',
                        'args': ['-c', 'cmake --build build --clean-first '
                                      '--target tests && cmake --build '
                                      'build && ctest --test-dir build '
                                      '--output-on-failure'],
                        'background': True})
                    self._send(sse_chunk(content='').encode())
                    frag = 48
                    for i in range(0, len(leak), frag):
                        self._send(sse_chunk(content=leak[i:i+frag]).encode())
                        time.sleep(0.01)
                    self._send(sse_chunk(finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                else:
                    body = ('Collapsed round complete — the leak was '
                            'nudged and this prose is the final reply.')
                    self._send(sse_chunk(content='').encode())
                    for i in range(0, len(body), 24):
                        self._send(sse_chunk(content=body[i:i+24]).encode())
                        time.sleep(0.01)
                    self._send(sse_chunk(finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'ordermix':
            # Live-order regression pin (2026-10-12): replicates the
            # operator's turn — pass 0 streams a MESSAGE + two fast tool
            # calls; pass 1 streams LONG reasoning (~8s drip) then a
            # final message. The live UI must paint the reasoning block
            # BELOW the pass-0 rows (tool rows + reply row) the whole
            # time; the settled order equals the live order.
            global _ordermix_pass
            with _pass_lock:
                which = _ordermix_pass
                _ordermix_pass += 1
            if which == 0:
                call = json.dumps({
                    'messages': [{'message':
                                  'Round one message: the reply row that '
                                  'must stay ABOVE the reasoning block.'}],
                    'tool_calls': [
                        {'id': 'c1', 'name': 'think',
                         'arguments': json.dumps({'thought': 'one'})},
                        {'id': 'c2', 'name': 'think',
                         'arguments': json.dumps({'thought': 'two'})}]})
            else:
                paras = []
                for i in range(30):
                    paras.append('Order-block %d of the long second-round '
                                 'reasoning stream, enough words to wrap a '
                                 'few rows at the pane width so the block '
                                 'is tall and its position is obvious '
                                 'against the rows above it.' % i)
                call = envelope('\n\n'.join(paras) +
                                '\n\nRound two final message.')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                if which == 1:
                    # OVERLAP is the bug condition (operator's live GLM
                    # turns interleave reasoning AND content deltas in one
                    # stream): reasoning keeps dripping WHILE the content
                    # envelope streams beneath/around it.
                    body, tailfrag = call[:-frag], call[-frag:]
                    for i in range(0, len(body), frag):
                        self._send(sse_chunk(content=body[i:i + frag]).encode())
                        if i % (frag * 4) == 0:
                            self._send(sse_chunk(
                                reasoning='Overlap reasoning %d keeps '
                                          'dripping while the reply '
                                          'content streams, growing the '
                                          'active thinking block under '
                                          'live-turn conditions.\n\n' % i
                            ).encode())
                        time.sleep(0.03)
                    self._send(sse_chunk(content=tailfrag, finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                    self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
                    return
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                    time.sleep(0.01)
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'longreply':
            # Reply-tail rendering pin (2026-10-12): a long PROSE reply
            # (word-wrappable lines, not an unbroken token) with marked
            # head/tail. The measure/paint width class the reply-row
            # height depends on: a gutter-hosted body measured one width
            # but painted narrower accumulates extra wrapped lines the
            # height never counted — the tail clipped invisibly (the
            # operator's "+ NAVIGATOR" report; log had the full envelope).
            import textwrap as _tw
            paras = []
            for i in range(24):
                body = (
                    'Section %d of the long-reply regression body. It is '
                    'ordinary prose with words that wrap at word '
                    'boundaries, long enough to cover several viewport '
                    'heights when rendered, so any mismatch between the '
                    'measured row height and the painted wrap shows up '
                    'as missing tail rows rather than a subtle shift.' % i)
                paras.append('\n\n'.join(_tw.wrap(body, 72)))
            call = envelope('HEAD-LONGREPLY\n\n' + '\n\n'.join(paras) +
                            '\n\nTAIL-LONGREPLY-END')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                    time.sleep(0.01)
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'bigreply':
            # Output-surfacing bound pin: a single ~100KB envelope reply.
            big = 'B' * 100000
            call = json.dumps({
                'messages': [{'message': 'HEAD-' + big + '-TAIL'}],
                'tool_calls': []})
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 4096
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'emptyreply':
            # Empty-output guard pin: a well-formed envelope with an
            # EMPTY message text.
            call = json.dumps({
                'messages': [{'message': ''}], 'tool_calls': []})
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 32
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'exact64k':
            # Boundary pin: EXACTLY 65536 bytes of reply — not truncated.
            fill = 'E' * (65536 - len('EXACT-H-') - len('-EXACT-T'))
            call = json.dumps({
                'messages': [{'message': 'EXACT-H-' + fill + '-EXACT-T'}],
                'tool_calls': []})
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 4096
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'toolslow':
            # P3 mid-wave-cancel pin: tool-calls envelope on pass 0 (child
            # emits tool events), then a 2s-held final reply — the flip
            # fires mid-tool, the child stays live long enough to abort.
            global _toolslow_pass
            with _pass_lock:
                which = _toolslow_pass
                _toolslow_pass += 1
            if which == 0:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_ts', 'name': 'think',
                         'arguments': json.dumps({'thought': 'x'})}
                    ]})
            else:
                time.sleep(2)
                call = envelope('toolslow final %d' % which)
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'mixedcall':
            # P3 grouping: pass 0 -> ONE envelope with [think, subagent A,
            # subagent B]; pass 1 -> final. Child subagent requests land
            # as later passes and get plain final envelopes.
            global _mixed_pass
            with _pass_lock:
                which = _mixed_pass
                _mixed_pass += 1
            if which >= 1:  # child subagent requests (pass 0 is the parent)
                stampf = os.environ.get('SUBLIME_STAMPS', '/tmp/opencode/mixed.stamps')
                with open(stampf, 'a') as f:
                    f.write('%.3f\n' % time.time())
                # 2s server-side hold: makes grouped-vs-sequential
                # unambiguous (serial plugin-path execution would space the
                # two child arrivals by >= 2s; the grouped wave overlaps).
                time.sleep(2)
            if which == 0:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_think', 'name': 'think',
                         'arguments': json.dumps({'thought': 'x'})},
                        {'id': 'call_sa', 'name': 'subagent',
                         'arguments': json.dumps({'description': 'child A',
                                                  'prompt': 'do A'})},
                        {'id': 'call_sb', 'name': 'subagent',
                         'arguments': json.dumps({'description': 'child B',
                                                  'prompt': 'do B'})}
                    ]})
            else:
                call = envelope('Done mixed %d' % which)
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'subparallel':
            # P3 overlap proof: stamp EVERY request arrival to
            # $SUBLIME_STAMPS (append "ts_requestid") then sleep 2s so
            # serialized vs concurrent arrival is unambiguous.
            stamp = os.environ.get('SUBLIME_STAMPS', '/tmp/opencode/subp.stamps')
            with open(stamp, 'a') as f:
                f.write('%.3f\n' % time.time())
            time.sleep(2)
            call = envelope('subchild reply')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'nativemix':
            # REPRO MODE (2026-10-17 live crash): a content+tool_calls
            # MIXED turn — prose deltas, then native tool_calls fragments
            # (id+name first, arguments split as a continuation), then a
            # prose final. The live session died with a jsoncpp
            # "requires objectValue" throw on exactly this mix.
            global _mix_pass
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                if _mix_pass == 0:
                    _mix_pass = 1
                    body = ('21 of 22 passed; the run hit the tool cap while '
                            'the final suite was still executing. Re-running '
                            'that one suite in the background:')
                    for i in range(0, len(body), 30):
                        self._send(sse_chunk(content=body[i:i + 30]).encode())
                        time.sleep(0.01)
                    args1 = ('{"bin":"sh","args":["-c","cd /home/x1bncwn'
                             '/claude/nexus-agent && ctest --test')
                    args2 = '-dir build -R subagent --output-on-failure"]}'
                    self._send(sse_chunk(tool_calls=[
                        {'index': 0, 'id': 'call_mix', 'type': 'function',
                         'function': {'name': 'shell',
                                      'arguments': args1}}]).encode())
                    if os.environ.get('MIX_CONTINUATION', '1') == '1':
                        self._send(sse_chunk(tool_calls=[
                            {'index': 0,
                             'function': {'arguments': args2}}]).encode())
                    self._send(sse_chunk(finish='tool_calls',
                                         usage=usage_payload(self._raw_req)).encode())
                else:
                    body = 'Mixed round complete — this prose is the final reply.'
                    self._send(sse_chunk(content='').encode())
                    for i in range(0, len(body), 24):
                        self._send(sse_chunk(content=body[i:i + 24]).encode())
                        time.sleep(0.01)
                    self._send(sse_chunk(finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'nativetool':
            # Native OpenAI tool calling E2E (2026-10-16, the no-envelope
            # solution): round 1 streams a native tool_calls delta (the
            # server-structured shape), round 2 streams a PROSE final
            # reply. Stateful per process: first request = the tool round,
            # every later request = the prose final.
            global _native_pass
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                if _native_pass == 0:
                    _native_pass = 1
                    args = json.dumps({
                        'bin': 'sh',
                        'args': ['-c',
                                 'echo native-round-ok; for i in $(seq 1 300); '
                                 'do echo "filler line $i for the bounding '
                                 'test"; done']})
                    self._send(sse_chunk(tool_calls=[
                        {'index': 0, 'id': 'call_nt1', 'type': 'function',
                         'function': {'name': 'shell',
                                      'arguments': args}}]).encode())
                    self._send(sse_chunk(finish='tool_calls',
                                         usage=usage_payload(self._raw_req)).encode())
                elif _native_pass == 1:
                    # The poisoned-history habit shape (live 2026-10-17):
                    # the manual-envelope tool call written as PLAIN TEXT
                    # with a garbage tail — must NEVER ship as the reply
                    # (the nativeFinal guard routes it to the nudge, and
                    # the mode-aware nudge teaches the native mechanism).
                    _native_pass = 2
                    garbage = ('{"messages":[],"tool_calls":[{"arguments":'
                               '"{\\"bin\\":\\"sh\\",\\"args\\":[]}",'
                               '"id\\":\\"call_x\\",\\"name\\":\\"shell\\"}]}'
                               '</arg_val>')
                    self._send(sse_chunk(content='').encode())
                    frag = 48
                    for i in range(0, len(garbage), frag):
                        self._send(sse_chunk(content=garbage[i:i + frag]).encode())
                        time.sleep(0.02)
                    self._send(sse_chunk(finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                else:
                    body = ('Native round complete — the tool result was '
                            'consumed and this prose is the final reply.')
                    self._send(sse_chunk(content='').encode())
                    frag = 24
                    for i in range(0, len(body), frag):
                        self._send(sse_chunk(content=body[i:i+frag]).encode())
                        time.sleep(0.02)
                    self._send(sse_chunk(finish='stop',
                                         usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'toolloop':
            # P3 iteration-cap pin: EVERY request returns a tool_calls
            # envelope (cheap think tool) — never a final. The external
            # drive must hit MAX_TOOL_ITERATIONS and surface the cap error.
            call = json.dumps({
                'messages': [],
                'tool_calls': [
                    {'id': 'call_lp', 'name': 'think',
                     'arguments': json.dumps({'thought': 'loop'})}
                ]})
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'dupemit':
            # Verbatim re-emit suppression check (2026-10-02): pass 0 ->
            # pre-tool commentary + a tool call; pass 1 -> the SAME text
            # verbatim as the final message (the live GLM duplicate shape).
            # Expected UI: the text renders ONCE + a dim "duplicate
            # re-emission suppressed" info row — never twice.
            global _dupe_pass
            with _pass_lock:
                which = _dupe_pass
                _dupe_pass += 1
            text = ('The pre-tool commentary paragraph. It announces '
                    'the call and must appear exactly once.')
            if which == 0:
                call = json.dumps({
                    'messages': [{'message': text}],
                    'tool_calls': [
                        {'id': 'call_d', 'name': 'think',
                         'arguments': json.dumps({'thought': 'x'})}
                    ]})
            else:
                call = json.dumps({
                    'messages': [{'message': text}], 'tool_calls': []})
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'selfcall':
            # self_prompt wiring check: pass 0 -> the model calls the
            # self_prompt tool; pass 1 = the queued self-prompt arriving as
            # the next user turn (reply plainly). If the channel is unwired,
            # pass 1's request carries the tool Error instead.
            global _selfcall_pass
            with _pass_lock:
                which = _selfcall_pass
                _selfcall_pass += 1
            print('[selfcall] pass %d request at %.3f' % (which, time.time()),
                  flush=True)
            if which == 0:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_sp', 'name': 'self_prompt',
                         'arguments': json.dumps({'prompt':
                             'self prompt test: say ACK'})}
                    ]})
            else:
                call = envelope('ACK-selfcall-%d' % which)
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'mcpcall':
            # Stage-2 inbound live check (plans/2026-10-01-...): pass 0 ->
            # envelope invoking the registered VIRTUAL tool mcp__fixture__
            # read_file (the app boots with mcp_servers pointing at the
            # repo's own Stage-1 serve binary); pass 1 -> final reply.
            # DUMP_REQ shows the fixture's file body in the tool result.
            global _mcpcall_pass
            with _pass_lock:
                which = _mcpcall_pass
                _mcpcall_pass += 1
            if which == 0:
                call = json.dumps({
                    'messages': [{'message': 'Calling the MCP tool now.'}],
                    'tool_calls': [
                        {'id': 'call_mcp', 'name': 'mcp__fixture__read_file',
                         'arguments': json.dumps({
                             'path': 'scripts/loadtest/README'})}
                    ]})
            else:
                call = envelope('Done after the mcp call.')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'badargs':
            # Failed-tool-call repeat repro (2026-09-28 live incident x2):
            # pass 0/1 -> envelope with COMMENTARY TEXT + a tool call whose
            # arguments JSON is malformed (bad escape, the exact GLM shape
            # from the live logs); pass 2 -> final reply. DUMP_REQ then
            # shows exactly what the model receives after the failed call
            # (the echo + the rejection result) — the input that drives a
            # verbatim re-emit.
            global _badargs_pass
            which = _badargs_pass
            _badargs_pass += 1
            if which < 2:
                call = json.dumps({
                    'messages': [{'message':
                        'Announcing the tool call for pass %d now.' % which}],
                    'tool_calls': [
                        {'id': 'call_bad_%d' % which, 'name': 'grep',
                         # Bad escape \q — the live "Bad escape sequence"
                         # rejection shape.
                         'arguments': '{\"pattern\": \"foo\\q bar\"}'}]
                })
            else:
                call = envelope('Done after the failures.')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'jobsnotice':
            # P3 follow-up (2026-10-06): the SETTLE-NOTICE-as-next-turn
            # path. pass 0 -> shell background:true (2s job); pass 1 ->
            # final reply CLOSING the turn; pass 2+ = the settle notice
            # arriving as a NEW user turn (assert: its request carries
            # 'background job shell-1 finished' via DUMP_REQ; the fake
            # reply closes it). If pass 2 never arrives, the settle
            # sink -> mailbox -> new-turn chain is broken.
            global _jobsnotice_pass
            with _pass_lock:
                which = _jobsnotice_pass
                _jobsnotice_pass += 1
            if which == 0:
                call = json.dumps({
                    'messages': [{'message': 'Launching the bg job now.'}],
                    'tool_calls': [
                        {'id': 'call_bg', 'name': 'shell',
                         'arguments': json.dumps({'bin': 'sh',
                                                  'args': ['-c',
                                                           'sleep 2; '
                                                           'seq 1 500 | tr \\n . ; '
                                                           'echo job-done'],
                                                  'background': True})}
                    ]})
            elif which == 1:
                call = envelope('Turn closed; the job settles next turn.')
            else:
                raw = self._raw_req or b''
                call = envelope('SETTLE-TURN-ARRIVED (notice-in-req: %s)' %
                                (b'background job' in raw))
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'jobcall':
            # Background-jobs runtime live check (plans/2026-09-22 #5):
            # pass 0 -> shell background:true spawns a 1s job; pass 1 ->
            # the turn closes with a plain reply; the job then settles, the
            # settle notice enqueues a NEW user turn, and that request
            # (assertable via DUMP_REQ) must carry '[background job
            # shell-1 finished]' + the status line.
            global _jobcall_pass
            which = _jobcall_pass
            _jobcall_pass += 1
            if which == 0:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_bg', 'name': 'shell',
                         'arguments': json.dumps({'bin': 'sh',
                                                  'args': ['-c', 'sleep 1; echo job-done'],
                                                  'background': True})}
                    ]})
            elif which == 1:
                # The exact call shape that failed live (2026-09-25): a
                # NUMERIC timeout_ms + BOOLEAN wait must pass validation
                # against the SHIPPED binary's schema.
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_jo', 'name': 'job_output',
                         'arguments': json.dumps({'job_id': 'shell-1',
                                                 'timeout_ms': 10000,
                                                 'wait': True})}
                    ]})
            else:
                # Mirror the tool RESULT: pass only when the wait-mode read
                # executed (validation accepted the types) and returned.
                raw = self._raw_req or b''
                waited = b'job-done' in raw
                call = envelope('job_output-wait-in-result: %s' % waited)
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'webcall':
            # Two-phase web_fetch exercise: request 1 -> the model calls
            # web_fetch on a real public URL (SSRF guard lets it through;
            # loopback targets are blocked by design); request 2 -> final
            # reply. Assert the tool result landed in the request via
            # DUMP_REQ ('Fetched <url>' telltale).
            global _webcall_pass
            first = (_webcall_pass == 0)
            _webcall_pass += 1
            if first:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_fetch', 'name': 'web_fetch',
                         'arguments': json.dumps({'url': 'https://example.com'})}
                    ]})
            else:
                raw = self._raw_req or b''
                seen = b'Fetched https://example.com' in raw
                call = envelope('Fetch-result-in-request: %s' % seen)
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'skillcall':
            # Exercise the two-phase skill loader: request 1 → the model
            # invokes the `skill` tool; request 2 → the tool RESULT is
            # embedded in the request (assertable via DUMP_REQ), and the
            # server replies with a final envelope.
            global _skillcall_pass
            first = (_skillcall_pass == 0)
            _skillcall_pass += 1
            if first:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_skill', 'name': 'skill',
                         'arguments': json.dumps({'name': 'demo-skill'})}
                    ]})
            else:
                # Verify the tool result reached the model-side request:
                # grep the body dump for the skill envelope's telltales.
                raw = self._raw_req or b''
                seen_body = b'Demo skill body' in raw
                call = envelope('Tool-result-in-request: %s' % seen_body)
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'tool':
            # Two-phase: 1st request → shell tool-call envelope (result is
            # multi-line, exercises the fold + click-to-expand); 2nd →
            # final reply.
            global _tool_pass
            first = (_tool_pass == 0)
            _tool_pass += 1
            if first:
                call = json.dumps({
                    'messages': [],
                    'tool_calls': [
                        {'id': 'call_1', 'name': 'shell',
                         'arguments': json.dumps({'bin': 'seq', 'args': ['1', '40']})},
                        {'id': 'call_2', 'name': 'glob',
                         'arguments': json.dumps({'pattern': 'plans/*.md'})}
                    ]})
            else:
                call = envelope('Tool ran. Output was 40 numbered lines.')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'stall':
            # Zombie connection: one reasoning delta, then the socket stays
            # open and silent — the NIM LB idle-kill shape (2026-09-26 live
            # incident: 3-byte delta, then 7.5+ min of nothing while curl
            # sat on the half-open socket). The client's LOW_SPEED_* guard
            # must abort this after 60s and the rotator must recover on the
            # next provider. Hold forever: the test kills the server.
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(reasoning='...').encode())
                self._send(sse_chunk(content='partial...').encode())
                time.sleep(600)
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'thinklong':
            # CPU-window harness: ~15s of reasoning_content streaming
            # (500 chunks x 30ms), blank-line-separated paragraphs so the
            # MessageBuffer block-close path exercises. Then a final.
            # REASON_TEXT env replaces the canned payload (edge-case
            # forensics: stream the operator's exact truncated text).
            global _thinklong_sent
            custom = os.environ.get('REASON_TEXT')
            para = custom + '\n\n' if custom else (
                'Paragraph %d of the long reasoning stream. '
                'It has enough words to wrap a couple of lines at '
                'column 80 in the terminal, which exercises both the '
                'wrap cache and the block-close amortization path.\n\n')
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                if not _thinklong_sent:
                    _thinklong_sent = True
                    # THINKLOG (2026-10-31): per-chunk SEND timestamps.
                    # The gap between two sends shows whether the SERVER was
                    # blocked writing (the client is not reading) or whether
                    # the server delivered at pace and the CLIENT is the slow
                    # side. The app-span vs server-span comparison is the
                    # discriminator for the delivery-rate gap.
                    thinklog = os.environ.get('THINKLOG')
                    tf = open(thinklog, 'a') if thinklog else None
                    t_start = time.time()
                    if tf is not None:
                        tf.write('# server pid=%d start=%.3f\n'
                                 % (os.getpid(), t_start))
                        tf.flush()
                    # Benchmark knobs (2026-12-02): the default is the
                    # original 500 x 30ms (~15s). Longer streams give a
                    # stable CPU window across phone frequency changes.
                    chunks = int(os.environ.get('THINK_CHUNKS', '500'))
                    delay_s = float(os.environ.get('THINK_DELAY_MS', '30')) / 1000.0
                    for i in range(chunks):
                        self._send(sse_chunk(
                            reasoning=(para if custom else para % i)).encode())
                        if tf is not None:
                            tf.write('%d %.3f\n'
                                     % (i, time.time() - t_start))
                            tf.flush()
                        time.sleep(delay_s)
                    if tf is not None:
                        tf.close()
                call = envelope('long think done')
                self._send(sse_chunk(content='').encode())
                frag = 64
                body, tailfrag = call[:-frag], call[-frag:]
                for i in range(0, len(body), frag):
                    self._send(sse_chunk(content=body[i:i + frag]).encode())
                self._send(sse_chunk(content=tailfrag, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        if mode == 'think':
            # Reasoning-visible stream: reasoning_content deltas carry a
            # whitespace-heavy payload (fenced code: indentation, blank
            # lines, tabs, aligned columns), then the final content
            # envelope repeats the same payload so the UI test can compare
            # reply-rendering vs reasoning-rendering. 30ms inter-chunk drip
            # keeps the turn alive long enough to Ctrl+T mid-flight.
            think = (
                'Whitespace test payload follows in fenced blocks.\n'
                '\n'
                '```cpp\n'
                'namespace nexus {\n'
                'class Client {\n'
                'public:\n'
                '  void connect();\n'
                '\n'
                'private:\n'
                '  std::string endpoint_;\n'
                '  int retries_ = 3;\n'
                '};\n'
                '} // namespace nexus\n'
                '```\n'
                '\n'
                '```json\n'
                '{\n'
                '  "messages": [\n'
                '    {"role": "system", "content": "line one"},\n'
                '    {"role": "user", "content": "line two"}\n'
                '  ],\n'
                '  "tool_calls": []\n'
                '}\n'
                '```\n'
                '\n'
                '```text\n'
                'name  type  default\n'
                'stream  bool  false\n'
                'top_k  int  unset\n'
                '```\n'
                '\n'
                '```cpp\n'
                'if (tabs) {\n'
                '\trender();\n'
                '}\n'
                '```\n'
            )
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Transfer-Encoding', 'chunked')
            self.end_headers()
            try:
                self._send(sse_chunk(reasoning='').encode())
                frag = 160
                for i in range(0, len(think), frag):
                    self._send(sse_chunk(reasoning=think[i:i + frag]).encode())
                    time.sleep(0.03)
                full = envelope(think)
                for i in range(0, len(full), frag):
                    self._send(sse_chunk(content=full[i:i + frag]).encode())
                    time.sleep(0.03)
                # NIM terminal shape: last fragment + finish_reason together.
                body, tail = full[:-frag], full[-frag:]
                self._send(sse_chunk(content=tail, finish='stop',
                                     usage=usage_payload(self._raw_req)).encode())
                self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        delay = 0.05 if mode == 'drip' else 0.0
        total = 200 * 1024 if mode == 'flood' else 2048
        frag = 2048
        text = ('lorem ipsum loadtest ' * (total // 19 + 1))[:total]
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Cache-Control', 'no-cache')
        self.send_header('Transfer-Encoding', 'chunked')
        self.end_headers()
        try:
            self._send(sse_chunk(content='').encode())
            full = envelope(text)
            for i in range(0, len(full), frag):
                self._send(sse_chunk(content=full[i:i + frag]).encode())
                if delay:
                    time.sleep(delay)
            self._send(sse_chunk(finish='stop',
                                 usage=usage_payload(self._raw_req)).encode())
            self.wfile.write(b'0' + CRLF.encode() + CRLF.encode())
        except (BrokenPipeError, ConnectionResetError):
            pass


def run_server(port=PORT):
    srv = ThreadingHTTPServer(('127.0.0.1', port), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def self_test():
    import urllib.error
    import urllib.request
    srv = run_server()
    ok = True

    def post(mode, stream):
        body = json.dumps({'stream': stream}).encode()
        return urllib.request.Request(
            'http://127.0.0.1:%d/v1/chat/completions?mode=%s' % (PORT, mode),
            data=body, headers={'Content-Type': 'application/json'})

    with urllib.request.urlopen(post('ok', False)) as r:
        data = json.loads(r.read())
        good = (r.status == 200
                and 'messages' in data['choices'][0]['message']['content']
                and data['usage']['prompt_tokens'] == 1200)
        print('ok mode: ' + ('PASS' if good else 'FAIL'))
        ok = ok and good

    try:
        urllib.request.urlopen(post('429', False))
        print('429 mode: FAIL (expected HTTPError)')
        ok = False
    except urllib.error.HTTPError as e:
        good = e.code == 429
        print('429 mode: ' + ('PASS' if good else 'FAIL'))
        ok = ok and good

    with urllib.request.urlopen(post('flood', True)) as r:
        raw = r.read().decode()
        good = r.status == 200 and raw.count('data: ') > 50
        print('flood mode: %s (%d chunks)' % ('PASS' if good else 'FAIL',
                                              raw.count('data: ')))
        ok = ok and good

    with urllib.request.urlopen(post('drip', True)) as r:
        raw = r.read().decode()
        good = r.status == 200 and raw.count('data: ') >= 2
        print('drip mode: ' + ('PASS' if good else 'FAIL'))
        ok = ok and good

    srv.shutdown()
    print('SELF-TEST ' + ('PASS' if ok else 'FAIL'))
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    if '--self-test' in sys.argv:
        self_test()
    else:
        print('loadtest server on 127.0.0.1:%d (MODE=%s)'
              % (PORT, os.environ.get('MODE', 'flood')))
        run_server()
        threading.Event().wait()
