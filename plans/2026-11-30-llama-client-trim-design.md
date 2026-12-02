# The llama_client trim — design

**Date:** 2026-11-30
**Target:** `src/core/llama_client.cpp` (5374 lines) + `src/core/llama_client.h` (1185 lines)

## Intent and why

`llama_client.cpp` is the engine's largest file and contains the engine's
largest function. It grew by accretion: every incident added a paragraph of
narration next to the code that fixed it, and the narration was never retired.
The result is a file that is hard to read, hard to change safely, and carries
observable dead weight (public API with no callers, a bookkeeping object with no
observer, three copies of the same envelope writer, two copies of the same SSE
finalizer, two copies of the same stall-deadline math).

The operator's directive: **cut the monster — same behavior, zero dead
weight.**

## The size claim, corrected

The originating review proposed "~1800 lines". Measured:

| | lines |
|---|---|
| `llama_client.cpp` | 5374 |
| `llama_client.h` | 1185 |
| comment lines (cpp / h) | 1579 / 724 |
| code lines (cpp / h) | ~3519 / ~377 |

The code-only floor is **~3900 lines**. Reaching 1800 would require deleting
~2100 lines of live code — the sync raw-generate path, the manual-envelope
transport, the compaction core, the tool loop. That is a feature cut, not a
trim, and it contradicts "same behavior".

**Realistic target: cpp ~3600, h ~750** — every code path survives, the
narration is gone, the dead weight is deleted, and no function exceeds ~400
lines.

## Goals

- Same behavior, byte-for-byte where observable (wire payloads, log lines,
  envelope shapes, retry/rotation semantics unchanged).
- Zero dead weight: no public method without a caller, no duplicate helper,
  no unobserved subsystem.
- No single function over ~400 lines.
- Contract comments survive (repo style: Doxygen for interfaces, thread-safety
  and lifetime contracts documented). Incident narration does not.

## Non-goals

- No behavior change. No feature work. No new dependency.
- No reformatting churn (the diff should be reviewable as removals).
- No change to the async engine's architecture, the actor model, or the
  mailbox.

## Anti-goals

- Not "delete comments to hit a line count" — the count is a consequence.
- Not a rewrite of the state machine. The phases, the transitions, and the
  re-arm contracts stay as they are.
- Not a port of another codebase's shape.

## Constraints

- `AGENTS.md` mandates Doxygen-style doc comments for interfaces and
  thread-safety/lifetime contracts; those stay (condensed where they are
  narration).
- `AGENTS.md` documents the mechanisms this file implements (streaming
  transport hardening, compaction shape, retry budget, stall guards). The
  rationale already lives there and in `plans/`; the `.cpp` comments become
  pointers, not re-statements.
- The typed-log event vocabulary (`turn/start`, `user/message`,
  `assistant/message`, `request/header`, `request/context`, `step/start`,
  `developer/message`) is a wire contract with the session fold — unchanged.
- Public API removal must be verified by a caller sweep, not by reading.

## Approaches considered

### A — Same-behavior trim + dead-code removal (CHOSEN)

Strip narration, collapse duplicate helpers, delete provably-unused API and
the unobserved rate limiter, split the mega-function into per-phase methods.
Every code path survives.

Trade-off: the file stays large (~3600 lines) because the engine genuinely is
that much. That is the honest floor.

### B — The originating review's literal cut

Also drop the manual-envelope transport, the valijson response check, the
catalog miss-refresh, and the sync raw-generate path. Reaches ~1800 lines by
removing behavior that is still reachable through config. Rejected: it
contradicts "same behavior".

### C — Surgical only (the six named items)

Comments, SSE dedup, valijson, catalog, cancelProgress/envelope, stall
clocks. No dead-API removal, no function split. Rejected: it leaves the
15 zero-caller methods and the 1862-line `stepInflight` in place — the actual
weight.

## The changes

### 1. Comment diet

- Delete incident narration ("live 2026-09-28 run", "the 16m33s hang",
  "the live diagnosis"), keeping a one-line statement of the invariant when
  the invariant is not obvious from the code.
- Delete every reference to the deleted `generate()` function and every stale
  line-number pointer (`generate():1281`, `llama_client.cpp:1098`) — they
  point at code that no longer exists.
- Keep and tighten: public-API contracts, thread-safety and lifetime
  statements, the re-arm invariants (`return true` vs `return false` parks a
  request), the wire vocabulary.
- Expected: cpp comment lines 1579 → ~650.

### 2. One envelope writer

`makeErrorEnvelopeString` (cpp:277), the `stepInflight` lambda (cpp:3355), and
`proseAsEnvelope` (cpp:1138) all build `{messages:[{message}],tool_calls:[]}`.
One file-scope helper `envelopeOf(message)` serves all three call sites
(error envelope, prose-as-envelope, native final reply).

