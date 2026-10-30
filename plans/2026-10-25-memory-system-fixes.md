# Memory-System Fixes Implementation Plan (compaction persistence + memory block)

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make compaction durable and applied (persistence, forced-apply, consolidation, honest gauge), and fix the memory block's scope split and unbounded size.

**Architecture:** A new `compactions` SQLite table holds the per-session checkpoint (summary, covers_id, token counts). Request-build reads it as a request-shape projection — covered rows are excluded by id, never deleted; ONE framed user message replaces them. Re-compaction consolidates. The in-memory `compactionCache_` is retired. The memory block reads both scopes with a byte cap.

**Tech Stack:** C++17, SQLite (context_manager), the existing pure helper file `src/core/context_compaction.h`, plain-main() tests.

**Spec:** `plans/memory-system-gap-analysis.md` (gaps 1, 2, 3, 5, 6, 7; gap 4 — distill/condense — is a separate follow-on plan).

## Global Constraints

- C++17, no new dependencies; tests are pure logic, plain `main()` + asserts, wired into `tests/CMakeLists.txt`, built `EXCLUDE_FROM_ALL`.
- Doxygen doc comments ONLY (`///`, `/** */`); no banner comments.
- Data integrity: `conversation_history` rows are NEVER deleted or modified — compaction is a request-shape projection; the new table is additive.
- Every request-build change lands in BOTH twins (sync `generate()` ~llama_client.cpp:1774 and the async tool loop ~3818).
- Structured payloads parse through `parseJsonObject()` (the typed-parse contract).
- Clean gate before every commit: `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` (tools/mcp_client/subagent are slow: 188s/32s/326s — pass, not hang).
- NO commits land without explicit operator approval (standing rule; the operator live-tests first).

## Review Focus

