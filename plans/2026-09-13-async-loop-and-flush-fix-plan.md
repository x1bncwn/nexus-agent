# Async-loop request-loss + flush-path CPU plan (2026-09-13)

Status: updated 2026-09-17 (curl-multi M1 sync). Phase 1 COMPLETE —
park-site routing landed (llama_client.cpp `if (got) enqueueRequest(req)`).
Fix D APPLIED (block-5 iterator loop + erase-on-Done, build + 10/10 ctest
green). Fix E SUPERSEDED 2026-09-17 by the curl-multi M1 refactor: the
hand-emitted busy=1/0 pairs in Agent::run are gone — BusyChanged now comes
exclusively from turn admission/drain edges (turnSink wired by
processAsyncBatch), so the InitProject busy-leak class is dead by
construction (see plans/2026-09-16-curl-multi-core.md). Fix B PARTIALLY
SUPERSEDED and Fix C PARTIALLY ADDRESSED by the transcript redesign (see
below). NOTE: streaming is opt-in config (`inference.stream`, default
false) — Fix B/C only bite when streaming is enabled.
Scope: src/core/llama_client.cpp (worker loop), src/core/messagequeue.hpp
(optionally), src/main.cpp (flush path), src/agent.cpp (busy pairing).
No protocol/schema changes.

## Verified findings

### Fix A — mailbox consume bug (correctness, highest priority)
Both park sites in `processAsyncBatch` (llama_client.cpp ~2553-2561) call
`receiveTimeout(waitMs, dummy)` and discard the result — but
`receiveTimeout` POPS the front message into `dummy` on wake
(messagequeue.hpp:505-506). Any prompt submitted while a request is
parked in 429/5xx backoff is silently dequeued and dropped: the user's
message renders in the transcript, the spinner runs, no reply ever
arrives. Wrong-type messages are discarded the same way
(messagequeue.hpp:499-502). Worse under load (more 429s -> more parks).

### Fix B — O(n^2) flush path (perf; primary high-CPU suspect under load)
- main.cpp:621 `liveReplyText(feed.content)` rescans the entire
  accumulated envelope from byte 0 on every 80ms dirty flush (no cursor).
  A 60s turn streaming 200KB does ~750 scans averaging 100KB ~= 75MB of
  redundant parsing.
- main.cpp:653-662 re-splits the whole `feed.reasoning` string via
  istringstream/getline every dirty flush just to render the last 6 lines.
- main.cpp:664-665, 674-675 `set_styled` + `fitPara` re-layout the whole
  live paragraph every dirty flush even when the tail text is unchanged.

### Fix C — unconditional repaints (perf)
main.cpp:686-689 `app.update()` fires every flush tick while busy —
12.5Hz full-screen repaints for the entire turn even when nothing
changed.

### Fix D — block-5 backoff re-arm catch leaks an inflight entry (idle CPU)
In `processAsyncBatch` block 5 (backoff re-arm, ~llama_client.cpp
2731-2776): when stepInflight throws, both catch blocks set Done, emit,
clean up the easy handle — then `continue` WITHOUT erasing the entry from
inflight. The entry sits in inflight forever (phase Done, easy=nullptr):
block 3's BuildingBody kick skips it, block 4's completion-pull can't match
(nullptr easy), block 5 skips it (phase Done). inflight never empties ->
the loop never returns to the blocking idle `receive()` and falls into the
permanent `receiveTimeout(10)` fallback (~100Hz spin) — matches the
observed symptom: ~1% CPU at first start, ~5% idle after activity.
Fix: convert block 5's range-for to an explicit iterator and erase the
entry on Done (mirroring the erase pattern at ~2641). Only triggers on a
429/5xx backoff re-arm that then throws — an error path, but a leak.
APPLIED 2026-09-16: block 5 is an iterator loop; both catch paths do
`it = inflight.erase(it); continue;` and the loop tail bumps `++it`.
Build + 10/10 ctest green.

### Fix E — InitProject busy=1 without busy=0 (flush timer leak) [SUPERSEDED 2026-09-17]
agent.cpp InitProject handler (267-292): if prompts/init.md is missing
or empty, emits busy=1 (line 268) then `break`s at line 275, skipping
the busy=0 at line 291. main.cpp's
stopFlush is not ref-counted, so one stray busy=1 leaves the 12.5Hz flush
timer armed forever -> permanent repaint spin. Fix: emit busy=0 before the
early break (or restructure like the other cases).
SUPERSEDED 2026-09-17 by the curl-multi M1 refactor (see the status header):
Agent::run no longer hand-emits busy pairs; BusyChanged comes exclusively
from turn admission/drain (turnSink), so this leak class is dead by
construction. The Fix E code (busy=0 before the early break) was removed
along with the whole InitProject case when it became a Control verb.

### Fix B status after the transcript redesign (2026-09-16 sync)
The transcript redesign changed the flush path substantially:
- The reasoning tail re-split (old main.cpp:653-662) is GONE — thinking is
  now a collapsed header-only block (Thinking… Ns + M tok), no tail
  preview, so the per-flush reasoning re-split no longer exists. The full
  body only renders when showThinking is on (Ctrl+T).
- liveReplyText (main.cpp:125-172) still rescans the full accumulated
  envelope per dirty flush — the O(n^2) scan-cursor item REMAINS OPEN.
- The paragraph refit per flush also REMAINS: set_styled + fitPara run
  on every dirty flush for the live reply body (main.cpp:919-920) and the
  thinking header (main.cpp:905-906). Gating these on actual text change
  remains open.

