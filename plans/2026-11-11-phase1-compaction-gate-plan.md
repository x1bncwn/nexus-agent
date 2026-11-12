# Phase 1 — the compaction gate (opencode's shape) — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Auto-compaction fires before EVERY prompt-shipping request (not once per turn), at opencode's threshold (85% of the window), keeping opencode's token-priced tail (15k tokens) — so a long tool round can no longer run the context past the window.

**Architecture:** The planner (`src/core/context_compaction.h`, header-only, pure) adopts opencode's ceiling and tail rules. The engine (`src/core/llama_client.cpp`) calls the planner at every request boundary instead of only in the first-entry message assembly, and rebuilds the request's message array from the in-memory conversation when a compaction lands. The request carries a parallel row-id vector so the checkpoint's `covers_id` still names a real database row.

**Tech Stack:** C++17, CMake/Ninja, jsoncpp, SQLite3 (the `compactions` table), the existing header-only planner + plain-assert unit tests.

**Spec:** `plans/2026-11-11-memory-system-redesign-spec.md` (Phase 1) — plus the operator's 2026-11-11 ruling: opencode is the behavioral reference for the trigger and the tail (`packages/core/src/session/compaction.ts`, `packages/core/src/session/runner/llm.ts:214`).

## Global Constraints

- The compaction fires at **85%** of the window: `ceiling = window - max(floor(window * 0.15), 16000)`. **No reserved-output subtraction, no halving of the window** (operator ruling, 2026-11-11).
- The verbatim tail is a **token budget**: `keep.tokens = 15000` (configurable). **No row-count knob** (`kKeepRecentVerbatim` is deleted).
- The gate runs **before every request that ships a prompt** — the first request of a turn, every tool round, every length-continue.
- The tail always starts at a **user message** (an assistant's tool calls and their results stay together — opencode's `recentStart`).
- A compaction never fails a turn: the summarizer's failure ships the previous shape.
- The committed checkpoint's `covers_id` MUST name a real `conversation_history` row id; the shadowed rows are the rows with `id <= covers_id`.
- Doxygen-style comments only (`///` for members, `/** */` for banners); 2-space indent; no new third-party dependencies.
- The clean gate before every commit: `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` (31 tests at the start of this plan).

## Review Focus

