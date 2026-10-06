# P3 — Parallel Subagents — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** N same-round subagent tool_calls execute concurrently (wall-clock ≈ slowest child), each result carrying its token budget, bounded by config, zero new threads.

**Architecture:** The child LlamaClient instances (one per child, existing pattern) drive their turns through the SAME async engine machinery the parent's mailbox loop uses — externally steppable via a new additive API (beginTurn / collectWaitFds / nextDeadlineMs / pumpActiveTurn / takeTurnResult), NO admission (the worker's mailbox stays untouched). SubagentRunner gains a union pump (one poll over all children's fds + deadlines) and waves of `subagent.max_parallel`. The engine's tool loop groups same-round subagent calls into one runParallel invocation.

**Tech Stack:** C++17, libcurl (per-child multi handles), jsoncpp. No new deps.

**Spec:** `plans/2026-10-03-p3-parallel-subagents-design.md` (approved). NOTE: the spec says "watchdogs ported into the local wait loop" — the plan UPGRADES that: children run the async engine natively (zombie-SSE low-speed guard, appdata watchdog, retry/rotation, length-continue ALL inherited, zero porting). Ruling recorded in the ledger at execution.

## Global Constraints

- NO new threads anywhere — the union pump runs on the worker thread inside the parent's subagent tool call (actor rule).
- The worker-thread mailbox is NEVER read by child turns: external-drive skips admission entirely (a child pumping on the worker thread must not steal parent messages — the drain-fix contract depends on it).
- Sequential-tools-first: a round's non-subagent tools complete before the subagent wave starts (spec data-flow rule).
- Waves: ceil(N / max_parallel); no refusal. N==1 rides the EXISTING sync `run()` path unchanged (spec parity pin).
- `"Error: ..."` prefix = failure convention for every child failure; per-child isolation (one child failing never aborts siblings).
- Doxygen-style doc comments (`///`, `/** */`) for all new/edited interface docs.
- Clean gate before every commit: `rm -rf build && cmake -B build -G Ninja && cmake --build build --target tests && ctest --test-dir build`.
- Config: `subagent: {max_parallel: 3, max_depth: 1}` — schema entry load-bearing.
- Budgets line shape: `<description> · <in> tok in / <out> tok out` appended per child to the parent-visible result.

## Review Focus

Failure modes the spec implies but no happy-path test pins — each pinned to its owning task:

1. **Child exhausts its tool-iteration bound** (never emits a final envelope) → that child's result is the engine's existing cap error, wave completes. Test in Task 2 (external turn hits the bound → takeTurnResult carries it).
2. **Parent Esc mid-wave** → a cancel hook tears down all children (parity with today's single child). Test in Task 3 (flip the cancel flag mid-pump → children return Error results, pump exits).
3. **max_parallel = 1** → degenerates to sequential waves, still correct. Test in Task 3.
4. **Child HTTP failure at attempt-budget exhaustion mid-wave** → per-child Error envelope, survivors finish. Test in Task 3 (one child's provider 500s always).
5. **Zero subagent calls in a round** → grouping is a no-op (no runner invocation). Test in Task 4.

---

### Task 1: Config knobs — subagent.max_parallel / max_depth

**Files:**
- Modify: `src/config.{h,cpp}`, `schemas/config.schema.json`, `config.example.json`
- Test: `tests/test_mcp_client.cpp` (the config-parse suite lives there; append a `testSubagentConfig()`)

**Interfaces (produces — Task 3 consumes):**

```cpp
// config.h, namespace agent
struct SubagentConfig {
  int maxParallel = 3;
  int maxDepth = 1;
};
// Config gains: SubagentConfig subagent;
```

- [ ] **Step 1: Failing tests** — append `testSubagentConfig()`:
  - full entry `{"subagent":{"max_parallel":5,"max_depth":2}}` → parsed 5/2 (chdir NEXUS_SOURCE_DIR, schema-active pattern);
  - absent key → defaults 3/1;
  - wrong types (`max_parallel: "x"`, negative, zero) → `loadConfig` false (schema: integer, minimum 1);
  - `subagent: {}` → defaults.
- [ ] **Step 2: Run → FAIL** (no member `subagent` in Config — compile error).
- [ ] **Step 3: Implement** — struct + parse + schema (`"subagent": {"type":"object","properties":{"max_parallel":{"type":"integer","minimum":1},"max_depth":{"type":"integer","minimum":0}}}`) + example entry.
- [ ] **Step 4: Run → PASS.** **Step 5: Clean gate + commit** `subagent: config knobs (max_parallel/max_depth) + schema`.

### Task 2: Engine external-drive API (turn core extraction)

**Files:**
- Modify: `src/core/llama_client.{h,cpp}`
- Test: `tests/test_subagent.cpp` (existing — it already links the full engine TU set against the fake server)

**Interfaces (produces — Task 3 depends on these exactly):**

```cpp
// llama_client.h, public (doxygen contract comments per operator rule):
/// External subagent drive (P3): run ONE turn on the caller's thread
/// through the async state machine WITHOUT mailbox admission. The
/// caller (SubagentRunner's union pump) multiplexes many of these.
bool beginTurn(const std::string& prompt);      // inject into inflight_ +
                                                // BuildingBody kick; false if
                                                // a turn is already active
int collectWaitFds(struct pollfd* out, int max);  // active multi sockets
                                                // (NO mailbox fd ever)
long long nextDeadlineMs();                     // min(stall/appdata/retry/
                                                // curl timeout) or -1
bool pumpActiveTurn();                          // the non-admission core:
                                                // perform + stepInflight loop
                                                // + completion processing;
                                                // true while a turn is live
bool turnActive() const;                        // inflight_ non-empty
std::string takeTurnResult();                   // final content once done
                                                // ("" while active); captured
                                                // in the Done path when the
                                                // request came from beginTurn
```

- Internal refactor: `processAsyncBatch`'s body AFTER the admission block becomes `pumpCore()` (private); `processAsyncBatch` = admission + pumpCore; `pumpActiveTurn` = external-mode pumpCore (completion capture into `externalResult_` instead of mailbox reply emission). The multi handle: init on first beginTurn (the child instance owns it).
- [ ] **Step 1: Failing tests** (append to test_subagent.cpp; fake server `MODE=tool`):
  1. Parity: one child LlamaClient via beginTurn/pump vs a second via sync `generate()` — same final text for the same prompt (two separate instances, fake server tool mode).
  2. Multi-iteration: the child's turn includes a tool call (the engine's ToolCallPending re-arm) — external path completes with the post-tool reply.
  3. Iteration-cap: fake server always returns tool_calls (`MODE=toolloop` — new, never a final) → takeTurnResult carries the engine's iteration-bound Error, pumpActiveTurn eventually returns false.
  4. `collectWaitFds` returns 0 fds before beginTurn, ≥1 while InflightHTTP.
  5. nextDeadlineMs returns -1 with no active turn.
- [ ] **Step 2: Run → FAIL** (no member beginTurn).
- [ ] **Step 3: Implement** per the interface + refactor notes.
- [ ] **Step 4: Run → PASS** (existing test_subagent cases still green — the sync path is untouched).
- [ ] **Step 5: Clean gate + commit** `llama_client: external-drive turn API (pumpCore extraction, no admission)`.

### Task 3: SubagentRunner::runParallel — union pump + waves + budgets

**Files:**
- Modify: `src/tools/subagent.{h,cpp}`
- Test: `tests/test_subagent.cpp`

**Interfaces (produces — Task 4 consumes):**

```cpp
// subagent.h
struct ChildRequest { std::string callId; std::string description;
                      std::string prompt; };
struct ChildResult {  std::string callId; std::string body;
                     bool ok = false;
                     long long tokensIn = 0, tokensOut = 0; };
// SubagentRunner:
std::vector<ChildResult> runParallel(std::vector<ChildRequest> children,
                                     const std::atomic<bool>& cancel);
// Config plumb: setMaxParallel(int) / setMaxDepth(int) setters; the
// existing run() refusals move to maxDepth_ (config default 1 = today).
```

- Union pump: loop { union collectWaitFds of the wave's live children; timeout = min(nextDeadlineMs) − now; poll; for each child with activity or expired deadline: pumpActiveTurn() }; a child finishing → record ChildResult (takeTurnResult, usage counters → tokensIn/Out); wave done → next wave. `cancel` checked each loop top: abort children (each instance's cancel path) → Error results, return.
- Child construction: same pieces as `run()` today (own LlamaClient instance, child manifest tools via the shared ToolManager, ToolEventForwarder, depth gate before dispatch).
- Budgets: read the child instance's usage totals after the turn (existing usage counting; add a `usageTotals()` accessor on LlamaClient if none is public).
- [ ] **Step 1: Failing tests** (fake server needs `MODE=subparallel`: stamps every request arrival to a file, sleeps 2s server-side per child request; ThreadingHTTPServer already serves concurrent arrivals):
  1. **Overlap proof**: runParallel with 3 children → wall-clock < 2×2s (serial would be ≥6s); the stamp file shows 3 arrivals within ~500ms of each other.
  2. **Waves**: 5 children, maxParallel 3 → stamps show 3 then 2.
  3. **maxParallel=1**: 2 children → serialized stamps (gap ≥ 2s).
  4. **Failure isolation**: one child's provider 500s (`MODE` variation or a second fake port serving 500) → that ChildResult ok=false Error text; siblings ok=true.
  5. **Cancel**: flip the cancel atomic mid-pump → both children Error, runParallel returns.
  6. **Budgets**: ChildResult tokensIn/Out > 0 with the fake server's usage payload.
  7. **Depth refusal**: maxDepth 0 → every ChildResult is the existing refusal envelope, no requests hit the server.
- [ ] **Step 2: Run → FAIL.** **Step 3: Implement.** **Step 4: Run → PASS** (existing single-child test still green). **Step 5: Clean gate + commit** `subagent: runParallel — union pump, waves, budgets, isolation`.

### Task 4: Engine grouping shim — same-round subagent calls

**Files:**
- Modify: `src/core/llama_client.cpp` (the tool loop), `src/agent.cpp` (plumb `subagent` config into SubagentRunner setters)
- Test: `tests/test_subagent.cpp`

**Interfaces:** consumes Task 3's `runParallel`; the tool loop's per-round dispatch: sequential tools first (in envelope order, as today), then ONE `runParallel` for all subagent entries; results placed back per call id in the same round's tool-result history. N==1 → the EXISTING `run()` path (spec parity).

- [ ] **Step 1: Failing tests** (harness envelope with mixed calls — extend the fake server `MODE=mixedcall`: one envelope with [grep, subagent A, subagent B], then a final reply):
  1. N==1 parity: envelope with one subagent call → identical result shape to the pre-change path (sync run()).
  2. Grouping: [grep, subagent, subagent] → grep result present; both subagent results present; both children's requests stamp concurrent (server file) — grouped, one wave.
  3. Zero subagent calls (plain tool round) → no-op (regression: existing toolcall-mode tests stay green).
- [ ] **Step 2: Run → FAIL.** **Step 3: Implement** (the loop change is surgical: partition each round's parsed tool_calls; run non-subagents inline; collect subagents; one runner call; merge results by id). **Step 4: Run → PASS.** **Step 5: Clean gate + commit** `engine: same-round subagent grouping (sequential tools first, one wave)`.

### Task 5: Attribution, budgets in the result, live E2E, docs

**Files:**
- Modify: `src/agent.cpp` (child ToolEvent forward gains `[<desc ~24ch>]` prefix; SubagentRunner config plumb if not in Task 4), `src/tools/subagent.cpp` (result string: per-child `<description> · <in> tok in / <out> tok out` lines above the bodies), `scripts/loadtest/fake_sse_server.py` (subparallel/mixedcall/toolloop modes landed with their tasks), `AGENTS.md`
- Live: tmux run (repo rule — tool-result rendering touched)

- [ ] **Step 1: Result formatting** — per-child budget lines in the parent-visible result string (unit-pinned in Task 3's budget test; here only the string assembly).
- [ ] **Step 2: Attribution prefix** — the child ToolEvent forward tags rows `[<desc>]`; unit-pin: forwarded event's toolName carries the prefix (extend the existing forward test if present, else a small one in test_subagent).
- [ ] **Step 3: Live tmux** — boot the real app with `MODE=mixedcall`, submit a prompt; capture: `[desc]`-prefixed child rows interleaved, the `↳` preview carrying budget lines, eyeball, THEN commit.
- [ ] **Step 4: AGENTS.md** — subagent section: parallel posture, knobs, the no-admission/no-threads invariants, the sequential-tools-first rule.
- [ ] **Step 5: Full clean gate + both mcp e2e + commit** `subagent: P3 complete — attribution, budgets, live E2E, docs`.

## Post-plan notes

- The watchdog-porting sentence in the spec is superseded (children inherit the async engine's guards natively) — ledger at execution.
- Esc semantics: the parent turn's existing cancel flag is passed as `cancel` to runParallel; no new cancellation surface.
- P5 (transcript tables/grouping/ctrl+o) is next after this; nothing in P3 blocks it.