### Fix C status after the transcript redesign (2026-09-16 sync)
- The flush timer is now 160ms (was 80ms) and armed only while busy
  (main.cpp:953-967) — the idle repaint spin is fixed by design.
- main.cpp:945-949 still calls app.update() on every busy tick even when
  no content delta arrived (spinner must animate), which is intentional;
  the residual cost is bounded by the 160ms interval. Considered ADDRESSED
  for the idle-CPU purpose; further gating (spinner-frame-only repaint) is
  optional polish, not a fix.

### Ruled out (verified, no action)
- Worker-loop phases: every stepInflight case recurses in-stride,
  re-arms BuildingBody, parks in AwaitingRetryBackoff with a deadline,
  or completes Done same-iteration. No permanent spin path; the 100Hz
  `receiveTimeout(10)` fallback is transient by design.
- Sync-path sleep_for (rate-limit/retry), the 100ms post-exception drain
  guard, the 200ms reply drip (latency, not CPU), SSE parse loop,
  shell-tool 25ms reaper poll (~40Hz, off UI thread, near-free).
- Logging: no per-chunk fsync; single app.post site (event sink).

## Phases

### Phase 1 — Fix A (correctness first) [PARTIALLY DONE 2026-09-15]
- [x] Extract the drain-loop per-request setup block (~llama_client.cpp
  2430-2495) into a local lambda `enqueueRequest(PromptRequest&)` —
  landed; drain loop now uses it.
- [x] In both park branches: if `receiveTimeout` returns true, pass the
  popped message through `enqueueRequest` instead of dropping it.
  (landed 2026-09-16: llama_client.cpp:2697-2711 — `got` is checked and
  `if (got) enqueueRequest(req)` routes the popped message; comments
  document the consume-and-enqueue semantics.)
- Optional 1b: add a non-popping `concurrency::waitFor(ms)` primitive
  to messagequeue.hpp (documented non-consuming contract) so parks wait
  without touching the queue — eliminates the bug class.
- Update comments to reflect consume-and-enqueue semantics.
- Verify: piped build + ctest (10/10 green). Manual: submit a prompt
  while a request is parked in backoff; confirm it is processed after
  the park instead of lost.

### Phase 2 — Fix B (incremental streaming) [UPDATED 2026-09-16]
- Add a scan cursor + extracted-text cache (TurnFeed or alongside):
  `liveReplyText` only scans bytes appended since the last flush. Keep
  the terminated-quote truncation-safety check intact.
- [x] Reasoning tail: track a line-start index instead of re-splitting the
  full string per flush. — SUPERSEDED by the transcript redesign: the
  thinking block is now a collapsed header (no tail preview, no re-split).
  The full body renders only when showThinking is on (Ctrl+T).
- Paragraph refit: only `set_styled`/`fitPara` when the extracted text
  actually changed since the last flush. (Still open: main.cpp:905-906,
  919-920 run on every dirty flush.)
- Verify: build + ctest; manual long streamed reply.
- NOTE: only relevant when `inference.stream` is enabled (opt-in, default
  false).

### Phase 3 — Fix C (repaint gating) [ADDRESSED 2026-09-16]
- [x] The idle repaint spin is fixed by design: the flush timer is armed
  only while busy (startFlush/stopFlush on BusyChanged, main.cpp:953-967)
  and the interval is now 160ms. cpptui marks needs_render after every
  timer callback, so an always-armed timer was the idle-CPU bug — gone.
- Residual (optional polish, NOT a fix): main.cpp:945-949 still repaints
  on every busy tick so the spinner animates; cost is bounded by the 160ms
  interval. Spinner-frame-only gating could shave it further if profiling
  ever justifies it.
- Verify: build + ctest (done at application time).

### Phase 4 — load-test harness + validation
No real LLM endpoint needed — stress the local hot paths with a fake one:
- `scripts/loadtest/` (manual harness, NOT the unit suite — tests stay
  pure-logic per AGENTS.md):
  (a) fast-flood fake SSE server (canned chat/completions, chunks with no
      delay) — stresses curl-multi -> SSE parse -> envelope extract ->
      flush -> render at max rate (Fix B/C).
  (b) slow-drip server — validates idle behavior between chunks.
  (c) 429-always server — exercises backoff parks; doubles as the Fix A
      verification (submit a prompt while parked; confirm it is processed
      after the park, not eaten) and reproduces the Fix D leak path.
  Point config at http://127.0.0.1:<port> with a dummy key.
- Measurement (perf is NOT installed on this box):
  - `/proc/<pid>/stat` utime deltas over a fixed window (primary metric),
    or `top -b -n 5 -p <pid>`.
  - `gdb -p <pid>` repeated `thread apply all bt` snapshots (poor-man's
    profiler — 10-20 samples locate the hot thread).
  - `strace -c -p <pid>` syscall counts (a spin loop shows as thousands
    of poll/wake syscalls per second).
- Acceptance: idle CPU after a completed turn returns to the ~1%
  first-start baseline; sustained load shows no phase stuck hot.
- Baseline note: idle was ~1% at first start vs ~5% after completion
  (Fix D/E territory); load symptoms were high CPU during streaming turns
  (Fix B/C territory).

## Constraints
- mailbox-only work submission; no new threads.
- curl/network calls never under LlamaClient::mutex_.
- Each phase lands with piped `cmake --build build -j 4` ->
  `ctest --test-dir build --output-on-failure`, 10/10 green.
