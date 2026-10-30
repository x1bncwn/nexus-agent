# Memory-distill port plan (qt-irc-test → nexus-agent) — 2026-10-26

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Close memory gap 4 (no capture without the model's cooperation) and the remainder of gap 5 (no provenance, no dedup, no hygiene): automatically distill durable facts from conversation history into a deduplicated GLOBAL fact table, plus a condense pass that prunes/merges the table under a fail-closed backup.

**Supersedes:** `plans/2026-10-02-memory-distill-port-plan.md` (draft — its file:line integration map predates the compactions table, plan C, and the verb-ladder moves; kept for archaeology, not deleted).

**Architecture:** Two new tables — `memory_facts` (global, `fact_norm` UNIQUE as the dedup key, source tags + origin session for provenance) and `distill_ledger` (per-session INCREMENTAL cursor, not qt-irc-test's whole-session mark: our sessions are long-lived, so the cursor is the last `conversation_history.id` covered). Distill = a mailbox Control verb on the worker (the `compact` verb at agent.cpp:709 is the proven template — RAII busy pair, mailbox-serialized): rows past the cursor → prompt WITH the known-facts do-not-restate section → `generateRaw` → two-layer C++ parse → classify NEW / BYTE-IDENTICAL / VARIANT → apply (variant = delete-before-insert against the norm index) → advance the ledger EVEN ON ZERO FACTS (no re-pick-loop). Auto rides the existing turn-close edge behind a config gate + row threshold; `/distill` forces the current session; `/distill all` catches up old sessions. Condense = same verb shape over the fact table with ids → action-list reply under a strict grammar → unknown-id ignore + >50% destructive cap + `backupDatabase` veto (its first production caller). Facts surface as a byte-capped system-prompt section. `remember` / `agent_memory` are untouched.

**Tech Stack:** C++17, SQLite (context_manager), a new pure header `src/core/memory_distill.h` (the context_compaction.h seam), plain-main() tests.

**Spec:** `plans/memory-system-gap-analysis.md` (gaps 4 + 5-remainder). Source design: `plans/reference-notes/qt-irc-test.md` (the distill/condense blueprint). Task shape operator-approved 2026-10-26.

## Global Constraints

- C++17, no new dependencies; tests pure logic, plain `main()` + asserts, wired into `tests/CMakeLists.txt`, `EXCLUDE_FROM_ALL`; test DBs are scratch temp files (the `test_compaction_store` pattern) — never the production DB.
- Doxygen doc comments ONLY (`///`, `/** */`); no banner comments.
- Data integrity: `conversation_history` rows are NEVER deleted or modified — distill READS them; covered rows stay queryable.
- NO request-build changes: nothing in this plan touches the sync/async twins' message assembly (no twin-parity burden).
- Structured payloads parse through typed gates (parseJsonObject for objects; the distill reply is a JSON ARRAY — the gate is a lenient parse + `isArray` root check, same failure contract: digit-leading prose parses as INT and is REJECTED).
- Clean gate before every commit: `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` (tools/mcp_client/subagent are slow — pass, not hang).
- NO commits without explicit operator approval (standing rule).

## Review Focus

1. No re-pick-loop: a pass yielding zero facts still advances the ledger (pinned Tasks 1-2).
2. Dedup discipline: same fact twice → one row; a paraphrase VARIANT replaces the old row, never duplicates; the known-facts section suppresses paraphrase output upstream (pinned Tasks 2, 6).
3. VARIANT ordering: delete-before-insert against the norm UNIQUE index (qt-irc-test's OR-IGNORE collision lesson) (pinned Task 1).
4. Condense guards: unknown ids ignored; deletes+updates > 50% of the valid batch rejects the ENTIRE pass; `backupDatabase` false → zero destructive actions (pinned Task 2, exercised Task 6).
5. Auto never surprises: config-gated, threshold-floored, current-session-only; below threshold costs one COUNT and exits silently (pinned Task 3).
6. Facts are global and session-erase-proof; the ledger cascades with the session (pinned Task 1).

---

### Task 1: The store — `memory_facts` + `distill_ledger` + accessors

**Files:** modify `src/core/context_manager.{h,cpp}`; extend `tests/test_context_manager.cpp`.

**Interfaces:**
- `struct FactRow { long long id; std::string fact; std::string factNorm; std::string source; std::string sourceHint; std::string originSession; long long createdAt; long long updatedAt; }`
- `struct DistillCursor { std::string sessionId; long long lastDistilledId; long long factCount; long long distilledAt; }`
- `bool insertFact(const FactRow&)` — false on `fact_norm` UNIQUE collision (the caller classifies; the store enforces).
- `bool findFactByNorm(const std::string& norm, FactRow& out)` — the classify input.
- `std::vector<FactRow> listFacts(int limit = 256)` — newest-first (id DESC), global.
- `bool deleteFactById(long long id)` / `bool updateFactById(long long id, const std::string& newFact, const std::string& newNorm)` — update false on collision or missing id (norm computed by the pure helper, passed in — the store never guesses).
- `void markDistilled(sessionId, lastDistilledId, factCount)` — upsert; `bool getDistillCursor(sessionId, DistillCursor&)`.
- `long long countHistoryRowsAfter(sessionId, afterId)` — the cheap auto-threshold COUNT (one statement, dbMutex_ held).
- DDL: `memory_facts(id PK AUTOINCREMENT, fact, fact_norm, source, source_hint, origin_session, created_at, updated_at)` + `CREATE UNIQUE INDEX idx_memory_facts_norm ON memory_facts(fact_norm)` — FULL unique, not qt-irc-test's partial: we have no exempt row class (deviation recorded). `distill_ledger(session_id PK, last_distilled_id, fact_count, distilled_at)` — epoch ms.
- Erase contract: `eraseSession` cascades `distill_ledger` (a dead session's cursor is meaningless) but `memory_facts` SURVIVE — global durable facts are the point.

- [ ] **Step 1: Failing tests** — scratch db: insert+collision (second insert same norm → false); findFactByNorm; updateFactById recompute-collision rejected + missing-id false; deleteFactById; markDistilled upsert (second call replaces) + getDistillCursor round-trip; countHistoryRowsAfter boundary (id == afterId NOT counted); eraseSession cascades the ledger, facts survive.
- [ ] **Step 2:** `cmake --build build --target test_context_manager && ./build/tests/test_context_manager` — FAIL.
- [ ] **Step 3:** Implement DDL + methods (mirror the compactions patterns; busy_timeout applies).
- [ ] **Step 4:** Run — PASS. **Step 5:** Commit line: `feat(memory): memory_facts + distill_ledger store`.

### Task 2: Pure helpers — `src/core/memory_distill.h`

**Files:** create `src/core/memory_distill.h`; create `tests/test_memory_distill.cpp` + CMake wiring (jsoncpp_lib only).

**Interfaces:**
- `normalizeFact(s)` — lowercase + collapse whitespace runs + trim (the norm key; the ONLY dedup definition).
- `struct DistillFact { std::string fact; std::string sourceHint; }`
- `buildDistillPrompt(rows, knownFacts)` — spec-pinned header (preserve decisions/facts/who-said-what/paths/numbers/open threads; drop greetings + tool mechanics), turn rows newest-at-bottom order-preserved, closing rule, and the known-facts do-not-restate section ONLY when non-empty (the observed-live paraphrase-dup killer, qt-irc-test 2026-08-23).
- `parseDistillFacts(reply, out) → bool` — LAYER 1: lenient parse + root must be an ARRAY; LAYER 2: strict schema, every element EXACTLY `{fact: string, source_hint: string}`, additionalProperties false, ALL-OR-NOTHING; then the 2-alnum quality floor SKIPS individual items (counted, not fatal).
- `enum class FactClass { New, ByteIdentical, Variant }` + `classifyFact(fact, knownRows)` — exact string == stored → ByteIdentical; norm match, string differs → Variant.
- `buildCondensePrompt(facts)` — facts rendered WITH ids + the action grammar instruction (delete/update/add by id).
- `parseCondenseActions(reply, out) → bool` — strict array grammar: `action ∈ {delete, update, add}`, `id` required for delete/update, `fact` required for update/add; empty array = valid no-op; malformed = whole-pass reject.
- `condensePassIsSafe(actions, knownIds)` — drops unknown ids; rejects the ENTIRE pass when deletes+updates > 50% of the valid batch (hallucination cap, constexpr 50).

- [ ] **Step 1: Failing tests** (canned strings, no network): normalize; prompt shape both modes; parse valid / prose / digit-leading-prose / missing field / extra field / non-string / floor-skip; classify all three; condense prompt + grammar (bad action name, missing id, unknown-id drop, 51%-destructive reject, empty-ok).
- [ ] **Step 2:** FAIL. **Step 3:** Implement (pure, no I/O). **Step 4:** PASS. **Step 5:** Commit: `feat(memory): pure distill/condense helpers (prompts, two-layer parse, classify, guards)`.

### Task 3: Config knobs + the distill verb (`/distill`, `/distill all`, turn-close auto)

**Files:** `src/config.{h,cpp}` + `schemas/config.schema.json` + `config.example.json` (knobs: `memory.distill.auto` default true, `memory.distill.min_new_rows` default 64); `src/agent.{h,cpp}` verb ladder (template: the `compact` verb); `src/main.cpp` slash rows; enqueue helper near the existing control sends.

**Behavior lock:** verb `distill`, arg "" = current session / "all" = catch-up oldest-first. Cursor read → `countHistoryRowsAfter` → below threshold and not forced → return (cheap, silent for auto). At/above: rows past the cursor (getHistory fetch, filter id > cursorId in the verb) → `buildDistillPrompt(rows, listFacts(256))` → `llama_->generateRaw` — **NOT `compactedHistorySummary`** (its prose-guard strips JSON replies; the distill reply IS JSON; parse+validate happens in C++) → `parseDistillFacts` → classify vs `listFacts` → apply via store primitives (Variant: `deleteFactById` FIRST, then `insertFact`) → `markDistilled(sessionId, maxCoveredId, newCount)` ALWAYS (zero facts, failed parse — no re-pick-loop) → Info `"distilled <session>: N new, D dup, V variant"`. Auto: the turn-close BusyChanged-false edge enqueues `distillAuto` when the config gate is on — same path, current session only, below threshold exits with no Info noise.

- [ ] **Step 1:** Implement verb + slash rows + config knobs + the turn-close enqueue. **Step 2:** Suite green. **Step 3:** Commit: `feat(memory): distill verb + gated turn-close auto`.

### Task 4: The condense pass (`/condense` + counter-cadence auto)

**Files:** `src/core/context_manager.{h,cpp}` (tiny `memory_meta(key TEXT PRIMARY KEY, value INTEGER)` table — engine state, deliberately NOT agent_memory: KV rows leak into the system-prompt block); `src/agent.{h,cpp}`; `src/main.cpp`; config `memory.condense.min_new_facts` default 32.

**Behavior lock:** watermark key `condense_watermark` = MAX(memory_facts.id) at last pass. Auto fires on the same turn-close edge AFTER distill when (maxId − watermark) ≥ threshold; `/condense` forces. Empty table → honest Info, return. `buildCondensePrompt(listFacts(ALL))` → `generateRaw` → `parseCondenseActions` → `condensePassIsSafe` (unknown ids dropped; >50% destructive → reject whole pass, Info honest) → any destructive action present → `backupDatabase(dbPath() + ".condense-bak-<epoch>")` MUST return true FIRST — false vetoes the pass (first production caller; AGENTS.md rule); keep the 5 newest backups. Apply: delete / `updateFactById` / insert source `"condense"`; stamp the watermark on every completed pass (no-op passes included — the no-re-loop rule). Info with counts.

- [ ] **Step 1:** Implement. **Step 2:** Suite green. **Step 3:** Commit: `feat(memory): condense pass — backup veto, destructive cap, watermark cadence`.

### Task 5: System-prompt surfacing

**Files:** `src/agent.cpp` `refreshMemorySystemBlock` (currently :495; the `addMemRow` cap pattern is in place).

**Behavior lock:** a `# Distilled facts` section composed AFTER the KV memories block: `listFacts(32)` → `- fact` lines, own byte cap 4096, skip-not-fatal, drop-oldest (listFacts is newest-first); the always-`setSystemPrompt` purge behavior preserved; `remember` tool description and agent_memory UNTOUCHED.

- [ ] **Step 1:** Implement. **Step 2:** Suite green. **Step 3:** Commit: `feat(memory): byte-capped distilled-facts section in the system prompt`.

### Task 6: E2E + handoff

**Files:** `scripts/loadtest/fake_sse_server.py` (MODE=distill: canned facts-array JSON on distill calls, MODE=condense: canned action list); create `scripts/loadtest/e2e_distill.sh` (manual harness, NOT ctest); `.remember/remember.md`.

- [ ] **Step 1:** Fake server modes + harness per the `e2e_compaction.sh` patterns (private tmux socket, server-bind assert, loadtest-scratch DB): run turns → `/distill` → facts rows present in the scratch DB; second `/distill` → 0 new (dedup + cursor advanced); a paraphrase-variant reply replaces the row (count stable, text updated); next request dump (LLAMA_DUMP_REQUEST_DIR) contains the facts section; `/condense` applies a canned delete/update/add with the cap honored and a `.condense-bak` file left behind; restart `--resume` → facts still injected.
- [ ] **Step 2:** Clean gate (full suite + e2e green).
- [ ] **Step 3:** Update `.remember/remember.md` (memory section: gap 4/5 closed, knobs, verbs).
- [ ] **Step 4:** Operator live-test → commit the series on approval.

---

## Design decisions (recorded)

1. Global `memory_facts`, NOT the KV — `agent_memory`'s (scope,key) PK is upsert-by-key, the wrong shape for content dedup; the KV stays the `remember`/session store.
2. Incremental cursor, not a whole-session mark — qt-irc-test distills finished IRC sessions; ours are long-lived, so only genuinely new rows re-enter.
3. Variant = delete-then-insert (the norm-index OR-IGNORE collision lesson).
4. JSON parsed+validated in C++ (two layers), NOT response_format-forced; called via `generateRaw` directly — the compaction wrapper's prose-guard would strip the JSON we want.
5. Worker-thread Control verbs only — no threads, no timers; auto rides the existing turn-close edge behind config + threshold; below threshold costs one COUNT.
6. `backupDatabase` gains its first production caller, fail-closed.
7. Zero-fact and no-op passes still advance ledger/watermark (no re-pick-loop).
8. Facts survive session erase; the ledger cascades.

## Open questions for the operator

- Fact scope: fully global (current plan, `origin_session` recorded for later scoping) or per-project (cwd-keyed)?
- Auto thresholds — distill ≥ 64 new rows past cursor, condense ≥ 32 new facts — acceptable defaults?
- `memory.distill.auto` defaults ON (turn-close LLM spend). Flip to opt-in if you prefer the spend explicit.
