# The Deterministic Memory Distill — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Replace the memory pipeline's two remote-LLM calls (distill extraction + condense decider) with deterministic C++, and wire the REA seed to the main agent — no remote model anywhere in the memory path.

**Architecture:** Three additive pieces first (the extractor and the condense decider as header-only pure functions; the seed wiring), then rewire `memory_capture.cpp` onto them, then delete the dead LLM machinery. The store, sketch, watermark, guards, per-request recall, and the subagent seed handoff are untouched.

**Tech Stack:** C++17, vendored RapidJSON, SQLite3, header-only pure functions (the `memory_sketch.h` / `context_compaction.h` pattern), plain-`main()` assert tests registered with CTest.

**Spec:** `plans/2026-12-30-deterministic-memory-distill-design.md`

## Global Constraints

- C++17, single binary, **no new external dependencies**.
- **No remote model in the memory path** (operator ruling).
- **High precision over high recall:** the extractor emits NOTHING on ambiguity — never a partial or garbled fact.
- Deterministic code NEVER deletes memory content on its own judgment — the existing apply-time guards (unknown-id drop, >50%-destructive whole-pass reject, `backupDatabase` veto) remain the safety net.
- The store, sketch, watermark, per-request recall (`buildMemoryBlock`), and the subagent seed handoff are UNCHANGED.
- Comments carry CONTRACTS ONLY (the 2026-12-29 rule) — no commentary, no incident narration, no ruling references inline.
- **Clean gate (92/92) before every commit.** Tests are offline — no live model, no outbound network.
- **Coordinate with the live agent's uncommitted WIP** (`tests/test_memory_distill_retry.cpp`, `scripts/loadtest/fake_sse_server.py`) — Task 5 sequences against it; never commit through it.

## Review Focus

The five input classes the spec implies that no existing test exercises, most likely to bite, each pinned by the named task's test:

1. **Ambiguous prose → the extractor emits NOTHING** (not a garbled or partial fact) — the spec's core precision promise. *Pinned by Task 1.*
2. **A fresh session with an empty store → the seed section is OMITTED, not an empty/garbage block** (the established-head set is empty when there are no records). *Pinned by Task 3.*
3. **Tool RESULTS are excluded from the extractor's sources** (the transient, not the durable). *Pinned by Task 1.*
4. **The condense decider NEVER emits an add or update** (delete-only), and a manifest whose deletions exceed 50% is rejected whole by the existing guard. *Pinned by Task 2 + Task 4.*
5. **A child's system prompt is EXACTLY today's** — the marked seed section is stripped, no duplicated parent-seed tokens. *Pinned by Task 3.*

## File Structure

| File | Responsibility | Task |
|---|---|---|
| `src/core/memory_extract.h` (CREATE) | the deterministic extractor — pure, header-only | 1 |
| `src/core/memory_condense_decide.h` (CREATE) | the deterministic condense decider — pure, header-only | 2 |
| `src/core/context_manager.{h,cpp}` (MODIFY) | + `selectEstablishedHeads` (read-only) | 3 |
| `src/agent.cpp` (MODIFY) | main-seed composition + the child-strip in the prompt provider | 3 |
| `src/core/memory_capture.cpp` (MODIFY) | rewire the condense pass, then the distill pass | 4, 5 |
| `src/core/memory_capture.h`, `memory_condense.h` (MODIFY) | delete the dead LLM prompt/parse/contract seams | 4, 5 |
| `src/config.cpp`, `schemas/config.schema.json`, `src/core/llama_client.cpp` (MODIFY) | drop `memory_capture_role_fallback` + the distill-role warning | 5 |
| `tests/test_memory_extract.cpp`, `test_memory_condense_decide.cpp`, `test_memory_seed_main.cpp` (CREATE) | the three new suites | 1, 2, 3 |
| `tests/test_memory_condense.cpp`, `test_memory_distill_retry.cpp` (MODIFY/RETIRE) | follow the rewires | 4, 5 |
| `tests/CMakeLists.txt` (MODIFY) | register the new suites (additive DEPENDS entries) | 1-3 |

