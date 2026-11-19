# The single child path — implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Every subagent child drives the async engine over the typed session log, so the seed rides every child's request, `conversation_history` leaves the engine path, and the sync engine is deleted.

**Architecture:** `SubagentRunner::run()` delegates to the existing `runParallel()` wave machinery with one child (N = 1); the seed's identity rides the seed event's structured payload and is projected into `ProjectedMessage`; the request-shape log reads those fields (no text matching); the child's system event is written before the seed so the surface's node 0 stays the system; the dead sync engine and its rate-limit pre-flight are deleted.

**Tech Stack:** C++17, CMake/Ninja, jsoncpp, SQLite (the typed log), the fake SSE server for child-path tests.

**Spec:** `plans/2026-11-19-single-child-path-design.md` (approved 2026-11-19).

## Global Constraints

- **NO commits.** The operator's standing rule: the bundle stays uncommitted until their live test. A task ends when its build + its targeted test are green, never with `git commit`.
- The operator's live app runs on this tree; never touch `nexus-agent.db` rows.
- TDD every task: write the failing test, run it, watch it fail, implement, run it green.
- Doxygen `///` for members and `/** */` for banners; 2-space indent; trailing-underscore members.
- The clean gate (end of the plan): `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` — all pass.
- The memory-block budget stays `nexus::kMemoryInjectionTokenBudget` (16384); the seed budget stays `kSeedTokenBudget` (1024).
- Never write to `conversation_history` in new code (read-only archive).

## Review Focus

1. A failed child whose body is a bare `CURL error …` must reach the model as an `Error:`-prefixed tool result (the plugin's contract + the UI's error paint).
2. A child of an empty parent (no facts, no checkpoint) must ship no seed and write no empty seed event.
3. A child's system prompt must carry **no** memory block (the seed is the only handoff); a leaked block duplicates the facts and spends the child's window.
4. A child's first surface event must be `system/message` (the compaction's node-0 invariant) for every dispatch.
5. A single child must keep its tools, the wave's token line, and a settled lane label that is never the session id.

---

### Task 1: The seed's structured descriptor (payload + projection)

**Files:**
- Modify: `src/tools/subagent.h` (`SeedHandoff` struct, ~264-270)
- Modify: `src/tools/subagent.cpp` (`buildSeed` ~152-158, `prepChildSession` event write ~182-189)
- Modify: `src/core/session_projection.h` (`ProjectedMessage` ~28-36)
- Modify: `src/core/session_projection.cpp` (`projectSurface` ~89-151)
- Test: `tests/test_session_projection.cpp`

**Interfaces:**
- Produces: `ProjectedMessage{std::string seedFormat; long long seedFacts = 0; bool seedHasCheckpoint = false; std::string seedDigest;}` and the seed event payload member `"seed":{"format","facts","checkpoint","digest"}`. Task 2 consumes the fields; Task 4's end-to-end test consumes the payload.

- [ ] **Step 1: Write the failing test** — in `tests/test_session_projection.cpp`, add a case: a `FoldResult` with two nodes — node 0's data is `{"surfaceOp":"append","role":"user","message":{"content":"facts"},"seed":{"format":"nexus-seed-v1","facts":3,"checkpoint":true,"digest":"deadbeef"}}`, node 1's is a plain `user/message`. Assert the projected node 0 has `seedFormat == "nexus-seed-v1"`, `seedFacts == 3`, `seedHasCheckpoint == true`, `seedDigest == "deadbeef"`, and node 1 has `seedFormat.empty() && seedFacts == 0 && !seedHasCheckpoint`.

- [ ] **Step 2: Run it** — `cmake --build build --target test_session_projection && ./build/tests/test_session_projection` → FAIL (no such members).

