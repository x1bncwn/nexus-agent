# Memory-system gaps — implementation plan (G1-G10)

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans
> to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax
> for tracking.

**Goal:** Close the memory-system gaps the 2026-12-25 audit ranked: give the
record store a lifecycle (reference-grounded, NOT the IRC bot's condense
design), pin the cancel guarantee the audit misdiagnosed, fix injection
ranking/filtering/budgeting, make the capture configurable and observable,
and reconcile the `remember` dual-write.

**Reference note:** `plans/reference-notes/claude-code.md` — the
"Memory system — memdir / autoDream / extraction" section (2026-12-25)
carries the full grounding with file:line citations.

**Architecture:** The lifecycle follows claude-code's VERIFIED philosophy
(`plans/reference-notes/claude-code.md` — the memdir section; citations
inline below): deterministic
code NEVER deletes memory content — an LLM pass executes consolidation under a
prompt, gated by cheap deterministic scheduling (time + activity count + lock);
hard caps live on the READ side (the injection budget already exists), not in
storage; dedup is a WRITE-time contract (manifest pre-injection); staleness is
handled at RECALL time (age surfaced inline + verify-before-trust); automated
memory work stays OBSERVABLE (Info rows). The 2026-10-26 condense design's
deterministic guards survive as the safety net over the LLM pass (unknown-id
drop, >50%-destructive reject, backup veto) — our DB is the memory's source of
truth, so the cap + veto are cheap insurance claude-code lacks (its files are
regenerable; its sandbox is memdir-only).

**Tech Stack:** C++17, SQLite (the store; `addColumnIfMissing`/`CREATE INDEX
IF NOT EXISTS` for additive migration), RapidJSON (prompt/parse gates), the
existing capture thread (NO new threads — the condense gate rides the capture
poll loop), the distill role pool (`generateRaw` + `RawCallSpec`).

**Spec:** `plans/2026-12-25-memory-system-audit.md` (G1-G10, every claim
file:line-verified) + the operator rulings of 2026-12-25: (1) "the condense
should not be the same as the bot!!! its not the same" — G1 is grounded in the
claude-code reference, not the qt-irc-test design; (2) G2's audit claim was
verified WRONG this session (the sync raw path DOES carry the cancel hook —
`performWithRotation` calls `buildAndStartAttempt` at `llama_client.cpp:1027`,
which installs XFERINFO unconditionally at `:768-775`;
`isTransientCurlResult(CURLE_ABORTED_BY_CALLBACK)` is false at `:134-148`, so
an aborted distiller call is fatal, not retried — the join IS prompt). G2's
deliverable is the PIN + the audit correction, not a fix.

**Reference grounding (verified 2026-12-25, all file:line read directly):**
- Index caps, truncate-on-read with a loud reorganize-instructing warning:
  `claude-code src/memdir/memdir.ts:34-38` (MEMORY.md, 200 lines / 25,000 B).
- Recall caps bound INJECTION, not storage: `src/utils/attachments.ts:269,277,288`
  (200 lines / 4,096 B per file, 5/turn, 60 KiB/session cumulative).
- LLM-executed consolidation under deterministic gates: `src/services/autoDream/autoDream.ts:63-66`
  (minHours 24, minSessions 5), `consolidationLock.ts:1,18-19` (lock mtime IS
  lastConsolidatedAt; PID body; 1h PID-reuse guard), `consolidationPrompt.ts:44-60`
  (merge / absolute dates / delete contradicted / prune index).