- A tool round that pushes the context past the ceiling **between two requests of the same turn**: the next request must ship the compacted shape (not the pre-compaction one) — the defect this plan exists to fix.
- A summarizer that returns an empty string, or a summary **not smaller** than the span it shadows: the previous shape ships, the turn continues.
- A conversation whose newest messages alone exceed `keep.tokens`: the newest message is still kept (the tail is never empty).
- A turn whose in-memory messages include rows that are **not** in the database (the length-continue's echo + nudge): the compaction must not drop them and must not set `covers_id` past them.
- A restart right after a compaction: the shape survives (the `compactions` table is the source), and the gauge does not show the pre-compaction peak.

---

### Task 1: The planner — opencode's ceiling and token-priced tail

**Files:**
- Modify: `src/core/context_compaction.h` (the trigger block, the tail selection, the constants)
- Test: `tests/test_context_compaction.cpp`

**Interfaces:**
- Consumes: `nexus::CompactionMsg{ id, role, content }`, `nexus::estimateTokens`, `nexus::measuredOccupancy`.
- Produces:
  - `inline constexpr long long kCompactionKeepTokens = 15000;`
  - `inline constexpr long long kCompactionReserveMin = 16000;`
  - `inline constexpr int kCompactionReserveSharePct = 15;`
  - `inline long long compactionCeiling(long long window, long long bufferTokens);`
  - `inline CompactionPlan planCompaction(const std::vector<CompactionMsg>& history, long long maxContextTokens, long long bufferTokens, long long keepTokens, bool force = false, long long occupancyFloor = -1);`

- [ ] **Step 1: Write the failing tests** in `tests/test_context_compaction.cpp`:

```cpp
// The ceiling: opencode's calculateCeiling — 15% of the window free, 16k
// minimum, and an explicit buffer overrides the share.
CHECK(compactionCeiling(262144, 0) == 222823);   // window - floor(window*.15)
CHECK(compactionCeiling(262144, 0) == 222823);   // 85.0% of the window
CHECK(compactionCeiling(100000, 0) == 84000);    // 15% share, 16k reserve wins
CHECK(compactionCeiling(20000, 0) == 17000);     // 16k reserve does not fit
CHECK(compactionCeiling(262144, 16000) == 246144);  // an explicit buffer wins

// The tail is a TOKEN budget: the newest messages within 15000 tokens, and
// the tail starts at a user message so tool calls stay with their results.
{
  std::vector<CompactionMsg> h;
  h.push_back({1, "user", "old question"});              // 3 tokens
  h.push_back({2, "assistant", "old answer"});           // 3 tokens
  h.push_back({3, "user", "recent question"});            // 3 tokens
  h.push_back({4, "assistant", "recent answer"});         // 3 tokens
  auto plan = planCompaction(h, 1000, 0, 12, /*force=*/true);
  CHECK(plan.toSummarize.size() == 2);   // rows 1 and 2 fall outside 12 tokens
  CHECK(plan.recent.size() == 2);        // rows 3 and 4 are the tail
}
```

Also: a history whose newest message alone exceeds `keep.tokens` still keeps that message (`plan.recent.size() >= 1`); a tail that would begin on an assistant message begins at the preceding user message instead; `planCompaction` no longer accepts a row count (the `keepRecent` parameter is gone — the compiler enforces it).

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_context_compaction && ctest --test-dir build -R context_compaction --output-on-failure`
Expected: FAIL — `compactionCeiling` is undefined; `planCompaction`'s 4th argument is an `int` (rows), so the token-budget call does not compile.

- [ ] **Step 3: Implement the ceiling** in `src/core/context_compaction.h`:

```cpp
/// The compaction ceiling (opencode's calculateCeiling): the window minus
/// the free buffer. `bufferTokens` <= 0 means "unset" — the free buffer is
/// 15% of the window, or RESERVE_MIN when the window is at least twice it.
inline long long compactionCeiling(long long window, long long bufferTokens) {
  if (window <= 0) return 0;
  if (bufferTokens > 0) return window - bufferTokens;
  const long long share = (window * kCompactionReserveSharePct) / 100;
  const long long reserve = window >= 2 * kCompactionReserveMin ? kCompactionReserveMin : 0;
  return window - std::max(share, reserve);
}
```

- [ ] **Step 4: Implement the token-priced tail** — change `planCompaction`'s 4th parameter to `long long keepTokens`, delete the `kKeepRecentVerbatim` constant, and select the tail as: walk the history from the newest backwards while the cumulative `estimateTokens(content)` fits `keepTokens` (always keep the newest message), then move the tail's start **back to the nearest preceding `user` row** (so an assistant's tool calls stay with their results). The span is everything before the tail.

- [ ] **Step 5: Run the planner tests**

Run: `cmake --build build --target test_context_compaction && ctest --test-dir build -R context_compaction --output-on-failure`
Expected: PASS.

- [ ] **Step 6: Commit**

```bash
git add src/core/context_compaction.h tests/test_context_compaction.cpp
git commit -m "compaction planner: opencode's 85% ceiling and a 15k-token tail"
```

---

### Task 2: The gate before EVERY request

**Files:**
- Modify: `src/core/llama_client.h` (the request struct's row-id vector)
- Modify: `src/core/llama_client.cpp` (the compaction block extraction, the per-step call sites, the rebuild)
- Modify: `src/core/context_compaction.h` (the pure shape composer)
- Test: `tests/test_context_compaction.cpp` (the composer)

**Interfaces:**
- Consumes: Task 1's `planCompaction` + `compactionCeiling`; `nexus::measuredOccupancy`; the existing `LlamaClient::compactedHistorySummary(sessionId, messages, previousSummary)`.
- Produces:
  - `inline std::vector<CompactionMsg> composeCompactedShape(const std::vector<CompactionMsg>& tail, const std::string& summary);` — the pure rebuild: the summary as a `role=user` message with `id = 0`, followed by the tail, unchanged.
  - `ContextManager::addMessage(...)` returns the new row's id (`long long`, `0` on failure) — the callers that ignore it are unaffected.
  - `InflightRequest::msgRowIds` — `std::vector<long long>`, index-aligned with `InflightRequest::messages`; `0` = "not a database row" (the system prompt, the checkpoint summary, the length-continue's echo + nudge).

- [ ] **Step 1: Write the failing test** in `tests/test_context_compaction.cpp`:

```cpp
// The rebuild after a compaction: the summary replaces the shadowed span,
// the tail survives verbatim, and the summary carries no row id.
{
  std::vector<CompactionMsg> tail;
  tail.push_back({3, "user", "keep me"});
  auto shape = composeCompactedShape(tail, "SUMMARY");
  CHECK(shape.size() == 2);
  CHECK(shape[0].role == "user" && shape[0].content == "SUMMARY" && shape[0].id == 0);
  CHECK(shape[1].id == 3 && shape[1].content == "keep me");
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_context_compaction && ctest --test-dir build -R context_compaction --output-on-failure`
Expected: FAIL — `composeCompactedShape` is undefined.

- [ ] **Step 3: Implement `composeCompactedShape`** in `src/core/context_compaction.h` (header-only, pure):

```cpp
/// The shape to ship after a compaction: the summary (one user-role
/// message, no row id) followed by the tail, unchanged.
inline std::vector<CompactionMsg> composeCompactedShape(
    const std::vector<CompactionMsg>& tail, const std::string& summary) {
  std::vector<CompactionMsg> shape;
  shape.reserve(tail.size() + 1);
  shape.push_back({0, "user", summary});
  for (const auto& m : tail) shape.push_back(m);
  return shape;
}
```

- [ ] **Step 4: Make `addMessage` return the row id** — `src/core/context_manager.{h,cpp}`: `addMessage` returns `sqlite3_last_insert_rowid()` (0 when the insert fails). Existing callers are unaffected.

- [ ] **Step 5: Track the row ids in the request** — add `std::vector<long long> msgRowIds;` to `InflightRequest` (`src/core/llama_client.h`), and keep it aligned with `messages` at every append site in `src/core/llama_client.cpp`:
  - the first-entry build: the system message → `0`; the checkpoint summary → `0`; each history row → its `id`; the user prompt → the id returned by its `addMessage` call (0 when the persist failed);
  - the tool round (`ToolCallPending`): the assistant echo and the tool-results message → the ids returned by their `addMessage` calls;
  - the length-continue's echo + nudge → `0` (they are never persisted);
  - the steer drain → the ids returned by its `addMessage` calls.

- [ ] **Step 6: Extract the compaction block into a method** — `bool LlamaClient::compactIfNeeded(InflightRequest& req, const std::string& systemContent)` in `src/core/llama_client.cpp`:
  1. build the conversation view from `req.messages` (skipping index 0, the system message) with the ids from `req.msgRowIds`;
  2. the occupancy = `measuredOccupancyFloor(...)` (the provider's measured baseline anchored to the last shipped row) + the estimated tokens of the id-0 (unpersisted) messages;
  3. `plan = planCompaction(view, req.cfgSnap.maxContextTokens, req.cfgSnap.reservedContextTokens, kCompactionKeepTokens, false, occupancyFloor)`;
  4. if `!plan.needed` return false;
  5. summarize `plan.toSummarize` via `compactedHistorySummary(req.sessionIdSnap, overflowMsgs, previousSummary)`;
  6. guard: the summary must be non-empty and smaller than the span (`nexus::summaryIsSmaller`) — otherwise return false (the previous shape ships);
  7. `covers_id` = the last **non-zero** row id in `plan.toSummarize` (the database rows actually shadowed); if there is none, return false. The id-0 messages inside the span reach the model through the summary itself — they are never claimed by `covers_id`;
  8. `ctxManager_->recordCompaction(sessionId, summary, covers_id, before, after)` — on failure return false;
  9. rebuild `req.messages` = [the system message] + `composeCompactedShape(plan.recent, summary)` and rebuild `req.msgRowIds` to match;
  10. return true.

- [ ] **Step 7: Call the gate at every request boundary**:
  - the first-entry build (`llama_client.cpp:4024`'s block) — replace the inline compaction block with `compactIfNeeded(req, systemContent)`; the tail/verbatim assembly that follows stays;
  - the tool round (`ToolCallPending`, right before `drainSteers(req.messages)` at ~5170) — call `compactIfNeeded(req, req.messages[0]["content"].asString())` (the system prompt is already in `req.messages[0]`; do not re-compose it);
  - the length-continue (`~5277`, before the re-arm) — same call.
  - The gate must run **before** the steer drain, so a settle notice that arrives with the compaction is appended to the compacted shape.

- [ ] **Step 8: Run the unit tests**

Run: `cmake --build build --target tests && ctest --test-dir build -R "context_compaction|token_accounting"`
Expected: PASS.

- [ ] **Step 9: Live-test the gate** (the operator's rule: a change that touches the request path needs a live check against the fake server):
  - start the fake SSE server (`scripts/loadtest/fake_sse_server.py`, `MODE=tool`) with a small `max_context_tokens` in `scripts/loadtest/config.loadtest.json` (the loadtest DB only — never the production DB);
  - run the agent, prompt a tool loop long enough to cross the ceiling;
  - verify in the log that a `[compaction] checkpoint recorded:` line appears **between two requests of the same turn** (the gate fired mid-turn) and that the following request's `body_len` is smaller than the previous one's.
  - Capture the pane (`tmux capture-pane`) and eyeball it.

- [ ] **Step 10: Commit**

```bash
git add src/core/llama_client.h src/core/llama_client.cpp src/core/context_compaction.h src/core/context_manager.h src/core/context_manager.cpp tests/test_context_compaction.cpp
git commit -m "compaction gate: check before every request, not once per turn"
```

---

### Task 3: The gauge's post-compaction occupancy

**Files:**
- Modify: `src/core/llama_client.cpp` (the reset after a compaction)

**Interfaces:**
- Consumes: the request body that the next flight serializes (`Json::writeString` of the request body).
- Produces: the peak gauge (`usageTotals_.peakWindowTokens`) reflects the shape that is actually shipped.

- [ ] **Step 1: Change the reset's basis** — `resetWindowPeak()` currently derives the compacted occupancy from `estimateTokens` over the raw row contents (the 2026-11-11 live run: the gauge read 36% while the provider counted the same request at 71% — the raw-text chars/4 estimate ignores the JSON escaping and the tool schemas). After a compaction, set the peak from the **serialized shape**: the request body's length / 4 (the body carries the system prompt, the tools and the messages, escaped exactly as the provider sees them), applied when the body is built (the body length is known at that point).

- [ ] **Step 2: Verify the gauge's monotonicity rules still hold** — the peak only falls at a compaction / a session switch / a model switch; the next response's provider count raises it to the truth (`noteUsage_` keeps the max).

- [ ] **Step 3: Run the tests**

Run: `cmake --build build --target tests && ctest --test-dir build -R "token_accounting|context_compaction"`
Expected: PASS.

- [ ] **Step 4: Commit**

```bash
git add src/core/llama_client.cpp
git commit -m "context gauge: measure the compacted shape from the shipped body"
```

---

### Task 4: The buffer knob

**Files:**
- Modify: `src/config.h`, `src/config.cpp`, `src/core/provider.h`, `src/core/llama_client.h`
- Modify: `schemas/config.schema.json`, `config.example.json`

**Interfaces:**
- Produces: `inference.compaction_buffer_tokens` (integer, default 0 = unset) — the tokens kept free below the model's limit. `0` means opencode's default (15% of the window, minimum 16000).

- [ ] **Step 1: Rename the knob and change its default** — `reserved_context_tokens` (whose "subtract the reserve from the window" semantics the operator rejected) becomes `compaction_buffer_tokens`; the `LlamaConfig`'s default becomes `0` (unset → the 15% share) instead of `16384`.

- [ ] **Step 2: Update the schema and the example** — `schemas/config.schema.json` and `config.example.json`: replace the `reserved_context_tokens` entry with `compaction_buffer_tokens` (integer, minimum 0, default 0, described as "tokens kept free below the model's limit; 0 = 15% of the window, minimum 16000").

- [ ] **Step 3: Verify the loader** — `src/config.cpp` reads `inference.compaction_buffer_tokens` into `cfg.reservedContextTokens` (the field keeps its name; the semantics are the buffer). A config that still sets `reserved_context_tokens` logs a warning and is ignored.

- [ ] **Step 4: Run the tests + the build**

Run: `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`
Expected: all 31 tests pass.

- [ ] **Step 5: Commit**

```bash
git add src/config.h src/config.cpp src/core/provider.h src/core/llama_client.h schemas/config.schema.json config.example.json
git commit -m "config: compaction_buffer_tokens replaces the reserved-output subtraction"
```

---

## The open items this plan does NOT cover (Phase 2+)

- The typed event log, the surface fold, the projection, the backfill (`plans/2026-11-11-memory-system-redesign-spec.md`, Phase 2).
- The native tool-call/result pairing on the wire (Phase 3).
- The record store, the LSH sketch, the distiller thread, the seed snapshot (Phase 4).
- The settle notice's final type (`developer/message` instead of a user-role message) — the routing itself landed in `src/core/settle_route.h` (2026-11-11).