---

### Task 1: The deterministic extractor

**Files:**
- Create: `src/core/memory_extract.h`
- Test: `tests/test_memory_extract.cpp`
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Consumes: `SessionEvent { long long seq; std::string type; std::string data; long long ts; }` (`src/core/session_fold.h:30`); `DistilledRecord { std::string fact; double confidence = 0.5; std::string status = "open"; }` (`src/core/memory_capture.h:65`); event types `"tool/call"`, `"assistant/message"`, `"user/message"`; `captureEventText(const SessionEvent&)` (`memory_capture.h:106`) for the prose/`[thinking]` rendering.
- Produces: `namespace nexus { inline std::vector<DistilledRecord> extractFacts(const std::vector<SessionEvent>& events); }` plus the tier-confidence constants `kExtractConfidenceStructured` (0.9), `kExtractConfidenceProse` (0.7), `kExtractConfidenceReasoning` (0.6), and the signal-phrase catalog (builder's tuning — pinned by the tests, not by exact wording).

- [ ] **Step 1: Write the failing test** — `tests/test_memory_extract.cpp`, plain `main()` + asserts. Fixture spans (hand-built `SessionEvent` vectors) asserting:
  - a `tool/call` event `{name:"shell", arguments:"{\"command\":\"cmake --build build\"}"}` → one record whose `fact` names the build command, `confidence == kExtractConfidenceStructured`;
  - an `assistant/message` with an explicit decision signal ("we decided X because Y") → a record at `kExtractConfidenceProse`;
  - an `assistant/message` with a `reasoning` member carrying a gotcha signal → a record at `kExtractConfidenceReasoning`;
  - an AMBIGUOUS span (no signal, no structure) → `extractFacts` returns EMPTY;
  - a span containing ONLY `tool/result` events → EMPTY (tool results are not a source);
  - an empty input vector → EMPTY.

- [ ] **Step 2: Run it to verify it fails** — `cmake --build build --target test_memory_extract && ./build/tests/test_memory_extract`; expect a compile/link failure (the header does not exist).

- [ ] **Step 3: Implement `extractFacts`** in `src/core/memory_extract.h` — header-only, pure (the `memory_sketch.h` pattern). Three tiers: (a) STRUCTURED — for each `tool/call`, parse `ev.data` with `parseJsonObject`, read `name` + `arguments`; for `shell` extract the command argv, for `read_file`/`write_file`/`edit_file`/`glob`/`grep` extract the path; normalize + dedup by command/path; emit at `kExtractConfidenceStructured`. (b) PROSE — over `captureEventText` of `user/message` + `assistant/message` content, fire the signal-phrase catalog (decisions / conventions / gotchas / operator constraints), extract the containing clause, emit at `kExtractConfidenceProse` only on a confident match. (c) REASONING — the same pass over the `assistant/message` `reasoning` member (`[thinking]`), emit at `kExtractConfidenceReasoning`. `tool/result` events are SKIPPED. Ambiguity emits nothing — there is no "best guess" path.

- [ ] **Step 4: Run it to verify it passes** — expect PASS.

- [ ] **Step 5: Register + commit** — add to `tests/CMakeLists.txt`: `add_executable(test_memory_extract EXCLUDE_FROM_ALL test_memory_extract.cpp)`, `target_include_directories(... PRIVATE ${CMAKE_SOURCE_DIR}/src)`, `target_link_libraries(... PRIVATE rapidjson)`, `add_test(NAME memory_extract COMMAND test_memory_extract)`, and add `test_memory_extract` to the `tests` custom target's DEPENDS list. Commit: `git add src/core/memory_extract.h tests/test_memory_extract.cpp tests/CMakeLists.txt && git commit -m "feat(memory): the deterministic extractor — structured mining + prose/reasoning signals, emits nothing on ambiguity"`.

---

### Task 2: The deterministic condense decider

**Files:**
- Create: `src/core/memory_condense_decide.h`
- Test: `tests/test_memory_condense_decide.cpp`
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Consumes: `CondenseAction { std::string kind; std::string id; std::string fact; double confidence; std::string status; std::string reason; }` (`src/core/memory_condense.h:39`); `SketchEntry` + `sketchSimilarity(a, b)` (`src/core/memory_sketch.h:62,213`).
- Produces: a decider-local input view — `namespace nexus { struct CondenseCandidate { std::string id; std::string fact; std::vector<nexus::SketchEntry> sketch; long long updatedAt = 0; long long createdAt = 0; }; inline std::vector<CondenseAction> decideCondense(const std::vector<CondenseCandidate>& heads); }`. The LOCAL VIEW keeps the seam header-only and dependency-free (NO `context_manager.h` / sqlite in the test TU — the `memory_sketch.h` pattern); the caller (Task 4) maps `MemoryRecord` → `CondenseCandidate`. Plus `kCondenseMergeThreshold` (a double, LOWER than the write-time chain's 0.75) and the topic-canonicalization helper. **DELETE-ONLY: every emitted action has `kind == "delete"`.**

- [ ] **Step 1: Write the failing test** — `tests/test_memory_condense_decide.cpp`. Build `CondenseCandidate` fixtures directly (no sqlite, no ContextManager — the dependency-free pattern):
  - two heads, one fact a near-duplicate of the other (high `sketchSimilarity`), different `updatedAt` → exactly ONE delete action targeting the OLDER id;
  - two heads, same normalized topic, different recency → ONE delete of the superseded (older);
  - two disjoint heads (low similarity, different topics) → ZERO actions;
  - assert EVERY emitted action has `kind == "delete"` (no add/update ever), and no action targets a record that is not a head.

- [ ] **Step 2: Run it to verify it fails** — expect a compile/link failure.

- [ ] **Step 3: Implement `decideCondense`** in `src/core/memory_condense_decide.h` — header-only, pure. MERGE: for each pair of heads with `sketchSimilarity ≥ kCondenseMergeThreshold`, emit a delete of the older (by `updatedAt`, tie-break `createdAt`). SUPERSEDE: for heads whose normalized topic collides (builder's canonicalization — e.g. lowercased, punctuation-stripped leading subject), emit a delete of the older. Everything else untouched. The function only ever emits deletes.

- [ ] **Step 4: Run it to verify it passes** — expect PASS.

- [ ] **Step 5: Register + commit** — as Task 1 Step 5, with `test_memory_condense_decide` / `memory_condense_decide`. Commit: `git add src/core/memory_condense_decide.h tests/test_memory_condense_decide.cpp tests/CMakeLists.txt && git commit -m "feat(memory): the deterministic condense decider — delete-only merge + supersede under sketch similarity"`.

---

### Task 3: The main-agent seed wiring

**Files:**
- Modify: `src/core/context_manager.h`, `src/core/context_manager.cpp`
- Modify: `src/agent.cpp` (composition in `refreshMemorySystemBlock` ~:738; the child-strip in the `setSystemPromptProvider` lambda ~:185)
- Test: `tests/test_memory_seed_main.cpp`
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Consumes: `ContextManager::listRecordHeads(scope)` (`context_manager.h:155`); `nexus::buildSeedSnapshot(const std::vector<SeedEntry>&, const std::string& checkpointSummary, const std::string& parentSession)` + `seedPromptText(snapshot)` (`src/core/seed_snapshot.h`); `SeedEntry { std::string id; std::string fact; double confidence; std::string provenance; }` (`seed_snapshot.h:51`).
- Produces: `ContextManager::selectEstablishedHeads(const std::string& sessionScope, long long tokenBudget) -> std::vector<MemoryRecord>` (the chain heads ranked by `confidence` × recency, capped by the token budget — READ-ONLY, no store change); a marked seed section (a unique header line the strip keys on); the strip helper.

- [ ] **Step 1: Write the failing test** — `tests/test_memory_seed_main.cpp`:
  - `selectEstablishedHeads` on a fixture store returns heads ranked confidence × recency, capped by the budget (an empty store → empty);
  - the main-seed composition builds a `SeedSnapshot` from the established heads with an EMPTY checkpoint summary, and `seedPromptText` renders the marked section;
  - a FRESH session with an EMPTY store → the seed section is OMITTED entirely (no empty/garbage block) — Review Focus #2;
  - the child-strip removes the marked section, leaving the prompt byte-identical to the no-seed composition — Review Focus #5.

- [ ] **Step 2: Run it to verify it fails** — expect a compile/link failure.

- [ ] **Step 3: Implement** — (a) `selectEstablishedHeads` in `context_manager.{h,cpp}`: `listRecordHeads` + rank by `confidence` × `updatedAt` + cap by the token budget (the bytes/4 estimate the recall path already uses). (b) In `Agent::refreshMemorySystemBlock`, after the skills catalog, compose the main seed: `selectEstablishedHeads("main", kMainSeedTokenBudget)` → `SeedEntry`s → `buildSeedSnapshot(entries, "", sessionId)` → `seedPromptText`, appended to `sys` as a uniquely-marked section; OMIT the section when the snapshot is empty. (c) The child-strip: the `setSystemPromptProvider` lambda returns the composed prompt with the marked seed section removed (the children keep their own task-selected seed via `SubagentRunner::buildSeed`, untouched).

- [ ] **Step 4: Run it to verify it passes** — expect PASS.

- [ ] **Step 5: Register + commit** — as Task 1 Step 5, with `test_memory_seed_main` / `memory_seed_main`. Commit: `git add src/core/context_manager.h src/core/context_manager.cpp src/agent.cpp tests/test_memory_seed_main.cpp tests/CMakeLists.txt && git commit -m "feat(memory): the main-agent seed — established-head set (query-independent), child dispatch strips it"`.

---

### Task 4: Rewire the condense path + delete the condense LLM seam

**Files:**
- Modify: `src/core/memory_capture.cpp` (the condense pass ~:120-310)
- Modify: `src/core/memory_condense.h` (delete `buildCondensePrompt`, `parseCondenseActions`, `condenseContract` — dead after the rewire)
- Modify: `tests/test_memory_condense.cpp` (test the decider, not the prompt/parse)
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Consumes: `decideCondense(heads)` (Task 2); `ContextManager::listRecordHeads("main")`; the EXISTING apply path + guards (`memory_capture.cpp:231-262` — >50% reject, backup veto, unknown-id drop) — UNCHANGED.
- Produces: the condense pass sourced from the decider; the apply path unchanged.

- [ ] **Step 1: Update the test** — `tests/test_memory_condense.cpp`: the condense pass over a fixture head set produces the decider's delete actions and applies them under the guards; a manifest whose deletes exceed 50% is rejected whole (Review Focus #4). Remove the prompt-shape / action-parse cases (the seam is gone).

- [ ] **Step 2: Run it to verify it fails** — expect FAIL (the pass still calls the LLM).

- [ ] **Step 3: Rewire** — in `memory_capture.cpp`, the condense pass fetches `listRecordHeads("main")`, MAPS each `MemoryRecord` → `CondenseCandidate {id, fact, sketch, updatedAt, createdAt}`, calls `decideCondense`, and feeds the actions into the EXISTING apply path (guards untouched). Delete `buildCondensePrompt`, `parseCondenseActions`, `condenseContract` from `memory_condense.h` (and any now-dead includes).

- [ ] **Step 4: Run it to verify it passes** — `./build/tests/test_memory_condense` PASS; the full `tests` target builds.

- [ ] **Step 5: Commit** — `git add src/core/memory_capture.cpp src/core/memory_condense.h tests/test_memory_condense.cpp tests/CMakeLists.txt && git commit -m "feat(memory): the condense pass rides the deterministic decider — the LLM seam is deleted, the guards unchanged"`.

---

### Task 5: Rewire the distill path + delete the distill LLM machinery

> **COORDINATION GATE — read before starting.** The live agent has UNCOMMITTED WIP in `tests/test_memory_distill_retry.cpp` (comment reformatting) and `scripts/loadtest/fake_sse_server.py` (+26 lines of a distill-retry harness). This task RETIRES both. Before committing: confirm with the operator that the live agent's WIP has landed or been discarded. **Never commit through their WIP** — if it is still live, stop and report.

**Files:**
- Modify: `src/core/memory_capture.cpp` (the distill pass ~:400-540)
- Modify: `src/core/memory_capture.h` (delete `captureContract`, `buildDistillPrompt`, `parseDistillRecords`, `distillSystemPrompt`, `distillCorrectionAddendum`, the correction-retry block)
- Modify: `src/config.cpp`, `schemas/config.schema.json` (drop `memory_capture_role_fallback` — or ignore-with-warning per the legacy-key convention)
- Modify: `src/core/llama_client.cpp` (drop the stale distill-role startup warning ~:421-430)
- Retire: `tests/test_memory_distill_retry.cpp` + its `fake_sse_server.py` harness mode
- Modify: `tests/CMakeLists.txt`

**Interfaces:**
- Consumes: `extractFacts(events)` (Task 1); `ContextManager::rememberRecord(scope, fact, provenance, payload, confidence, status)` (`context_manager.h:145`); `distillWatermark(events)` + `appendWatermark` (`memory_capture.h:89`, `memory_capture.cpp:575`).
- Produces: the distill pass sourced from the extractor; records carry `provenance == "extract"`.

- [ ] **Step 1: Update the distill test** — the distill pass over a fixture event span produces the extractor's records, stored with provenance `"extract"`, and advances the watermark; a span that yields nothing still advances the watermark (no re-distill loop).

- [ ] **Step 2: Run it to verify it fails** — expect FAIL (the pass still calls `generateRaw`).

- [ ] **Step 3: Rewire** — in `memory_capture.cpp`, the distill pass fetches the events since the watermark, calls `extractFacts`, stores each record via `rememberRecord("main", rec.fact, "extract", payload, rec.confidence, rec.status)` (the payload keeps `coversSeq`; `source` becomes `"extract"`), and advances the watermark. Delete the `generateRaw` call, `parseDistillRecords`, the correction retry, and the span-drop-on-garbage path (the extractor cannot fail the way an LLM can).

- [ ] **Step 4: Delete the dead machinery** — `captureContract`, `buildDistillPrompt`, `parseDistillRecords`, `distillSystemPrompt`, `distillCorrectionAddendum` from `memory_capture.h`; the `memory_capture_role_fallback` key (config + schema, ignore-with-warning); the distill-role startup warning in `llama_client.cpp`. Retire `tests/test_memory_distill_retry.cpp` + its `fake_sse_server.py` harness mode (per the coordination gate).

- [ ] **Step 5: Run the tests** — the distill test PASS; the full `tests` target builds; `ctest` green.

- [ ] **Step 6: Commit** — `git add src/core/memory_capture.cpp src/core/memory_capture.h src/config.cpp schemas/config.schema.json src/core/llama_client.cpp tests/CMakeLists.txt` (+ the test retirement, ONLY if the coordination gate cleared) `&& git commit -m "feat(memory): the distill pass rides the deterministic extractor — the LLM path is deleted, provenance 'extract'"`.

---

## Sequencing note

Tasks 1-4 are ADDITIVE and conflict-free (new files; `context_manager`, `agent.cpp` — none in the live agent's WIP; the only shared file is `tests/CMakeLists.txt`, where the new registrations are additive DEPENDS entries beside the live agent's `test_repeat_guard`). Task 5 is the ONLY task that touches the live agent's WIP (`test_memory_distill_retry.cpp`, `fake_sse_server.py`) — it carries the coordination gate and must not commit through that WIP. Execute 1→2→3→4 in order; 5 after the coordination gate clears.