- [ ] **Step 3: Implement**
  - `subagent.h`: add `bool hasCheckpoint = false;` to `SeedHandoff`.
  - `subagent.cpp` `buildSeed`: set `handoff.hasCheckpoint = !checkpoint.empty();`.
  - `subagent.cpp` `prepChildSession`, the seed event write: on the same `u` object, add `u["seed"]["format"] = seed.formatId; u["seed"]["facts"] = (Json::Int64)seed.entries; u["seed"]["checkpoint"] = seed.hasCheckpoint; u["seed"]["digest"] = seed.digest;`.
  - `session_projection.h`: add the four fields to `ProjectedMessage`.
  - `session_projection.cpp`: in `projectSurface`, just before `out.push_back(std::move(m))` (after the role/type chain, ~line 148), lift the descriptor: if `payload["seed"]` is an object `s`, fill `m.seedFormat = s.get("format","").asString()`, `m.seedFacts = s.get("facts",0).asInt64()`, `m.seedHasCheckpoint = s.get("checkpoint",false).asBool()`, `m.seedDigest = s.get("digest","").asString()`. (The function parses `node.data` itself — the test builds `FoldNode`s whose `data` is the JSON string.)
  - No text search anywhere — the fields come from the parsed object.

- [ ] **Step 4: Run it green** — `./build/tests/test_session_projection` → PASS. Also build the full tree (`cmake --build build`) — additive fields must not break callers.

---

### Task 2: The request-shape line reads structured fields

**Files:**
- Create: `src/core/request_shape.h`
- Modify: `src/core/llama_client.cpp` (delete the file-local `requestShapeSummary` ~3181-3230; hoist the `projected` declaration at ~4674 out of the request-build block; the async call site ~4779-4787; delete the sync-path log block at ~2217-2224)
- Modify: `tests/CMakeLists.txt`
- Test: `tests/test_request_shape.cpp`

**Interfaces:**
- Consumes: `ProjectedMessage` (Task 1).
- Produces: `std::string nexus::requestShapeSummary(const Json::Value& shipped, const std::vector<nexus::ProjectedMessage>& projected)` — `msgs`/`roles` from `shipped`; the seed line from the first projected message with `!seedFormat.empty()`.

- [ ] **Step 1: Write the failing test** — `tests/test_request_shape.cpp` (plain `main`, `CHECK` macro): `shipped` = a 2-element array `[{role:system},{role:user}]`; `projected` = one message with `seedFormat="nexus-seed-v1"`, `seedFacts=3`, `seedHasCheckpoint=true`, `seedDigest="deadbeefcafe"`. Assert the result contains `msgs=2`, `roles=[system,user]`, `seed=nexus-seed-v1 facts=3 checkpoint=yes digest=deadbeefcafe`. Second case: an empty projection → contains `seed=absent`.

- [ ] **Step 2: Run it** — add the target `test_request_shape` (link `jsoncpp_lib`) + the `tests` DEPENDS entry; build it → FAIL (no header).

- [ ] **Step 3: Implement** — header-only: roles joined with `,`; the seed segment `seed=<format> facts=<n>[ checkpoint=yes] digest=<digest>`; `seed=absent` when none. Then in `llama_client.cpp`: include the header, delete the old helper, hoist `projected` out of the request-build block so the log site can pass it, and call `requestShapeSummary(req.messages, projected)`. Delete the sync path's `[request-shape]` block (the `generate()` path's line) — its memory is `none` by construction and the path dies in Task 5.

- [ ] **Step 4: Run it green** — `./build/tests/test_request_shape` → PASS; `cmake --build build` clean.

---

### Task 3: The child's system event lands before the seed

**Files:**
- Modify: `src/tools/subagent.cpp` (`prepChildSession`, before the seed event append ~176-189)
- Test: `tests/test_subagent.cpp` (the existing seed-handoff case)

**Interfaces:**
- Produces: the child session's first surface event is `system/message`; the seed event follows. `selectCompactionSpan`'s node-0 invariant then holds unchanged (no selector code change).

- [ ] **Step 1: Write the failing test** — in `test_seed_handoff`, after the child session is prepared, read `ctx.getEvents(child)` and assert the first event whose type satisfies `nexus::isSurfaceEventType` (`src/core/session_fold.h`) is `system/message`.