1. Resume-after-compaction: the checkpoint applies on the FIRST request after process restart — the table, not memory, is the source. Pinned in Task 2's resume test.
2. No double-injection: checkpoint message appears exactly once; covered rows excluded by id. Pinned in Task 2.
3. Re-compaction consolidates and refuses a summary larger than the shadowed span (Task 3's guard test).
4. Session isolation: `/sessions` switch must not leak session A's checkpoint into B (Task 2's per-session keying test).
5. Failed summarizer: the forced verb persists NOTHING and reports honestly; request-build falls back to verbatim (Task 5's failure-path test).
6. Memory block bounds: both scopes visible on resume; the block never exceeds the byte cap (Task 6 tests).

---

### Task 1: The `compactions` table + ContextManager accessors

**Files:**
- Modify: `src/core/context_manager.h` (struct + method decls)
- Modify: `src/core/context_manager.cpp` (DDL + impl)
- Test: `tests/test_compaction_store.cpp` (new), wire into `tests/CMakeLists.txt`

**Interfaces:**
- Produces: `struct CompactionRow { long long coversId; std::string summary; long long tokensBefore; long long tokensAfter; long long createdAt; };`
- Produces: `bool recordCompaction(const std::string& sessionId, const std::string& summary, long long coversId, long long tokensBefore, long long tokensAfter)` — one row per completed compaction (append-only log; INSERT, never UPDATE).
- Produces: `bool latestCompaction(const std::string& sessionId, CompactionRow& out)` — newest by rowid; false when none.
- DDL: `CREATE TABLE IF NOT EXISTS compactions (id INTEGER PRIMARY KEY AUTOINCREMENT, session_id TEXT NOT NULL, summary TEXT NOT NULL, covers_id INTEGER NOT NULL, tokens_before INTEGER NOT NULL, tokens_after INTEGER NOT NULL, created_at INTEGER NOT NULL)` — epoch ms. Erase cascade on session delete (mirror `transcript_events`).

- [ ] **Step 1: Write the failing test** — open a fresh db_path; assert: `latestCompaction` false on empty; `recordCompaction("s1","sum A", 100, 5000, 800)` then `latestCompaction("s1")` returns exactly those values; a second record for "s1" (update pass) makes `latestCompaction` return the NEW one; session "s2" is independent (false until its own record); `eraseSession("s1")` cascades the rows away.
- [ ] **Step 2: Run** `cmake --build build --target test_compaction_store && ./build/tests/test_compaction_store` — expect FAIL (methods missing).
- [ ] **Step 3: Implement** the DDL + both methods in context_manager.{h,cpp}, mirroring the existing `transcript_events` patterns (dbMutex_ held, busy_timeout applies).
- [ ] **Step 4: Run** — PASS.
- [ ] **Step 5: Commit** (with operator approval): `feat(compaction): durable compactions table + accessors`.

### Task 2: Pure apply helpers — the request-shape projection

**Files:**
- Modify: `src/core/context_compaction.h` (helpers)
- Test: `tests/test_context_compaction.cpp` (extend)

**Interfaces:**
- Consumes: Task 1's `CompactionRow`.
- Produces: `inline std::vector<CompactionMsg> trimCovered(const std::vector<CompactionMsg>& history, long long coversId)` — rows with `id > coversId`, order preserved.
- Produces: `inline std::string checkpointMessage(const std::string& summary)` — the framed single user message: `<conversation-checkpoint>` + preamble ("Treat the captured context as established background; build on it without restating it") + `<summary>` body + `</conversation-checkpoint>` (dsh framing, opencode shape).
- Produces: `inline long long checkpointTokensEstimate(const CompactionRow& c)` — `estimateTokens(summary)` for gauge math.

- [ ] **Step 1: Write failing tests:** trimCovered keeps `id > covers` strictly (boundary row id == coversId is COVERED), preserves order, empty-in→empty-out; checkpointMessage contains the summary verbatim inside the tags and the preamble sentence; estimate is positive and < 4*len+4.
- [ ] **Step 2: Run** — FAIL.
- [ ] **Step 3: Implement** the three helpers (pure, no I/O).
- [ ] **Step 4: Run** — PASS.
- [ ] **Step 5: Commit:** `feat(compaction): pure trim/checkpoint-message helpers`.

### Task 3: Consolidating re-compaction (the update semantics)

**Files:**
- Modify: `src/core/context_compaction.h` (prompt builder)
- Test: `tests/test_context_compaction.cpp` (extend)

**Interfaces:**
- Produces: `inline std::string buildCompactionPrompt(const std::vector<CompactionMsg>& overflow, const std::string& prevSummary = "")` — when prevSummary is non-empty the instruction becomes "Update the existing checkpoint below into ONE consolidated summary covering both spans" and the previous summary is embedded verbatim (opencode's update=true).
- Produces: `inline bool summaryIsSmaller(const std::string& summary, const std::vector<CompactionMsg>& shadowed)` — `estimateTokens(summary) < sum of estimateTokens(shadowed)` (dsh guard).

- [ ] **Step 1: Failing tests:** the update prompt contains the previous summary and the consolidation instruction; the fresh prompt does NOT contain a checkpoint section; summaryIsSmaller true for a short summary over a large shadow, false when the summary exceeds the shadow.
- [ ] **Step 2: Run** — FAIL. **Step 3: Implement.** **Step 4: Run** — PASS.
- [ ] **Step 5: Commit:** `feat(compaction): consolidating update prompt + smaller-than-shadow guard`.

### Task 4: Request-build applies the checkpoint (BOTH twins)

**Files:**
- Modify: `src/core/llama_client.cpp` — sync `generate()` history-assembly block (~1774) and the async twin (~3818)
- Test: covered by Tasks 1-3's unit pins (the twins call the helpers); plus the manual e2e in Task 7.

**Interfaces:**
- Consumes: `ctxManager_->latestCompaction`, `trimCovered`, `checkpointMessage`, `buildCompactionPrompt(overflow, prev)`, `summaryIsSmaller`, Task 1's `recordCompaction`.
- Behavior lock (both twins, identical): (1) fetch full history; (2) `latestCompaction(session)` → on hit: `history = trimCovered(history, row.coversId)`; (3) run the unforced `planCompaction` on the TRIMMED set; (4) on trigger: summarize via `buildCompactionPrompt(plan.toSummarize, row.summary)` → guard `summaryIsSmaller(summary, plan.toSummarize)` → `ctxManager_->recordCompaction(session, summary, plan.toSummarize.back().id, tokensBefore, tokensAfter)` and re-trim from the FULL history to the new coversId; (5) ship `checkpointMessage(latestRow.summary)` + the trimmed rows. No summarizer → ship verbatim (existing else branch).

- [ ] **Step 1: Implement the sync twin** with the behavior lock above.
- [ ] **Step 2: Implement the async twin** identically.
- [ ] **Step 3: Full test suite** `ctest --test-dir build` — all green (the request-build is exercised by the e2e in Task 7).
- [ ] **Step 4: Commit:** `feat(compaction): request-build applies the persisted checkpoint (both twins)`.

### Task 5: The /compact verb — persist, gauge, feedback, busy pair

**Files:**
- Modify: `src/agent.cpp` (`verb == "compact"` block)
- Test: `tests/test_context_compaction.cpp` pins already cover the pieces; the verb glue is manual-tested (Task 7).

**Interfaces:**
- Consumes: Task 1 `recordCompaction`; llama client's `resetWindowPeak()`; the forced `planCompaction(..., force=true)` (already landed).
- Behavior lock: RAII busy guard (BusyChanged "1"/"0" paired on EVERY exit — fix the currently-dangling lambda); on success: `recordCompaction(...)` + `resetWindowPeak()` + Info `"compacted N rows (~T tokens shadowed) → next request ships [summary + K verbatim]"`; on empty/failed summary: persist NOTHING, Info the honest failure; the stale in-memory `compactionCache_` is no longer consulted anywhere.

- [ ] **Step 1: Implement the verb** per the behavior lock (delete the unused guard lambda from the 2026-10-25 half-edit).
- [ ] **Step 2: Build + suite** — green.
- [ ] **Step 3: Commit:** `feat(compaction): /compact persists, rebases gauge, honest feedback + busy pair`.

### Task 6: Retire `compactionCache_`; memory block scope + bounds

**Files:**
- Modify: `src/core/llama_client.h` / `.cpp` (remove the member + the cumulative-concat block from 2026-10-25; `compactedHistorySummary` reduces to: build prompt (with prev summary from the table via ctxManager_), generateRaw, hygiene-check, return)
- Modify: `src/agent.cpp` `refreshMemorySystemBlock` (both scopes + byte cap)
- Test: `tests/test_context_compaction.cpp` unchanged-green; memory block glue is manual-tested.

**Interfaces:**
- Memory block lock: read `listMemories("main", 32)` UNION the session scope (main first, then session, session wins on key collision), render `- key: value` lines, stop adding rows when the rendered block would exceed `kMemoryBlockByteCap = 8192` (drop-oldest by updated_at — `listMemories` already orders DESC), header text unchanged ("persist restart/compaction").
- `remember`'s default scope stays `"main"` (documented in the tool description: global by default; `session` arg for session-local).

- [ ] **Step 1: Remove the cache member + all references** (grep-verify zero hits).
- [ ] **Step 2: Implement the two-scope + capped memory block.**
- [ ] **Step 3: Suite green; commit:** `feat(memory): both-scope recall with byte cap; retire the in-memory compaction cache`.

### Task 7: E2E + handoff update

**Files:**
- Create: `scripts/loadtest/e2e_compaction.sh` (manual harness, NOT ctest)
- Modify: `.remember/remember.md`

- [ ] **Step 1: Harness** — MODE=tool + `config.manual.json` variant with tiny `max_context_tokens` (e.g. 4000) so the auto path triggers; boot, run several turns, assert via `LLAMA_DUMP_REQUEST_DIR` that a post-trigger request body contains ONE `<conversation-checkpoint>` and the covered rows are absent; then `/compact` (forced) on the NORMAL config, assert the Info feedback + the next request's `body_len` collapse in the run log; RESTART + `--resume` and assert the checkpoint STILL applies (the resume pin for Review Focus #1).
- [ ] **Step 2: Clean gate** (full suite + e2e green).
- [ ] **Step 3: Update `.remember/remember.md`** (the compaction + memory sections; the gap list statuses).
- [ ] **Step 4: Operator live-test**, then commit the series on approval.

---

**Self-review done:** spec coverage — gaps 1,2,3,5,6,7 map to Tasks 1-6 (gap 4 explicitly deferred); types consistent (`CompactionRow`, `coversId`, helper names); Review Focus lines each carry their pin; proportion — helpers/signatures, no bodies.
