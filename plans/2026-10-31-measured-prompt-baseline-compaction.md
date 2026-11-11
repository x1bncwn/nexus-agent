# Plan — measured prompt baseline for compaction (2026-10-31)

> **Update 2026-11-11:** this plan fixes the *number* (the occupancy
> baseline), but the number is only consulted where a trigger check runs —
> and our trigger is evaluated **once per turn**, inside message assembly.
> Every in-turn request (tool round, length-continue) re-issues without
> re-checking, so a tool-heavy turn crosses the window with no compaction.
> That is the actual root cause of *"auto-compaction never fires"*; the
> measured baseline is necessary but not sufficient.
> See `plans/2026-11-11-compaction-trigger-investigation.md` for the
> evidence, the reference survey (dsh / kimi-code / claude-code all check
> **per request**) and the proposed fix.

## Problem (evidence, not theory)

Live session `gauge-check` on NIM (`minimaxai/minimax-m3.1-flash`,
context 262144):

- The gauge read **73%** = `192385 / 262144` — the provider's reported
  `prompt_tokens` for the **previous, successful** request (log:
  `[usage-seed] session=gauge-check prompt=192385 peak=192385`).
- The **next** request returned HTTP 400:
  `{"message":"Invalid request",...,"details":{"type":"context_length",...}}`
  (`[async-http] hard-bail reqId=2`).
- Compaction then fixed the turn (the overflow salvage path).

The planner's occupancy is `estimateTokens` = **chars/4** over the message
contents. The request body was ~660KB → ~165K estimated, but the provider
counted **192385** → a **~28% underestimate**. Compaction therefore fires at
~78% of the TRUE occupancy, the next request crosses 100%, and the provider
rejects it. Two further items are unaccounted: the **tool schemas** (18
tools, thousands of tokens, sent on every request) and the provider's
counting of reasoning blocks.

## Fix (operator ruling: option #1 — measured baseline)

The occupancy baseline is the provider's **last measured** `prompt_tokens`
(exact, provider-reported) **plus** the estimated content appended since
that measurement. The chars/4 estimate stays only as the fallback for the
first turn / a session with no measurement.

```
occupancy = measuredPromptTokens
          + estimateTokens(content appended after the measurement anchor)
          (fallback, no measurement: estimateTokens(whole history))
```

The provider's measurement is taken at request-build time, so the anchor is
the **message count** of the history that produced it. The delta is
`estimateTokens` over the messages after that count.

## Data flow

1. **Measure** — `llama_client.cpp` already parses `usage.prompt_tokens`
   (~:1709) into `usageTotals_.lastInputTokens` / `peakWindowTokens`.
   Record a MEASUREMENT ANCHOR beside it: the request's history message
   count (the `InflightRequest` already knows it) + the session id + the
   model. One anchor per session; the newest measurement wins.
2. **Compute the floor** — at the compaction trigger (the sync path ~:1834
   and the async path ~:3915), compute
   `measured + estimateTokens(the messages after the anchor)` and pass it to
   the planner.
3. **Plan** — `planCompaction()` gains an `occupancyFloor` parameter
   (`-1` = unknown): the trigger uses `max(estimate, floor)`. The planner
   stays pure and unit-testable.
4. **Invalidate** the anchor on: compaction (the history shape changes), a
   model switch (a different tokenizer), a session switch, and a provider
   that reports no usage (no measurement → the estimate fallback).

## Files

- `src/core/context_compaction.h` — `planCompaction(..., long long
  occupancyFloor = -1)`; the trigger compares `max(estimated, floor)`.
  A pure helper `measuredOccupancy(measured, anchorCount, history)`
  computes the floor (the delta) — the testable seam.
- `src/core/llama_client.cpp` — the anchor struct + its bookkeeping
  (set on usage, invalidated on compaction/model/session switch), and the
  floor computation at both compaction-trigger sites.
- `tests/test_context_compaction.cpp` — the new cases.

## Tests (pure logic, no network)

- The floor WINS over the estimate: a history estimating 100K with a
  measured 190K → the plan compacts (today it does not).
- The floor LOSES to a bigger estimate: measured 10K, estimate 200K → the
  estimate wins.
- No measurement (floor < 0) → today's behavior, byte-identical.
- The delta: a measurement taken at message count N plus three appended
  messages → the floor = measured + the three messages' estimate.
- The anchor invalidation: a model/session switch drops the floor.

## Risks

- The anchor's message count must be compared against the SAME history list
  the measurement was taken from (the fetch limit / trimming must match) —
  a mismatch turns the delta into a wrong number. Mitigation: anchor by
  message count AND the history's byte size; a mismatch falls back to the
  estimate.
- A provider that omits `usage` → no measurement → the estimate fallback
  (today's behavior, still 28% optimistic — logged as a warning).
- Compaction firing earlier than before: the trigger is at 80% of the
  window, but the floor makes the TRUE occupancy reach it sooner. That is
  the point (the 400 is worse than an earlier compaction).

## Validation (live, before any commit)

- The minimax session: the log shows the compaction firing BEFORE the
  request (no `hard-bail ... context_length`), and the gauge agrees with
  the provider's count.
- The loadtest e2e battery + the clean gate (all tests green).

## Out of scope (recorded, not built here)

- Counting the tool schemas in the occupancy (a separate, additive fix —
  the schemas ride every request and the provider counts them).
- The reason blocks the provider counts and we do not.
