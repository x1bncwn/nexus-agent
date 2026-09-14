# Async-loop request-loss + flush-path CPU plan (2026-09-13)

Status: approved direction, Phase 1 in progress.
Scope: src/core/llama_client.cpp (worker loop), src/core/messagequeue.hpp
(optionally), src/main.cpp (flush path). No protocol/schema changes.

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

### Phase 1 — Fix A (correctness first)
- Extract the drain-loop per-request setup block (~llama_client.cpp
  2430-2495) into a local lambda `enqueueRequest(PromptRequest&)`.
- In both park branches: if `receiveTimeout` returns true, pass the
  popped message through `enqueueRequest` instead of dropping it.
- Optional 1b: add a non-popping `concurrency::waitFor(ms)` primitive
  to messagequeue.hpp (documented non-consuming contract) so parks wait
  without touching the queue — eliminates the bug class.
- Update comments to reflect consume-and-enqueue semantics.
- Verify: piped build + ctest (10/10 green). Manual: submit a prompt
  while a request is parked in backoff; confirm it is processed after
  the park instead of lost.

### Phase 2 — Fix B (incremental streaming)
- Add a scan cursor + extracted-text cache (TurnFeed or alongside):
  `liveReplyText` only scans bytes appended since the last flush. Keep
  the terminated-quote truncation-safety check intact.
- Reasoning tail: track a line-start index instead of re-splitting the
  full string per flush.
- Paragraph refit: only `set_styled`/`fitPara` when the extracted text
  actually changed since the last flush.
- Verify: build + ctest; manual long streamed reply.

### Phase 3 — Fix C (repaint gating)
- In the flush timer, call `app.update()` only when `any` is true or
  the spinner frame index actually advanced. Confirm the spinner still
  animates during a busy turn.
- Verify: build + ctest.

### Phase 4 — validate under load
- Reproduce the original high-CPU-under-load scenario and confirm CPU
  drops. If anything stays hot, `perf top -p <pid>` on the live binary
  rather than more static analysis.

## Constraints
- mailbox-only work submission; no new threads.
- curl/network calls never under LlamaClient::mutex_.
- Each phase lands with piped `cmake --build build -j 4` ->
  `ctest --test-dir build --output-on-failure`, 10/10 green.