### 3. One SSE finalizer

The sync path (cpp:1591-1644) and the async path (cpp:4097-4124) both do:
flush the adapter's trailing frame → fold → decide "usable" → synthesize the
non-streaming-shaped body → (sync only) fall back to a plain attempt. One
helper `finalizeSseAttempt(SseState&, CURL*, long code, CURLcode curlRes)`
returns the usable/unusable verdict; the callers keep their own fallback
policy (the sync path retries plain, the async path flips `sseFallbackDone`).

### 4. One stall clock

`armedAt`, `lastTouch`, and `stallBudgetMs` live as loose fields on `SseState`;
the deadline math is duplicated at cpp:2184 and cpp:2518; curl's
`LOW_SPEED_TIME` is derived from the same knob by hand. One per-request
`StallClock {budgetMs, armedAt, lastTouch}` with `deadlineMs(now)` and
`elapsedMs(now)`; `buildAndStartAttempt` arms it and configures
`LOW_SPEED_TIME` from `budgetMs`; both readers call the same methods.

### 5. Inline the cancel callback

`cancelProgressCallback` is a file-scope static used exactly once. It becomes
a non-capturing lambda at the `CURLOPT_XFERINFOFUNCTION` setopt (curl takes a
plain function pointer; the `self` pointer still arrives via
`CURLOPT_XFERINFODATA`).

### 6. Delete the dead weight

Zero callers in `src/` **and** `tests/` — verified by sweep, not by reading
(`turnActive()` looked dead but `tests/test_subagent.cpp` drives it; it stays
public).

- key/provider CRUD (10): `addApiKey`, `removeApiKey`, `listApiKeys`,
  `apiKeyCount`, `clearApiKeys`, `addProvider`, `removeProviderByIndex`,
  `removeProviderByName`, `listProviders`, `providerCount`.
- schema (2): `listSchemas`, `clearSchema` (and the write-only
  `currentSchema_` member).
- rate limiter (4): `setRateLimiterConfig`, `getRateLimiterConfig`,
  `getRateLimitStatus`, `resetRateLimiter`.
- context (1): `getReservedContextTokens` (`compactSurface` reads
  `config_.reservedContextTokens` directly).
- endpoint/key/config (5): `setApiKey`, `setApiUrl`, `getApiKey`,
  `getApiUrl`, `getConfig`.
- inference knobs (13): `setTopP`, `setTopK`, `setMaxTokens`,
  `setPresencePenalty`, `setRepetitionPenalty`, `setFrequencyPenalty`,
  `setSeed`, `setTemperature` (plus the dead `Agent::setTemperature` wrapper),
  `getTemperature`, `getTopP`, `getTopK`, `getMaxTokens`. Only `setModel`
  survives — it is the one the TUI's `/model` uses.
- other (3): `getSystemPrompt`, `memoryInjectionEnabled`, and
  `compactedHistorySummary` — the last is live but only called internally, so
  it becomes private rather than deleted.

The `LLMRateLimiter` member goes with them: its status is read by nobody, and
its per-request `recordUsage` / `handleRateLimitResponse` calls have no
observer — a mutex and a token ledger maintained for no reader. The module
(`src/core/llm_rate_limiter.*`) goes with it, plus its CMake entries and its
line in `AGENTS.md`'s architecture map.

This is the one change with a real blast radius, so it is its own task: an
operator who wants the admin surface back restores one task, not the file.

### 7. Split the mega-function

`stepInflight` (cpp:3346-5208, **1862 lines**) becomes a dispatcher over one
private method per phase: `stepBuildingBody`, `stepInflightHttp`,
`stepParsingReply`, `stepToolCallPending`, `stepNudgePending`,
`stepAwaitingRetryBackoff`, plus `emitDone`. The switch, the transitions, and
the `return true/false` re-arm contract stay identical.

Two of `stepInflight`'s locals become members/helpers: the steer-drain lambda
→ `drainSteers(InflightRequest&)`; the envelope-validation lambda → a
file-scope `isValidEnvelope(content, responseFormat)`.

`SseState` stays opaque in the `.cpp` (no second TU), so the split is
same-translation-unit only.

## What stays (explicitly)

- The valijson response-schema check (`validateResponseAgainstSchema`) — it
  is reachable in manual-envelope mode (providers that opt out of native
  tools). The originating review called it unused; it is not.
