# P3 — Parallel Subagents — Design

Status: APPROVED design spec (2026-10-03). Roadmap Phase 3.
Baseline: master @ feef9af (gate 19/19; MCP bridge Stages 1-2 shipped).

## Context

The subagent port (deepseek-harness) is one-shot SEQUENTIAL: N subagent
calls in one envelope run one after another, each blocking the worker
through the sync child loop. P3 makes same-round subagent calls run
CONCURRENTLY. The operator scoped the UI away (the existing transcript
already surfaces child tool calls as gutter rows and results as
tap-expand rows): no new interface, no picker, no row-set redesign —
capability only.

## Goal

A model emits N subagent calls in ONE envelope round; they execute in
parallel (wall-clock ≈ slowest child instead of the sum), each result
carrying its token budget. Bounded by config; no new threads; the
engine/actor event model untouched.

## Non-goals

- No new UI surface (no picker, no subagent panes). Child rows get a
  short `[<desc>]` attribution prefix on the EXISTING gutter row shape.
- No thread-per-child (actor rule: no new threads anywhere).
- No engine-level child turn contexts (approach A considered and
  rejected this pass — the single-turn-at-a-time engine state model is
  the riskiest surface; subagent-local multiplexing delivers the
  wall-clock win without touching it).
- No changes to non-subagent tool execution (same-round non-subagent
  tools stay sequential).
- No steer/cancel semantics for children beyond the existing
  turn-level Esc (cancelling the parent turn tears down children with
  it — current behavior preserved).

## Components

### Child state machine (src/tools/subagent.{h,cpp})

The sync child loop inside `run()` is extracted into a `ChildContext`
struct: its own request build, SSE fold, envelope parse, child tool
dispatch (child-manifest tools via the SAME ToolManager instance —
worker-thread serial as today), usage counters, and error/timeout
state. One `ChildContext` == one child's whole multi-iteration loop.

### runParallel (same files)

`std::vector<ChildResult> runParallel(std::vector<ChildRequest>&)`
where `ChildRequest = {callId, description, prompt}` (depth identical
for all — parent depth + 1, gated before dispatch as today).

- ONE `curl_multi` handle; one `curl_multi_wait` loop inside the tool
  call (the parent turn blocks as today — N-wide instead of serial).
- Waves: ceil(N / maxParallel_) waves of at most maxParallel_
  concurrent streams; no refusal, bounded concurrency.
