# Investigation — auto-compaction never fires (2026-11-11)

Status: **root cause confirmed**; fix design drafted, awaiting operator review.

## Symptom

Operator: *"ive not seen agent auto compact once? why isnt this being tested?"*
and *"it should be auto compacting at 85% context window, this was supposedly
already fixed, its not calculating correctly."*

Live session `s-20261107-154139` (NIM `minimaxai/minimax-m3.1-flash`,
context 262144): the turn's prompt grew past the window — provider-counted
peak **321418** tokens (gauge 321.4K/262.1K), request-body estimate ~226K —
the turn never ended (`[length-continue]` kept re-issuing), and the operator
interrupted.

## Evidence

### 1. The trigger ran ONCE per turn; every in-turn request skipped it

`nexus-agent-1794401075.log`:

| time | line | meaning |
|---|---|---|
| 07:45:32 | `[request-build] req=1 session=s-20261107-154139 history_msgs=211` | the **only** message assembly for the turn |
| 07:51:02 | `[request-build] clamped max_tokens 65536 -> 58989 (context 262144, prompt ~201107 tokens)` | in-turn request #1 |
| 07:51:24 | `... prompt ~202411 tokens` | in-turn request #2 |
| 07:51:57 | `... prompt ~212511 tokens` | in-turn request #3 |
| 07:52:41 | `... prompt ~213487 tokens` | in-turn request #4 |
| 07:53:15 | `... prompt ~213945 tokens` | in-turn request #5 |
| 07:53:52 | `... prompt ~214185 tokens` | in-turn request #6 |
| 07:54:37 | `... prompt ~226053 tokens` | in-turn request #7 |
| 07:55:21 | `... prompt ~226105 tokens` | in-turn request #8 + `[length-continue]` |

The two `[request-build]` texts come from different files: the `req=…`
line is `src/core/llama_client.cpp:4014` (the assembly path); the
`clamped …` line is `src/core/build_request_body.cpp` (every request).

So: **one assembly, eight in-turn requests, zero further trigger checks.**

### 2. Code: the check lives in message assembly, not on the request loop

- `src/core/llama_client.cpp:4046` — `planCompaction(...)` (async) — the only
  async call site; it sits inside the first-entry assembly block
  (`if (!req.perRequestRotator)`, the same shape qt-irc-test has).
- `src/core/llama_client.cpp:1952` — `planCompaction(...)` (sync `generate()`)
  — evaluated once per `generate()` call, i.e. once per turn there too
  (the sync tool loop lives inside `generate()`).
- `src/core/llama_client.cpp:5137` / `:5142` — the **tool-round** path
  appends `priorAssistant` + `resultsMsg` to the existing `req.messages`
  and re-issues. No trigger check.
- `src/core/llama_client.cpp:4575` / `:4591` — the **length-continue** path
  appends an echo + nudge and re-issues. No trigger check.
- `src/core/llama_client.cpp:3824` — `salvageFromContextOverflow(...)` is the
  **reactive** guard: it only runs when the provider answers 400
  `context_length`. NIM accepted these requests, so it never ran.

### 3. The DB agrees

`compactions` table: **2 rows ever** — `s-20261020-162222` (2026-10-26) and
`gauge-check` (2026-10-31 14:35). Compaction has not fired since 2026-10-31,
and both firings were turn-start assemblies.

### 4. The measured baseline (2026-10-31 plan) is necessary but not sufficient

`plans/2026-10-31-measured-prompt-baseline-compaction.md` fixed the
*number* (provider-reported usage as the baseline instead of chars/4). That
number only matters **if a check runs**. At 07:45:32 the estimate was still
under the trigger (≈196K < 209715), so the check correctly declined; the
context then crossed the trigger during the tool rounds, where no check
exists.

## Root cause

**The compaction trigger is a property of the message assembly, but the
context grows during the turn.** Every in-turn request (tool round,
length-continue) appends to the live `req.messages` and re-issues without
re-evaluating the budget, so a tool-heavy turn sails past the window. The
reactive 400 salvage is the only other guard, and it only fires when the
provider rejects the request.