- Write-time dedup via manifest pre-injection: `extractMemories/prompts.ts:30-33`
  ("Check this list before writing — update an existing file rather than
  creating a duplicate").
- Success-only cursor + hard turn cap: `extractMemories/extractMemories.ts:426,429`.
- Recall-time staleness: `memoryAge.ts:33-42`, `attachments.ts:2327-2332`,
  `memoryTypes.ts:245-255` (verify-before-recommend).
- NEGATIVE (verified): no TTL, no expiry, no size-based eviction, no
  deterministic content deletion anywhere in the memory paths.

## Global Constraints

- **Data integrity (AGENTS.md, non-negotiable):** condense touches ONLY
  `memory_record` + `memory_band` — never `conversation_history`, never
  `agent_memory` KV rows, never usage/session state. `backupDatabase` MUST
  succeed before ANY destructive apply (a failed backup vetoes the pass).
  The auto-condense is operator-approved BY THIS PLAN; the config kill
  switch (`memory_condense: false`) disables it wholesale.
- NO new threads — the condense gate rides the capture thread's existing poll
  loop (the actor rule; the capture thread is the memory actor).
- RapidJSON only; the typed-parse contract (`parseJsonObject` gate; a
  scalar/array root is a FAILURE); structural checks only (no string-matching
  in engine gates).
- Doxygen-style doc comments (`///`, `/** */`) on every new interface; thread-
  safety + lifetime contracts documented inline.
- Additive DB migration only (`addColumnIfMissing` / `CREATE INDEX IF NOT
  EXISTS`); the production DB is never modified by tests (their own `db_path`).
- Clean gate before EVERY commit: `cmake --build build --clean-first
  --target tests && cmake --build build && ctest --test-dir build`.

## Review Focus

- A condense pass whose LLM output hallucinates record ids → unknown ids
  dropped; a pass that would delete >50% of the manifest → the WHOLE pass
  rejected with an honest Info row (never a partial application).
- The backup veto: `backupDatabase` returning false → ZERO rows touched (the
  2026-10-26 design's first production caller; the AGENTS.md rule).
- A record deleted by condense → its band rows go too (no orphan bands — the
  2026-11-18 orphan-band incident's shape must not recur).
- `remember clear` → the KV row AND the exact-fact record AND its band rows
  all go (G7's divergence closed); an under-cap/absent record → the KV delete
  still succeeds (the record was never written — fail-open).
- The injection block's internal-key filter runs BEFORE the 32-row cap (a
  scope crowded with `usage.*`/`subagent.*`/`seed.*`/`condense.*` rows can no
  longer push real facts past the cap unseen).
- The cancel pin (G2): a stalled raw call + `cancelCurrent()` → prompt abort
  (the guarantee the audit said was missing; nothing currently pins it).

---

### Task 1: The delete primitive — `deleteRecord` + the band index (G1/G8 prerequisite)

**Files:**
- Modify: `src/core/context_manager.{h,cpp}` (new public method; schema block
  gets `CREATE INDEX IF NOT EXISTS idx_memory_band_memory_id ON
  memory_band(memory_id)` — G8: no path exists to find a record's bands)
- Test: `tests/test_memory_store.cpp` (ctest `memory_store`)

**Interfaces:**
- Consumes: nothing.
- Produces: `bool ContextManager::deleteRecord(const std::string& id)` —
  deletes the `memory_record` row AND every `memory_band` row pointing at it
  (one transaction; returns false when the id is absent or the DB failed).
  Consumed by Task 3b (condense apply), Task 10 (remember clear), Task 12
  (operator surface).

- [x] **Step 1: Write the failing test** — `rememberRecord` a fact (assert 8
  band rows exist via the new index path), `deleteRecord(id)` → the record is
  gone, `listRecords` no longer returns it, band rows for the id are ZERO, a
  second `deleteRecord` returns false.
- [x] **Step 2: Run it, verify FAIL** (method undefined).
- [x] **Step 3: Implement** (transaction: DELETE band WHERE memory_id=? THEN
  DELETE record WHERE id=?; the index makes the band lookup O(rows)).
- [x] **Step 4: Run it, verify PASS.**
- [x] **Step 5: Gate + commit** — `feat(memory): deleteRecord + the band index — the lifecycle's delete primitive (G1/G8, Task 1)`.

### Task 2: The condense scheduling gate (deterministic, claude-code shape)

**Files:**
- Modify: `src/core/memory_capture.{h,cpp}` (the gate rides the poll loop;
  new private `condenseGateOpen()` + state), `src/core/context_manager.{h,cpp}`
  (the `condense.*` internal KV keys — see Step 3)
- Test: `tests/test_memory_capture.cpp` (ctest `memory_capture`)

**Interfaces:**
- Consumes: Task 1's `deleteRecord` (Task 3b applies it; the gate itself
  consumes nothing from it).
- Produces: the gate contract — condense fires when
  `hoursSince(lastRun) >= kCondenseMinHours (24)` AND
  `(recordsCreatedSince(lastRun) >= kCondenseMinNewRecords (16, config knob))`
  AND the kill switch `memory_condense` is on. State lives in `agent_memory`
  under the internal keys `condense.last_run_at` (epoch ms) +
  `condense.last_run_count` (record count at the last pass);
  `isInternalMemoryKey` (context_manager.cpp:425-428) gains the `condense.`
  prefix so the keys never ride the injection (the 2026-10-26 plan's
  objection to agent_memory is RESOLVED — the internal-key filter did not
  exist then; it does now). The gate returns the records-created-since count
  for Task 3b's manifest bound.

- [x] **Step 1: Write the failing test** — a fresh store: the gate is CLOSED
  (no last_run → treat as "never run" → OPEN? — NO: the first condense must
  wait for real accumulation; a fresh store with < 16 records never fires).
  Seed 16+ records with `created_at` spread, `last_run_at` 25h old → OPEN;
  `last_run_at` 1h old → CLOSED; kill switch off → CLOSED; the gate never
  fires below the record threshold regardless of age.
- [x] **Step 2: FAIL.** **Step 3: Implement** (the count:
  `SELECT COUNT(*) FROM memory_record WHERE created_at > ?`; the age from the
  KV key; the knob from LlamaConfig — Task 7's config seam carries it, the
  gate reads it through the capture's config snapshot). **Step 4: PASS.**
- [x] **Step 5: Gate + commit** — `feat(memory): the condense scheduling gate — time + accumulation + kill switch (G1, Task 2)`.

### Task 3a: The condense prompt + action parse (pure seam)

**Files:**
- Create: `src/core/memory_condense.h` (header-only pure seam — the
  `context_compaction.h` / `memory_capture.h` pattern: pure, unit-testable
  without a DB or network)
- Test: `tests/test_memory_condense.cpp` (new; wire into tests/CMakeLists.txt)

**Interfaces:**
- Consumes: nothing (pure).
- Produces: `struct CondenseAction { std::string kind; /* "delete" | "add" */
  std::string id; std::string fact; double confidence; std::string status;
  std::string reason; };` + `buildCondensePrompt(manifest, activityDigest)`
  (the manifest: existing records — id-prefix, fact, age-days, status —
  bounded by count/token; the digest: the recent work log since the last run,
  reusing `buildDistillPrompt`'s event rendering) + `parseCondenseActions(raw,
  out)` — the two-layer gate in `parseDistillRecords`' shape (layer 1: JSON
  ARRAY; layer 2: every item exactly {action, id?, fact?, confidence?,
  status?, reason?}; all-or-nothing; an empty array is a PASS).

- [x] **Step 1: Write the failing test** — canned strings: valid delete+add
  array; prose body; digit-leading-prose (the typed-parse trap); missing
  field; extra field; unknown action name; empty array passes; the prompt
  contains the manifest facts + the contract.
- [x] **Step 2: FAIL.** **Step 3: Implement** (pure; the contract text teaches
  the claude-code consolidation shape: merge drifted facts, convert relative
  dates to absolute, delete contradicted/superseded facts, add what the recent
  activity established — cite the reference in the comment). **Step 4: PASS.**
- [x] **Step 5: Gate + commit** — `feat(memory): the condense prompt + action parse — the pure seam (G1, Task 3a)`.

### Task 3b: The condense apply — guards, backup veto, watermark (G1 core)

**Files:**
- Modify: `src/core/memory_capture.{h,cpp}` (`pass()` gains the condense
  branch after the distill branch; new private `condensePass()`),
  `src/core/context_manager.{h,cpp}` (the manifest fetch: `listRecordHeads`
  already exists — bound it; the `condense.*` state write from Task 2)
- Test: `tests/test_memory_capture.cpp` (the pass end-to-end against a fake
  LlamaClient — the suite's existing fake shape)

**Interfaces:**
- Consumes: Task 2's gate, Task 3a's prompt+parse, Task 1's `deleteRecord`,
  `ContextManager::rememberRecord` (existing), `ContextManager::backupDatabase`
  (existing — the veto).
- Produces: `condensePass()` — the manifest → prompt → `generateRaw` (the
  distill role, `distillRawCallSpec()`'s shape) → parse → **guards**: drop
  unknown ids; deletes+adds-vs-manifest ratio > 50% → reject the WHOLE pass
  (Info honest) → **backup veto**: any delete present → `backupDatabase` MUST
  return true first (false vetoes, zero rows touched) → **apply**: deletes via
  `deleteRecord`, adds via `rememberRecord("main", fact, "condense",
  payload{source:"condense"}, confidence, status)` → stamp
  `condense.last_run_at`/`last_run_count` (no-op passes stamp too — the
  no-re-loop rule) → Info with counts.

- [x] **Step 1: Write the failing tests** — (a) a canned delete+add body
  applies (the deleted record AND its bands are gone; the added record rides
  with provenance "condense"); (b) an unknown id is dropped, the rest apply;
  (c) a 51%-destructive body → zero rows touched + the Info row; (d) backup
  failure → zero rows touched (stub the veto); (e) an empty-array body stamps
  the watermark (no re-loop); (f) the gate closed → the branch never runs.
- [x] **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
  (The plan's test home — test_memory_capture.cpp — is contractually PURE
  (no DB/network/thread); the end-to-end pin landed in the NEW suite
  test_memory_condense_apply.cpp instead: a test-local fork server on an
  ephemeral loopback port + a real store + a real LlamaClient — the
  test_subagent shape. First-run lesson: the fixture's near-duplicate seed
  facts MERGED into one chain (the store's revision ✓), so the heads-manifest
  lost records and the ratio guard never fired — the fixture now asserts the
  heads-count invariant in every case and uses disjoint facts.)
- [x] **Step 5: Gate + commit** — `feat(memory): the condense apply — LLM-executed lifecycle under deterministic guards + the backup veto (G1, Task 3b)`.

### Task 4: Write-time dedup — the distiller's manifest pre-injection (G1, claude-code takeaway 3)

**Files:**
- Modify: `src/core/memory_capture.h` (`captureContract()`/`distillSystemPrompt()`
  gain the manifest section), `src/core/memory_capture.cpp` (`pass()` fetches
  the bounded manifest — `listRecordHeads("main")` facts + ages — and injects
  it into the prompt)
- Test: `tests/test_memory_capture.cpp` (the prompt the fake client receives
  contains the manifest; the gate still parses)

**Interfaces:**
- Consumes: `listRecordHeads` (existing).
- Produces: the distiller's prompt carries the existing-records manifest with
  the update-don't-duplicate contract ("a changed fact: revise the existing
  record's fact via a NEW record whose text replaces it — the old one is then
  deletable by condense"), bounding the manifest (newest-N + token cap, the
  `kCaptureLogCharCap` pattern).

- [x] **Step 1: Write the failing test** — seed 3 records; run a pass; assert
  the fake client's prompt contains all 3 facts + the contract line.
- [x] **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
  (Test homes, reality-wins again: the PURE pin (manifest section, contract
  line, empty-manifest = no section) went into test_memory_capture.cpp's
  pure suite via the new buildDistillPrompt seam; the END-TO-END pin (the
  prompt the engine SENT) went into test_memory_condense_apply.cpp as case
  (g) — the fork server grew a CONDENSE_DUMP env that writes the request
  body, and the case drives the DISTILL branch (3 tool calls + a ≥5K-token
  message, condense gate OFF). ManifestRow lives in memory_capture.h now —
  the condense header aliases it ✓ (one shape, two prompts).)
- [x] **Step 5: Gate + commit** — `feat(memory): the distiller sees the manifest — write-time dedup, claude-code shape (G1, Task 4)`.

### Task 5: Recall-time staleness — age surfaced + verify-before-trust (G1, takeaway 4)

**Files:**
- Modify: `src/core/context_manager.cpp` (`buildMemoryBlock` :684-695 — each
  record line gains `(saved N days ago)` from `updatedAt`; the record-section
  header gains the verify-before-trust rule)
- Test: `tests/test_memory_store.cpp` (the block carries the age suffix + the
  header rule; a fresh record reads "saved 0 days ago")

**Interfaces:**
- Consumes: `MemoryRecord::updatedAt` (existing).
- Produces: the injected record lines carry age; the header teaches
  "memories are point-in-time observations — verify file:line claims against
  current code before asserting them" (the claude-code `memoryTypes.ts:245-255`
  shape, our wording).

- [x] **Step 1: Write the failing test.** **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
  (RED: the 4 new assertions — the age suffix ×2 + the header rule ×2.
  One test-side lesson mid-flight: the first GREEN run still failed the
  suffix pins because the SEARCH string omitted the fact's middle words —
  the feature was right, the pin was wrong; fixed, GREEN.)
- [x] **Step 5: Gate + commit** — `feat(memory): recall carries age + verify-before-trust — staleness at the read side (G1, Task 5)`.

### Task 6: Injection ranking + filter + budget (G4)

**Files:**
- Modify: `src/core/context_manager.cpp` — three fixes: (1) the internal-key
  filter moves SQL-side (listMemories' SELECT gains
  `AND key NOT LIKE 'usage.%' AND key NOT LIKE 'subagent.%' AND key NOT LIKE 'seed.%' AND key NOT LIKE 'condense.%'`) so the 32-row cap counts REAL facts
  only; (2) `selectRecords`' budget charge (:619-620) and `buildMemoryBlock`'s
  line estimate (:691) become ONE estimator over the shipped line
  (`estimateTokens("- " + fact + "\n")` — the payload never ships, never
  charges); (3) the confidence-only re-sort (:678-683) becomes the combined
  score `sim * (0.6 + 0.4 * confidence)`, tie-break `updatedAt` DESC then id —
  the similarity ordering survives, confidence modulates, recency breaks ties.
- Test: `tests/test_memory_store.cpp` — (a) a scope with 40 `usage.*` rows +
  5 real facts → all 5 real facts ride (the cap no longer hides them);
  (b) the budget charges the shipped line once (a record whose fact+payload
  would double-charge still fits); (c) ranking: a high-sim/low-confidence
  record vs a lower-sim/high-confidence one order per the formula (pinned
  numbers in the test).

**Interfaces:** consumes nothing new; produces the fixed `selectRecords`/
`buildMemoryBlock` contract (the score formula is THE pin).

- [x] **Step 1: Write the failing tests.** **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
  (RED: 7 failures — the 5 facts pushed past the SQL LIMIT by 40 usage
  rows (:483 ×5), the big-payload record evicted by the fact+payload
  double-charge (:500), and the confidence-only order putting L before H
  (:533) — while the formula's own precondition (scoreH > scoreL, computed
  with the real sketch seam) PASSED, proving the fixture. GREEN: all three
  fixes; the block's record lines and the selection charge now share ONE
  estimator (memoryRecordLine) ✓.)
- [x] **Step 5: Gate + commit** — `fix(memory): injection ranking/filter/budget — the filter before the cap, one estimator, sim×confidence×recency (G4, Task 6)`.

### Task 7: Capture config knobs + the `/distill` verb (G5)

**Files:**
- Modify: `src/core/llama_client.h:90` (LlamaConfig gains `memoryCaptureMinTokens = 5000`,
  `memoryCaptureMinToolCalls = 3`, `memoryCondense = true`,
  `memoryCondenseMinNewRecords = 16`), `src/config.cpp` (the `inference.*`
  seam at :291's shape), `schemas/config.schema.json` (:139's shape),
  `config.example.json`, `src/core/memory_capture.{h,cpp}` (`setTrigger` gains
  its callers — the Agent wires the config; `requestDistill()` sets an atomic
  flag + `wakeCv_.notify_all()`), `src/agent.cpp` (construction passes the
  trigger; the `/distill` control verb), `src/main.cpp` (the slash command)
- Test: `tests/test_config_role_models.cpp`'s shape (a new
  `tests/test_config_memory_capture.cpp` or extend the existing config suite),
  `tests/test_memory_capture.cpp` (the verb forces a pass)

**Interfaces:**
- Consumes: the capture thread (existing), the control-verb mailbox (existing).
- Produces: the four config knobs; `MemoryCapture::requestDistill()` (thread-
  safe, UI→capture); the `/distill` slash command (forces one pass over the
  current session NOW; the Info row from Task 8 reports the outcome).

- [x] **Step 1: Write the failing tests** — config parsing (defaults +
  overrides); the trigger reaches `shouldDistill`; `requestDistill` forces a
  pass even below the trigger (the fake client sees the call).
- [x] **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
  (RED: 8 config-field errors + the requestDistill compile error. Test
  homes: the knob parsing + defaults extended test_config_role_models (the
  schema-validated harness ✓); the force-pinned as apply-suite case (h) —
  below the trigger, the forced pass lands the record, and a SECOND pass
  does not re-fire (the flag is consumed ✓). The trigger-reaches-shouldDistill
  leg is already pinned by case (g)'s growth trigger ✓; the config→trigger
  wiring is the Agent construction (3 lines, exercised by the LIVE test ✓).
  LIVE TEST (the AGENTS.md rule): tmux + MODE=compact + the throwaway
  config with a distill-role provider — the pane shows the [cmd] line + the
  ✻ Info row; the per-run log shows [raw-call] role=distill → generateRaw ok
  → the schema-gate WARN (the prose answer failing the JSON contract = the
  forced pass ran end-to-end). Bonus observation for Task 11: the
  generateRaw SUCCESS line still carries the stale [memory-seed] tag.)
- [x] **Step 5: Gate + commit** — `feat(memory): the capture's config knobs + /distill — setTrigger gets its callers (G5, Task 7)`.

### Task 8: Capture observability — the Info sink + the fallback policy (G6)

**Files:**
- Modify: `src/core/memory_capture.{h,cpp}` (an `InfoSink` — the
  `LlamaClient::setInfoSink` shape at `llama_client.h:272-273`; every capture
  outcome reports: distilled N / gate-refused / transport-failed / role-
  REFUSED), `src/agent.cpp` (wire the sink to the UI the compaction Info
  rows use, `agent.cpp:344`'s shape), `src/core/llama_client.h` (LlamaConfig
  gains `memoryCaptureRoleFallback = false`)
- Test: `tests/test_memory_capture.cpp` (the sink fires per outcome; the
  refusal Info fires ONCE per refusal episode — rate-limited, not every 60s
  retry; the fallback knob on + empty role pool → the call retries on the chat
  pool)

**Interfaces:**
- Consumes: the InfoSink precedent, the role pool (existing).
- Produces: the capture's observability contract (the operator SEES capture
  alive without grepping the log — G9's first bullet) + the fallback policy:
  NO silent chat-pool borrow (the role reservation is deliberate); the knob
  `memory_capture_role_fallback` (default false) is the operator's opt-in
  escape hatch; without it, a missing distill role is LOUD (Info) + honest
  (the span stays undistilled, retried).

- [x] **Step 1: Write the failing tests.** **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
  (RED: the config-field + setInfoSink/setRoleFallback compile errors.
  Test homes — reality wins again: the plan named the PURE capture suite,
  but the sink/fallback behavior needs a CLASS instance (a real store + a
  real client + the fake endpoint), so the pins live in
  test_memory_condense_apply as cases (i)/(j) + the knob parsing extended
  test_config_role_models. (i): no distill provider → refusal, the Info
  fires ONCE per episode (the SECOND forced attempt re-fires the CALL but
  not the row ✓), pass returns false ✓. (j): the fallback knob ON → the
  refused call retries on the CHAT pool, the record lands, no refusal row
  surfaces ✓. The success paths clear the episode flag ✓; the gate-refusal
  rows are NOT episode-limited (the span is dropped, the watermark moves —
  no retry loop) ✓.)
- [x] **Step 5: Gate + commit** — `feat(memory): the capture's Info sink + the loud refusal policy — observability, no silent memory loss (G6/G9, Task 8)`.

### Task 9: The cancel pin (G2 — the audit was WRONG; pin the guarantee + correct the doc)

**Files:**
- Modify: `tests/test_stall_clock.cpp`'s suite shape (a new
  `tests/test_raw_cancel.cpp` or extend the existing raw-call coverage — the
  implementer picks the existing home; NEW loopback-only test, the suite's
  offline contract), `plans/2026-12-25-memory-system-audit.md` (a CORRECTION
  note at G2: the claim was verified wrong — `performWithRotation` calls
  `buildAndStartAttempt` at `llama_client.cpp:1027` which installs the XFERINFO
  cancel hook unconditionally; `isTransientCurlResult` returns false for
  `CURLE_ABORTED_BY_CALLBACK` so the abort is fatal, not retried; the join IS
  prompt — the audit missed the :1027 call site)
- Test: the test IS the deliverable.

**Interfaces:** consumes `LlamaClient::generateRaw` + `cancelCurrent` (existing).

- [x] **Step 1: Write the failing-shape test** — a loopback server that
  accepts then stalls (zero bytes); start `generateRaw` on a thread; after the
  request is in flight, `cancelCurrent()`; assert the call returns within a
  bounded grace (a few seconds — NOT the 300s timeout) with an error/empty
  result. This PINS the guarantee: if a future refactor removes the XFERINFO
  hook from the sync path, THIS test goes red.
- [x] **Step 2: Run it against today's code — it must PASS (the guarantee
  holds); the "failure" is that nothing pins it today.**
  (PASSED with teeth: the abort returned in **661 ms** — the stall server
  accepts and sends zero bytes, the pipe signals readiness, the bounded wait
  fails CLEANLY if the guarantee ever breaks ✓.)
- [x] **Step 3: Wire into tests/CMakeLists.txt; add the audit correction note.**
- [x] **Step 4: Gate + commit** — `test(memory): pin the raw-call cancel guarantee — the audit's G2 was wrong; the test keeps it that way (G2, Task 9)`.

### Task 10: `remember clear` deletes the record too (G7)

**Files:**
- Modify: `src/tools/plugins/tool_remember.cpp` (:44-52 — the clear branch
  reads the KV row first, computes the exact fact text `key + ": " + value`,
  finds the record with that EXACT fact, `deleteRecord`s it — Task 1's
  primitive; the KV delete still succeeds when no record exists — fail-open),
  `tools/tools.json` (the remember description: clear removes BOTH channels)
- Test: `tests/test_tools.cpp` (the remember suite: set → clear → KV gone AND
  record gone AND bands gone; clear with no record → KV delete still works)

**Interfaces:** consumes Task 1's `deleteRecord`. Produces: the dual-write
reconciliation — `clear` is now store-complete. (The cross-scope content-
addressing caveat — the same fact written from two sessions collapses to one
record whose scope is the FIRST writer's — is DOCUMENTED in the tool
description, not fought: the KV row stays per-scope, the record is the learned
channel.)

- [x] **Step 1: Write the failing tests.** **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
  (RED was EXACTLY ONE failure — `gone`: the record survived the clear ✓
  (the divergence, precisely). GREEN: the value is read BEFORE the KV
  delete ✓, the fact computed exactly as set wrote it ✓, the record
  deleted via Task 1's transaction (bands ride ✓ — the band deletion
  itself stays pinned in test_memory_store block 13 ✓); fail-open + the
  honest no-memory report + the cross-scope caveat all pinned (the caveat
  also documented in the tool description ✓ — the plan's ruling ✓).)
- [x] **Step 5: Gate + commit** — `fix(remember): clear deletes the record + bands too — the dual-write divergence closed (G7, Task 10)`.

### Task 11: The log tag + the system-prompt memory contract + the G3 comment (G9/G10/G3)

**Files:**
- Modify: `src/core/llama_client.cpp` (:1484-1519 — the six stale
  `"memory-seed"` tags → `"llama_client"`, the module tag the `[raw-call]`
  lines already use), `prompts/system.md` (a memory section: what the injected
  memory block is, the `remember` contract, AND the parent-relay expectation —
  a child's durable discoveries must be relayed by the parent via `remember`
  (the child has no remember tool — `tools/child-tools.json` verified), since
  the capture never visits child sessions), `src/core/memory_capture.cpp`
  (:221-231 — the G3 comment at `appendWatermark`: the capture's log writes
  interleave with the worker's by design; the seq conflict-retry backstop
  holds; a future "capture never interleaves" assumption would be false),
  `AGENTS.md` (the memory-system bullet: the lifecycle summary)
- Test: none beyond the existing suites (comments/docs; the tag rename is
  log-only).

- [x] **Step 1: Make the edits.** **Step 2: Gate (the suites still green).** **Step 3: Commit** — `docs(memory): the log tag, the system-prompt memory contract, the relay expectation, the G3 comment (G9/G10/G3, Task 11)`.

### Task 12: The operator review surface (G1's missing surface)

**Files:**
- Modify: `src/tools/plugins/tool_remember.cpp` + `tools/tools.json` (a
  `records` action: list the scope's record heads — id-prefix, fact, age,
  status, provenance — bounded; `forget` deletes by id-prefix via
  `deleteRecord`), `src/main.cpp` (the `/memory` slash command: list +
  forget-by-id for the OPERATOR directly, the claude-code `/memory` shape
  adapted to a store instead of files)
- Test: `tests/test_tools.cpp` (the records/forget actions), the `/memory`
  command's suite home (the implementer locates the slash-command coverage)

**Interfaces:** consumes Task 1's `deleteRecord`. Produces: the review
surface — the operator can SEE and FORGET records (the audit's "no
operator-facing review surface" closed).

- [x] **Step 1: Write the failing tests.** **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
  (RED: 9 failures — both actions unknown. The fixture merge lesson
  re-learned: the first GREEN attempt still failed 2 assertions because
  the seed facts differed by ONE word (alpha/beta) — the store's
  near-duplicate merge collapsed them into one chain and `records` lists
  the HEADS ✓ (the superseded id vanished from the listing ✓). Disjoint
  facts fixed it — the lesson is now a comment IN the test ✓. GREEN:
  records lists the heads (id prefix, age, status, provenance, fact ✓
  bounded ✓); forget resolves the exact record by prefix and deletes it
  (bands ride ✓); absent/ambiguous prefixes are honest ✓. LIVE TEST (the
  AGENTS.md rule): two records seeded directly into the store's schema,
  /memory listed both ✓, /memory forget ev_a1 → "forgot" ✓, /memory
  listed beta only ✓ (the pane eyeballed).)
- [x] **Step 5: Gate + commit** — `feat(memory): the operator review surface — remember records/forget + /memory (G1, Task 12)`.

---

## Execution order

The audit's work order, refined: **1 → 2 → 3a → 3b → 4 → 5** (G1's lifecycle,
delete-first so everything downstream consumes the primitive) → **9** (the pin
— independent, cheap, do it early so the guarantee is locked while the
context is fresh) → **6** (G4) → **7 → 8** (G5/G6 — the config seam carries
Task 2/7's knobs together) → **10** (G7 — consumes Task 1) → **11 → 12**
(docs + the surface). Each task ends with the full clean gate green + a
commit; the live-test rule (AGENTS.md) applies to the UI-touching tasks
(7's `/distill`, 12's `/memory`): run the app against the fake server under
tmux and eyeball before the commit.

## Out of scope (recorded so it is not "rediscovered")

- REA's budget retune / the parts-model refactor / reasoning persistence —
  separate plans (the reasoning-mirror plan lands separately; the capture's
  reasoning-event rendering folds in THEN, not here).
- Claude-code's LLM recall selection (`findRelevantMemories`' side-query) —
  noted as the future upgrade path if band-similarity recall quality
  disappoints; the audit's G4 fix (fold confidence/recency into similarity)
  is the cheap path and ships now.
- The bot's condense design (the 2026-10-26 Task 4 shape) — superseded by
  this plan's reference-grounded design; its guards survive as the safety net.
- A per-scope storage cap / eviction — claude-code's verified answer: the READ
  side caps (the injection budget), storage grows; the condense pass is the
  lifecycle, not a TTL.