- Watchdogs ported in (the async engine's posture): every child handle
  gets `CURLOPT_LOW_SPEED_LIMIT 1` + `CURLOPT_LOW_SPEED_TIME 60`, and a
  per-child 60s visible-delta appdata clock (touch on content/reasoning/
  tool deltas only; keepalive noise does not reset). A stalled child
  fails THAT child with an `Error:` envelope; survivors continue.
- Per-child failure isolation: HTTP error, timeout, malformed envelope
  → that child's `ChildResult.error` set; the wave completes regardless.
- Depth/refusal semantics unchanged: above maxDepth the call returns the
  existing refusal envelope per call (no parallel dispatch).

### Engine shim (src/core/llama_client.cpp)

The tool loop inspects each round's parsed `tool_calls`: the subagent
entries (by tool name) are GROUPED and executed via one `runParallel`
call; their results are placed back per call id before the next engine
iteration. Non-subagent entries in the same round run sequentially as
today. The grouping shim does not change the envelope contract or the
existing single-call path (N == 1 → identical to today's `run()`).

### Budgets (existing rows only)

`ChildResult` carries `tokensIn/tokensOut` (the child's usage counters,
already tracked per child loop today). The parent-side result string —
what lands in the model's context AND the `↳` preview — appends one line
per child: `<description> · <in> tok in / <out> tok out`, plus the
child's answer body as today.

### Attribution prefix (src/agent.cpp event forward)

The existing child-ToolEvent forward tags each child's rows with a
short `[<description>]` prefix (truncated ~24 chars) so interleaved
children stay readable. No new widget, no new row type.

### Config (src/config.{h,cpp}, schemas/config.schema.json, config.example.json)

```json
"subagent": { "max_parallel": 3, "max_depth": 1 }
```

- `max_parallel`: concurrent child streams cap (waves above it).
  Default 3 (phone-class memory + provider rate limits).
- `max_depth`: replaces the hardcoded default-1 depth cap. Default 1
  (current behavior). The KV `subagent.depth` runtime marker is
  unchanged.
- Schema entry load-bearing (root `additionalProperties:false`).

## Data flow

1. Parent envelope carries tool_calls: [subagent A, subagent B, grep C,
   subagent D] → engine runs grep C first (sequential tools execute in
   envelope order), THEN A/B/D group into one `runParallel([A,B,D])`.
   Pinned rule: all non-subagent tools of the round complete before the
   subagent wave starts (deterministic, no interleaving semantics).
2. maxParallel 3 → wave 1 = {A,B,D}; a hypothetical 5-call round runs
   waves of 3+2.
3. Each child's ToolEvents forward through the runner's existing sink
   with the attribution prefix; SSE reasoning is NOT forwarded to the
   parent UI (children are headless — unchanged from today).
4. Wave completes → per-call results assembled by call id → the engine
   continues its loop with all four results in the round's tool-result
   history.

## Error handling (pinned semantics)

1. Child HTTP 4xx/5xx after retries → that child errors, wave continues.
2. Child low-speed/appdata stall → 60s → that child errors, wave
   continues, child handle torn down.
3. Malformed child envelope after the existing re-emit budget → that
   child errors (the sync loop's current behavior per child).
4. maxDepth breach → per-call refusal envelope (no dispatch).
5. Esc on the parent turn → the existing cancellation path tears down
   the whole tool call including children (parity with today's single
   child).
6. Zero subagent calls in a round → no grouping, zero new code paths.

## Testing

`tests/test_subagent` extends (it exists on the plugin path) or a new
`tests/test_subagent_parallel.cpp` against the fake server:
1. **Overlap proof**: 3 children in flight simultaneously — server-side
   request-arrival timestamps prove concurrency (the fake server is
   already ThreadingHTTPServer; each child request sleeps server-side
   ~2s, total wall-clock must be < sum).
2. **Wave bound**: 5 children / max_parallel 3 → arrivals show 3 then 2.
3. **Failure isolation**: child 2 of 3 returns HTTP 500 stream → children
   1/3 complete normally, child 2's result is an Error envelope.
4. **Budgets**: each child result line carries its `tok in / tok out`.
5. **Depth knob**: max_depth 0 refuses; default 1 unchanged.
6. **N==1 parity**: single subagent call → identical result shape to the
   current `run()` path.

Harness: `MODE=subparallel` in fake_sse_server.py — child requests sleep
and stamp arrivals; DUMP-style request logging proves the wave shape.
Live: tmux pass (the gutter `[<desc>]` prefixes + `↳` previews render);
repo live-test rule applies (tool-result rendering touched).

## Files

- Modify: `src/tools/subagent.{h,cpp}` (ChildContext, runParallel,
  watchdogs, budgets), `src/core/llama_client.cpp` (same-round grouping
  shim), `src/agent.cpp` (attribution prefix on the event forward;
  config plumb), `src/config.{h,cpp}` + `schemas/config.schema.json` +
  `config.example.json` (subagent section), `scripts/loadtest/
  fake_sse_server.py` (subparallel mode), tests + `tests/CMakeLists.txt`.
- AGENTS.md: one-paragraph update (subagent section: parallel posture,
  knobs, the no-threads invariant preserved).

## Roadmap note

Closes Phase 3. Remaining after this: P5 (transcript tables, collapsed
grouping, ctrl+o), P6 (permissions/telemetry/hot-reload test), P1/P2
close-out verifications, P7 as-needed.