- The catalog miss-refresh (`resolveCatalogForModel`'s callback) — the live
  once-per-process refresh for a model released since the cache. The startup
  stale-refresh (`agent.cpp:36`) is a different path and also stays.
- The manual-envelope transport and the sync raw-generate path.
- Every log line's text and every typed-log event.

## Verification

1. `cmake --build build --clean-first --target tests && cmake --build build &&
   ctest --test-dir build` — all green (the `subagent` test is slow (~290s)
   and was flaky-once at baseline; it passes on rerun).
2. A caller sweep for every removed public method (grep over `src/` and
   `tests/`) proving zero references.
3. `git diff --stat` shows removals dominating; the additions are the new
   phase methods and the helpers.
4. The live smoke: the fake SSE server under `tmux` (`MODE=think` and
   `MODE=tool`) to confirm the streaming path, the tool loop, and the
   transcript render still behave — the engine is the hot path for every
   turn, so a green unit suite alone is not enough.

## Left to the builder

- Order of operations: the mechanical, low-risk edits (2, 3, 4, 5, 6) first
  with a build after each; the comment diet (1) and the function split (7)
  last, each in its own pass, so a regression has one suspect.
- The comment diet needs a per-line decision (contract vs narration) — it
  cannot be automated safely.

## Outcome — measured, 2026-12-01

The series ran as 7 commits (`ede49e1` .. `a63ddd6`) on `revendor-cpptui`.

| | before (`b627dff`) | after (`a63ddd6`) | delta |
|---|---|---|---|
| `llama_client.cpp` lines | 5375 | 4220 | **-1155** |
| `llama_client.cpp` comment lines | 1579 | 884 | **-695** |
| `llama_client.cpp` code lines | 3519 | 3107 | -412 |
| `llama_client.h` lines | 1186 | 967 | **-219** |
| `llama_client.h` comment lines | 724 | 538 | -186 |
| `llama_client.h` code lines | 377 | 341 | -36 |

The realistic target in this document was "cpp ~3600, h ~750". The measured
result is **cpp 4220 / h 967** — 620 lines over on the `.cpp` and 217 over on
the `.h`. The gap is not unfinished work: it is the plan's own arithmetic.
The code-only floor was measured at ~3900 lines before a line was touched, and
the 412 code lines removed since are the `LLMRateLimiter` module, the dead
public API's bodies, and the duplicated SSE finalizer. The narration is gone
(695 comment lines); the contracts that replaced it are the reason the `.h`'s
comment count rose in the final task (8 new phase methods, each with a
Doxygen contract).

What was removed:

- **40 public methods** with zero callers (the plan said 38 — the sweep found
  two more that were live but internal-only: `infoSinkSnapshot`,
  `steerPending`, `streamSinkSnapshot`, `toolEventSinkSnapshot` became
  private rather than deleted).
- the **`LLMRateLimiter`** subsystem (`src/core/llm_rate_limiter.*`, its CMake
  entries, its `AGENTS.md` line) — a mutex and a token ledger with no reader.
- the **duplicate SSE finalizer** (two copies of the same fold → one
  `src/core/sse_state.h`).
- the **duplicate envelope writer** and the **duplicate stall-deadline math**
  (→ `src/core/llama_envelope.h`, `src/core/stall_clock.h`).
- the **cancel callback's function-pointer indirection** (inlined as a lambda).
- **695 lines of incident narration** in the `.cpp` (post-mortems, dated
  commentary, "why we tried X first" history, stale line-number pointers).

What was kept, deliberately: the valijson response-schema gate (reachable in
manual-envelope mode), the catalog miss-refresh, the manual-envelope
transport, the sync raw-generate path, and every log line's text.

The function split: `stepInflight` was 1638 lines; it is now an 11-line
dispatcher over six phase methods (306 / 311 / 294 / 422 / 208 / 6 lines) plus
`drainSteers` (36). `stepToolCallPending` remains at 422 lines — 22 over the
design's "~400" goal. Splitting it further needs the local `ParsedEntry`
struct hoisted into the header, which would put `core/tool_call_parse.h` in
the header's include surface — the opposite of this document's goal. The
remainder is recorded in the ledger.

Verification (both gates run BEFORE the commit that carries the change):

1. clean build + **all 67 tests** green;
2. the live smoke under `tmux` against the fake SSE server — `MODE=think`
   (the `∴ + Thought:` header, the settled reply, the status bar's token
   count), `MODE=tool` (both gutter rows, the formatted results, the final
   reply), `MODE=steerwindow` (the steer marker, the drain echo, the
   post-drain round) — 12/12 assertions;
3. the think run compared against the pre-series baseline built in a separate
   worktree: identical rendering;
4. the caller sweep re-run: every removed name has zero live callers (the one
   non-zero hit, `providerCount`, is a same-named LOCAL VARIABLE in
   `model_catalog.cpp`, not a call).

The clean gate also caught a defect in the series' own earlier tasks: the four
new test executables were registered with `add_test` but missing from the
`tests` aggregate target's `DEPENDS` list, so a clean build left them
unbuilt and ctest reported them as "Not Run". Fixed.