This is a **design-shape** bug, not a threshold bug: the thresholds in
`src/core/context_compaction.h` were never reached because the comparison
was never made.

## Reference survey (durable notes)

Recorded per codebase in `plans/reference-notes/` (updated 2026-11-11):
`deepseek-harness.md`, `kimi-code.md`, `claude-code.md`, `qt-irc-test.md`.

| codebase | where the check lives | per-request? | token source |
|---|---|---|---|
| deepseek-harness | `agent/pre-step` hook (`packages/compaction/compaction-basic/src/index.ts:158-176`), fired once per LLM request in the agent loop (`packages/core/agent-loop/src/agent.ts:315-367`) | **yes** | measured provider usage anchor + chars/4 delta (`packages/llm/token-meter/src/index.ts:146-191`) |
| kimi-code | `onWillBeginStep` hook (`packages/agent-core-v2/src/agent/fullCompaction/fullCompactionService.ts:186-197`) | **yes** | measured anchor + chars/4 delta (`.../tokenCounting/tokenCountingAgentModel.ts:86-99`) |
| claude-code | top of the query-loop iteration, one line above the API call (`src/query.ts:453-468`) | **yes** | measured usage + estimate of the delta (`src/utils/tokens.ts:201-261`) |
| qt-irc-test | inside message assembly, first entry only (`src/bot/llama_client.cpp:2890-2936`) | **no** | chars/4 estimate only |

Structural takeaway: **the budget check is a pre-request hook on the
per-request iteration of the agent loop, not a step inside message
assembly.** qt-irc-test is the counter-example — and it is the shape we
inherited.

Threshold shapes (for the port decision):

- deepseek-harness: `threshold = min(window * 0.8, window - reservedCompletion - 65536)`
  (`packages/compaction/compaction-basic/src/config.ts:153-217`) — the same
  0.8 ratio + 65 536 headroom we already have.
- kimi-code: `triggerRatio 0.85`, `reservedContextSize 50_000`
  (`.../fullCompaction/strategy.ts:18-28, 116-135`).
- claude-code: `effective window - 13_000` (`src/services/compact/autoCompact.ts:28-49`).

## Operator ruling on references

*"we should only use qt-irc-test as reference of the codebase we ported this
agent harness and etc from, and future design, its compaction and etc are not
designed for an agent."*

qt-irc-test is the **port lineage** for the harness/planner shape, but its
compaction policy is an IRC-bot policy: its own header
(`src/bot/context_compaction.h:12-16`) says compaction *"never fires per
tool-exchange (aggressive compaction wiped the model's working memory
mid-task in pkimi and it re-explored forever)"*, and its only mid-turn guard
is a 2 MB body-size **abort**. nexus-agent is an agent with a real tool
loop, so the **behavioral** reference is deepseek-harness / kimi-code /
claude-code; qt-irc-test's rule applies to its own bot workload, not ours.

## Proposed fix (for operator review — not yet implemented)

**The design is a port, not an invention** — every piece names its source:

| piece | our state | port target | source |
|---|---|---|---|
| trigger placement | once per turn (assembly only) | before EVERY request that ships a prompt, foreground between steps | dsh `agent/pre-step`, kimi `onWillBeginStep`, cc query-loop |
| history rows | untyped (id, role, content) | a TYPED projection (message / tool-call / tool-result) — the dsh surface-node idea over our table | dsh `surface.ts` node types |
| tail selection | 32 rows (a count knob) | a token-PRICED tail (16% of the message budget), never splitting a tool-call/result pair | dsh `selectCompactableRange` + `toolPairingBalancedBefore`; cc `adjustIndexToPreserveAPIInvariants` |
| pruner | string-matched, wired only into the reactive salvage | structural identification, wired BEFORE the threshold check on every request | dsh `compaction-tool-result-pruner` |
| summarizer | standalone `generateRaw` (re-prefills everything) | a FOREGROUND specialized compaction agent: replay system+tools+the shadowed span byte-identically with the instruction as the FINAL user message (the provider's warm prefix cache is reused), a structured output contract, and a "resume directly" continuation line | dsh `summarizer.ts:25-31` + `buildSummarizationInput`; cc `runForkedAgent` (cache-key surface inherited, tools denied, maxTurns 1) + `getCompactPrompt` |
| the compaction's own overflow | unbounded replay | bound the replay; shed its own head on prompt-too-long (≤3 retries) | cc `truncateHeadForPTLRetry` |
| durable boundary | EXISTS (the `compactions` table + `trimCovered`) | keep | opencode |
| consolidation + shrink guard | EXISTS | keep | opencode / dsh |

**Build order** (each step TDD: RED → GREEN, then the clean gate):

1. The typed history projection (the seam the rest needs).
2. The per-request trigger (the actual bug) + the foreground placement.
3. The token-priced tail + the tool-pairing invariant (drop the 32-row knob).
4. The structural pruner, wired before the check.
5. The foreground compaction agent (the prefix-identical replay + the output
   contract + the self-truncation).
6. SEPARATE PLAN (later): the automatic capture/distill — claude-code's
   background session-memory distiller, qt-irc-test's finished-session ledger
   worker, REA's record shape + Ghidra's LSH sketch for the KV
   (`plans/2026-10-29-ghidra-rea-capability-port.md` Task B).

**Tests** (TDD, RED first):

1. unit: the typed projection (the kinds; the tool-call/tool-result pairing
   balance; the token price) — pure, ctest.
2. unit: the trigger decision per request (the occupancy vs the trigger; the
   prune-before-check order).
3. unit: the span selection (the priced tail; never splitting a pair).
4. unit: the rebuild/re-derivation (the compacted shape ships the checkpoint
   + the rows after the boundary + the current turn's rows).
5. wiring: a multi-round turn where the occupancy crosses the trigger
   **between** rounds must ship a compacted second request (the seam the
   current test suite has zero coverage for — `tests/test_context_compaction.cpp`
   only covers the pure planner).

## What is still qt-irc-test-shaped in our own code

The 2026-10-25 memory-system fixes and the 2026-10-31 measured baseline already
adapted the *checkpoint* half to the agent shape: the durable `compactions`
table + `trimCovered()` (the opencode boundary-read model), the consolidating
update, the shrink guard, the persist gate, the provider-measured baseline.
Those are agent-shaped and stay.

What is still the verbatim bot port lives in `src/core/context_compaction.h`:

1. **The verbatim tail is a MESSAGE-COUNT knob** — `kKeepRecentVerbatim = 32`
   rows (context_compaction.h:43, used at :242). The file's own header claims
   *"gated on TOKEN BUDGET, never message count"*, yet the tail that protects
   the live task is 32 *rows*: with fat tool-result rows that tail can be
   100K+ tokens, with tiny rows it is nothing. dsh prices the tail in tokens
   (`retainTokens = messageBudget * retainRatio` = 0.16,
   `packages/compaction/compaction-basic/src/config.ts:191-197`).
2. **No tool-call/result pairing invariant.** The cut is an arbitrary row
   index (:242-259). Our history stores an assistant row carrying a
   `tool_calls` array and its tool results as separate user rows
   ("Tool result for …"), so a cut between them ships an ORPHANED
   `tool_calls` array — the provider rejects it. dsh refuses to split a pair
   (`toolPairingBalancedBefore`, `region.ts:139-143`); claude-code repairs it
   at the API boundary (`ensureToolResultPairing`) and adjusts the index
   (`adjustIndexToPreserveAPIInvariants`).
3. **The pruner identifies tool results by STRING MATCHING**
   (`content.find("\"tool_calls\"")`, `role == "user" && rfind("Tool result")`
   — context_compaction.h:81-83) and is wired ONLY into the reactive 400
   salvage (llama_client.cpp:3853), never before the proactive check. dsh
   identifies the block STRUCTURALLY (the surface node type +
   the tool-call blocks) and prunes BEFORE the threshold comparison.
4. **The summarizer re-prefills everything** — `generateRaw(buildCompactionPrompt(...))`
   (llama_client.cpp:2927) is a standalone call with a hand-built prose
   prompt: no prefix reuse (the provider's warm KV cache is wasted — gap #6
   in `plans/memory-system-gap-analysis.md`), no structured output contract.

The underlying cause of 1–3: our history rows are UNTYPED
(`conversation_history`: id, session_id, role, content). dsh's surface nodes
are typed (`user/message`, `assistant/message`, `tool/result`,
`system/message`) — the typing is what makes the pruner structural and the
pairing rule computable. The port target is a typed projection over our
rows, not a new event log (our `conversation_history` (durable) +
`compactions` (boundary) + `transcript_events` (human transcript) already
play log/surface/transcript's three roles).

## Foreground or background for the compaction agent?

**Foreground, between steps** — every reference does this, and it is the only
answer that prevents the overflow:

- dsh: the `agent/pre-step` hook fires once per LLM request and the agent
  loop AWAITS it (`packages/core/agent-loop/src/agent.ts:315-367`); the
  summarizer is a nested `ctx.llm.stream()` made while the loop is parked
  (`packages/compaction/compaction-basic/src/summarizer.ts:144-180`). No main
  request is in flight — the step just completed.
- kimi-code: `onWillBeginStep` → `await beforeStep()` → `checkAutoCompaction()`
  (`packages/agent-core-v2/src/agent/fullCompaction/fullCompactionService.ts:186-197, 497-522`).
- claude-code: `await deps.autocompact(...)` at `src/query.ts:453-468`,
  immediately before `callModel`.

The compaction exists to shrink the context BEFORE the next request is
built; a concurrent compaction would let the next request ship the oversized
context anyway. Two consequences for us:

- The compaction call must be bounded: it replays the shadowed span, so it
  must fit the window (span + system + tools), and it needs the
  prompt-too-long self-truncation claude-code has
  (`truncateHeadForPTLRetry`, `src/services/compact/compact.ts:243-291`,
  ≤3 retries, shedding its own head).
- Our worker is a curl-multi batch: the compaction runs as a nested request
  while the loop is parked, and any OTHER in-flight request (a model-list
  fetch) keeps being pumped — no new thread, no stalled batch.

## In-progress turns, queued prompts, steers when the compaction fires

The compaction happens BETWEEN steps of the current turn, so:

- **The current step survives by construction.** dsh's span selection starts
  at the first non-system node and keeps a priced recent tail, and never
  splits a tool-call/result pair — the step's assistant message and its tool
  results are at the tail, so they are outside the span. claude-code instead
  captures them in the summary ("8. Current Work", "9. Optional Next Step")
  and tells the model to *"Continue the conversation from where it left off …
  Resume directly"* (`src/services/compact/prompt.ts:66-77`,
  `getCompactUserSummaryMessage` :337-374).
- **A steer** (Ctrl+S) is appended at the next step boundary — it is the
  NEWEST user row, always in the verbatim tail, never inside the span. Order:
  compact, then append the steer.
- **Queued prompts** (the UI FIFO) are not in the context yet → untouched by
  the compaction; they dispatch at turn end and inherit the compacted context.
- **The human transcript is untouched** — the compaction changes the CONTEXT
  (the request-shape projection), not the durable rows (the covered rows are
  never deleted) and not `transcript_events` (the UI replay).

## Open questions for the operator

Resolved 2026-11-11: (1) keep the current trigger shape (0.8 ratio + 65 536
headroom — the dsh shape); (2) YES, adopt the model-free tool-result prune
stage; (3) the rebuild/re-derivation design is the implementer's call.

Still open:

1. **Threshold**: keep the current 0.8 ratio + 65 536 headroom (deepseek
   shape, already implemented), or move to 0.85 (kimi) / 85 % of the window
   as the operator stated ("auto compacting at 85% context window")?
2. **Tool-result pruning**: deepseek-harness prunes oversized tool results
   *before* summarizing (model-free, cheap); ours would jump straight to the
   LLM summary. Adopt the prune stage?
3. **Cost**: the check now runs per request — the occupancy number must be
   maintained incrementally (anchor + delta) rather than recomputed from
   scratch; confirm the anchor stays the provider-reported usage.