- [ ] **Step 2: Run it** → FAIL (the seed is first today).

- [ ] **Step 3: Implement** — in `prepChildSession`, before appending the seed event, when `ctx_->hasEventType(child, "system/message")` is false, append a `system/message` surface event: build `Json::Value s; s["role"]="system"; s["message"]["content"] = systemPromptProvider_ ? systemPromptProvider_() : std::string();`, then `ctx_->appendEvent(child, "system/message", nexus::surfacePayload(Json::writeString(wb, s)))` with the same `wb` settings as the seed write. This records the session's system prompt; the wire still ships the request-time composed prompt.

- [ ] **Step 4: Run it green** — `./build/tests/test_subagent` → the seed case PASSES.

---

### Task 4: `run()` is a wave of one

**Files:**
- Modify: `src/tools/subagent.h` (`ChildRequest` gains `std::string origin;`)
- Modify: `src/tools/subagent.cpp` (`run()` ~366-496; `runParallel`'s tag ~636 and its Settled event ~746-752; `beginChild` ~544-556)
- Modify: `src/core/llama_client.h` (`setMemoryInjection(bool)`, member `bool memoryInjection_ = true;`)
- Modify: `src/core/llama_client.cpp` (guard the `buildMemoryBlock` call at ~4757-4767 with `memoryInjection_`)
- Test: `tests/test_subagent.cpp`

**Interfaces:**
- Consumes: `ChildRequest`, `runParallel`, `beginChild`, `prepChildSession` (all existing).
- Produces: `run()` returns the wave's body on success and `{}` + `error` (leading `"Error: "` stripped) on `!ok`; every child client has memory injection off.

- [ ] **Step 1: Write the failing tests** — in `tests/test_subagent.cpp`, four cases:

  **(a) The seed rides a single `run()`.** Modeled on the parallel wave's setup (~630-660): a parent ctx with one operator record (via `ctx->rememberRecord(...)`) and a checkpoint; `setenv("LLAMA_DUMP_REQUEST_DIR", reqDir)`; spawn the fake SSE server; build `SubagentRunner` with the parent config; call `runner.run("seed-check", "Where is cpp-tui vendored?", "", err)`; unset the env. Assert:
  - the body contains `completed`;
  - the newest `req-*.json` in `reqDir` parsed as JSON has a `messages` entry whose `role=="user"` and whose content contains the record's fact (the seed rode);
  - the `system` message does **not** contain `# Distilled` and does **not** contain `# Memory` (no block in the child).

  **(b) The empty parent ships no seed.** The same harness with a fresh parent ctx (no records, no checkpoint KV row): assert the body contains `completed`; the newest `req-*.json` has **no** `role=="user"` message before the task whose content starts with the seed banner `"[seed nexus-seed-v1"`; and the child session's typed events contain **no** event whose payload has a `seed` object (`ctx->getEvents(child)` walked with jsoncpp — the event is absent, not empty).

  **(c) The `!ok` mapping keeps exactly one `Error: ` prefix.** Two failure classes, both through `run()`:
  - *An already-prefixed refusal* — set the KV `subagent.depth` to the max, so the child is depth-refused (the wave's body is `"Error: subagent delegation depth exceeded (max N)"`). Assert `run()` returns `{}`, `err` is non-empty, and `err` does **not** start with `"Error: "` (the wave's one prefix was stripped).
  - *A bare engine fault* — point the provider block's `apiUrl` at a fake server that answers HTTP 500, so the wave's failure body is the bare `"HTTP error …"` text. Assert `run()` returns `{}` and `err` starts with `"HTTP error"` (no prefix added by `run()`).

  In both cases the plugin's composition `"Error: " + err` must contain **exactly one** `"Error: "` and never `"Error: Error:"` — the model-visible text equals today's.

  **(d) The Settled label.** With the runner's `setChildEventSink` (`src/tools/subagent.h`) capturing Settled `ChildEvent`s, assert the single child's Settled event has `description == "seed-check"` (not the session id) — the wave's Settled event must carry the request's description.

- [ ] **Step 2: Run it** → FAIL (the seed is absent in (a) — today's `run()` uses the sync engine; (b)–(d) also fail or are vacuous until the delegation exists).

- [ ] **Step 3: Implement**
  - `run()`: keep the context-store / active-session / non-empty-prompt checks; build `ChildRequest{description, prompt, model}` with `origin="run"`; `std::atomic<bool> never{false};` `auto results = runParallel({req}, never);` return `results.front().body` on ok; on `!ok` set `error` to the body with ONE leading `"Error: "` stripped (if present) and return `{}`. The depth gate is `runParallel`'s (do not duplicate it in `run()`).
  - `runParallel`: tag = `req.origin.empty() ? "parallel" : req.origin`; the Settled event sets `description` and `background` from the request.
  - `beginChild`: `client->setMemoryInjection(false);`.
  - `llama_client.h/.cpp`: the flag + the guard around the `buildMemoryBlock` call.

- [ ] **Step 4: Run it green** — `./build/tests/test_subagent` → PASS (all four new cases + the existing wave cases).

---

### Task 5: Delete the sync engine

**Files:**
- Modify: `src/core/llama_client.h` (delete the `generate` declaration)
- Modify: `src/core/llama_client.cpp` (delete `LlamaClient::generate`, lines 1910–3087)
- Modify: `src/core/llm_rate_limiter.h` (delete `kRateLimitOutputAllowance` + `estimateRequestTokens`)
- Delete: `tests/test_rate_limit_estimate.cpp`
- Modify: `tests/CMakeLists.txt` (drop the `rate_limit_estimate` target + DEPENDS entry)
- Modify: `tests/test_subagent.cpp` (the nudge case ~462-540 → the async engine; the parity case ~552-580 → drop the sync leg)

**Interfaces:**
- Consumes: nothing new.
- Produces: no `LlamaClient::generate` symbol; `performWithRotation` and `generateRaw` remain (the raw one-shots).

- [ ] **Step 1: Re-point the nudge test** — drive the async engine (`beginTurn` + `pumpActiveTurn` + `takeTurnResult`, the pattern at ~562-570) and keep the same assertions (the recovered tool runs; the tools ship; the leak is not the answer). Run it → FAIL until the re-point is correct.

- [ ] **Step 2: Delete the sync engine** — remove the function + its declaration; compile (`cmake --build build`). Every compile error names a helper that only the sync path used — delete or re-home each (do not silence with `(void)`).

- [ ] **Step 3: Delete the dead rate-limit pre-flight pieces** — remove `estimateRequestTokens` + `kRateLimitOutputAllowance` and the test target; `checkRateLimit` itself stays (the public limiter API, used by tests only).

- [ ] **Step 4: Verify no callers** — `grep -rn "\.generate(" src/ tests/` → only `generateRaw` call sites; `grep -rn "estimateRequestTokens" src/ tests/` → none.

- [ ] **Step 5: Build + the targeted suites** — `cmake --build build && ./build/tests/test_subagent && ./build/tests/test_session_projection && ./build/tests/test_request_shape && ./build/tests/test_context_compaction` → PASS.

---

### Task 6: The clean gate + the live proof

**Files:** none (verification only).

- [ ] **Step 1: The clean gate** — `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build` → 100% passed (the count is whatever the suite holds; zero failures).

- [ ] **Step 2: The live run** — restart the app (`tmux -L nim`, `LLAMA_DUMP_REQUEST_DIR=/tmp/opencode/live-nim/reqs`, `--config config.json`) and issue ONE sequential subagent prompt. Confirm in the newest log:
  - the child's `[request-shape]` line carries `seed=nexus-seed-v1 facts=N digest=…` (not `absent`), `memory=none`;
  - the dumped child request's `messages` contain the seed's `user` message before the task;
  - the child answers (no rate-limit refusal — the pre-flight is gone);
  - the child's session events begin with `system/message`, then the seed.

- [ ] **Step 3: Hand over** — report the evidence and leave the tree uncommitted for the operator's own live test.
