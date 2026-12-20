# Tool-loop cap (graceful stop) + markdown compaction summary + binary-guard edge holes — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** At the tool-iteration cap the turn ends **gracefully** with the model's summary (opencode parity) instead of an error row; the compaction summary renders as **markdown** and survives a resume; the binary tool-output guard stops letting escaped control bytes through and covers the background-job notice.

**Architecture:** Three independent workstreams, each with its own RED→GREEN cycle, executed in this order (1–2 engine, 3 UI, 4–6 core). Workstream 1 adds one config knob (`inference.max_tool_iterations`) and one per-request flag (`finalStepNoTools`); the final step ships a request with **no tools catalog** and the ported `MAX_STEPS_PROMPT`, and the model answers with text only. Workstream 2 adds a typed `AgentEvent::CompactionSummary` + a transcript row kind that renders markdown. Workstream 3 replaces the binary guard's field whitelist + raw-text fallback with **one recursive walk over the decoded envelope**.

**Tech Stack:** C++17, CMake (Ninja), RapidJSON (vendored, the only JSON library), libcurl, SQLite3, nexustui (vendored `third_party/nexus-tui/`), plain `main()`-style tests with asserts, CTest.

**Spec:** `plans/2026-12-12-tool-loop-cap-and-compaction-summary-design.md` (operator-approved: A3 with default cap 128, B1, fix I1–I4).

## Global Constraints

- **No commits without explicit operator instruction.** The "Commit" steps below are replaced by "stage nothing; report the diff".
- **Never modify production DB rows.** `nexus-agent.db` is read-only (open it as `file:nexus-agent.db?mode=ro`). Test harnesses use their own `db_path` under `/tmp/opencode/`.
- **RapidJSON only** — no jsoncpp, no `Json::Value` in any new interface.
- **Doc comments are Doxygen-style** (`///` for members, `/** */` for banners); free-form `//` only for inline rationale.
- 2-space indent, Google-ish naming (`camelCase` methods, `trailing_` members).
- **The gate** (the only claim of "green" is this command's output):
  `cmake --build build-cat --clean-first --target tests && cmake --build build-cat && ctest --test-dir build-cat --output-on-failure`
- Work **inline** in the operator's tree (no worktree); build in `build-cat/`.
- The engine changes touch the **worker thread** only; the UI changes touch the **UI thread** only. No new threads.
- Tests are **offline**: loopback (`127.0.0.1`) HTTP peers only, no outbound network.
- Any change touching `src/main.cpp` is **live-tested** (fake SSE server, isolated `db_path`) before it is reported as done.
- The tracked `tools/lib/libtool_*.so` are rebuilt whenever a **plugin** source changes (none of these tasks touch a plugin source — `job_registry.cpp` is host-side, not a plugin).

## Review Focus

Five input classes the spec implies; each gets a test in the task that owns the code.

1. **The schema carrier emits a tool call in TEXT during the final step** (no catalog shipped, but `response_format` still describes the native assistant message) → the call is dropped, the prose is kept, the turn ends normally (Task 2).
2. **A steer arrives while the final step is in flight** → it must not be lost; the final step drains steers like every other close site (Task 2).
3. **A compaction fires with NO compaction sink wired** (a headless embedding, a test) → the summary is still surfaced through the Info fallback, never dropped (Task 3).
4. **A tool envelope carries the binary payload in a NESTED object or array member** → that member is replaced in place and the envelope stays valid JSON with its metadata (Task 4).
5. **A background job's stdout tail is binary while its stderr is text** → only the binary tail is replaced; the notice stays readable and keeps its exit status (Task 5).

---

### Task 1: The iteration-cap knob (config surface)

**Files:**
- Modify: `src/core/llama_client.h` (the `LlamaConfig` struct, near `maxTokens`)
- Modify: `src/config.cpp` (`applyInference`)
- Modify: `schemas/config.schema.json`, `config.example.json`, `schemas/default.json`
- Test: `tests/test_provider_knobs.cpp`

**Interfaces:**
- Consumes: nothing (first task).
- Produces: `nexus::LlamaConfig::maxToolIterations` — `int`, default **128**; `0` = unbounded. Read by Task 2 as `req.cfgSnap.maxToolIterations` (the request snapshots the whole config at `llama_client.cpp:1861`).

- [ ] **Step 1: Write the failing test** — in `tests/test_provider_knobs.cpp`, add a block that writes a temp config JSON with `"inference": {"max_tool_iterations": 200}` and asserts `cfg.llama.maxToolIterations == 200`; a second case with the key absent asserts `== 128`; a third with `"max_tool_iterations": 0` asserts `== 0` (unbounded). Use the file's existing temp-config helper; the assertion macro is the file's existing `CHECK`.

- [ ] **Step 2: Run the test to verify it fails** — `cmake --build build-cat --target test_provider_knobs && ./build-cat/tests/test_provider_knobs` → Expected: FAIL (the field does not exist / does not parse).

- [ ] **Step 3: Implement the field and the parse** —
  - `src/core/llama_client.h`, in `LlamaConfig` (next to `int maxTokens = 8192;`):
    ```cpp
    /// The tool-call loop's outer bound: the number of tool ROUNDS one turn
    /// may run before the engine takes the final (tool-free) step. 0 =
    /// unbounded (opencode's "unset" shape). Default 128.
    int maxToolIterations = 128;
    ```
  - `src/config.cpp`, in `applyInference` (next to the `max_tokens` parse):
    ```cpp
    if (inf.HasMember("max_tool_iterations"))
      cfg.maxToolIterations = nexus::getInt(inf, "max_tool_iterations", cfg.maxToolIterations);
    ```
  - `schemas/config.schema.json`: under `inference.properties`, add
    `"max_tool_iterations": { "type": "integer", "minimum": 0 }` (with a one-line description: the tool rounds per turn; 0 = unbounded).
  - `config.example.json` + `schemas/default.json`: add the key with the default `128` (comment style matching each file's existing inference block).

- [ ] **Step 4: Run the test to verify it passes** — `cmake --build build-cat --target test_provider_knobs && ./build-cat/tests/test_provider_knobs` → Expected: PASS.

- [ ] **Step 5: Stage nothing; report the diff** (operator rule: no commits).

---

### Task 2: The graceful final step (opencode parity)

**Files:**
- Modify: `src/core/llama_client.h` (`InflightRequest`), `src/core/llama_client.cpp` (`stepToolCallPending`, the body build, the reply close)
- Modify: `src/core/build_request_body.h`, `src/core/build_request_body.cpp`
- Test: `tests/test_tool_loop_cap.cpp` (new), `tests/CMakeLists.txt` (register + add to the aggregate `tests` target's `DEPENDS`)

**Interfaces:**
- Consumes: `LlamaConfig::maxToolIterations` (Task 1).
- Produces:
  - `InflightRequest::finalStepNoTools` — `bool`, default `false`.
  - `nexus::buildRequestBody(const Provider&, const rapidjson::Value& messages, const rapidjson::Value& tools, const rapidjson::Value& responseFormat, bool sendToolChoice, bool stream = false, bool suppressTools = false)` — a new **trailing defaulted** parameter. When `suppressTools` is true the body ships **neither** `tools` nor `tool_choice`.

- [ ] **Step 1: Write the failing test** — `tests/test_tool_loop_cap.cpp` (new file). Model it on `tests/test_steer_rearm.cpp`'s harness (a `FakeServer` on `127.0.0.1` that counts requests and captures each request body; a `nexus::LlamaClient` with `cfg.apiUrl` pointed at it, `cfg.stream = false`, `cfg.maxContextTokens = 128000`, `cfg.maxContextTokensSet = true`, `cfg.memoryCapture = false`, `cfg.maxToolIterations = 3`; a `nexus::ToolManager` with ONE **virtual** tool registered via `registerVirtualTool("probe", "probe", schema, dispatcher)` so the engine has a catalog and an executable; the worker spawned with `concurrency::spawn` + `client.processAsyncBatch(...)`; the prompt sent with `concurrency::send`).
  The fake server answers **every** request with a native tool call to `probe` **except** the request whose body has **no** `tools` member, which it answers with `{"choices":[{"message":{"role":"assistant","content":"SUMMARY: work done; remaining: none"}}]}`.
  Assertions:
  1. the server saw exactly **4** requests (3 tool rounds + the final step);
  2. request 4's body has **no** `tools` member (the catalog was suppressed);
  3. requests 1–3 **do** have a `tools` member;
  4. the engine's final reply content is `"SUMMARY: work done; remaining: none"` — **not** a string containing "exhausted maximum iterations";
  5. the reply sink fired with that content and the turn closed normally (no `!error`).

- [ ] **Step 2: Run the test to verify it fails** — `cmake --build build-cat --target test_tool_loop_cap && ./build-cat/tests/test_tool_loop_cap` → Expected: FAIL (the engine hard-errors at the cap with "exhausted maximum iterations", so assertion 4 fails).

- [ ] **Step 3: Implement the body-build gate** — `src/core/build_request_body.h` + `.cpp`: add the trailing `bool suppressTools = false` parameter. In the builder, when `suppressTools` is true: **omit** the `tools` member entirely and **omit** `tool_choice` (a `tool_choice` without a catalog is rejected by some providers). Update the file's header comment to document the new parameter and the reason.

- [ ] **Step 4: Implement the cap branch** — `src/core/llama_client.cpp`, `stepToolCallPending`:
  - Replace the hard error with:
    ```cpp
    const int cap = req.cfgSnap.maxToolIterations;  // 0 = unbounded
    if (cap > 0 && req.iteration > cap) {
      // THE FINAL STEP (opencode parity): tools are disabled for ONE more
      // request and the model MUST answer with text only.
      req.finalStepNoTools = true;
      ... append the max-steps instruction to req.messages (transient) ...
      Provider p = req.perRequestRotator->currentProvider();
      buildAndStartAttempt(req, p);
      req.phase = InflightPhase::InflightHTTP;
      return true;   // the caller adds the handle to the multi
    }
    ```
  - The instruction message (a file-local `constexpr const char* kMaxStepsPrompt` next to the function, text ported from `packages/core/src/session/runner/max-steps.ts` of the opencode reference): "CRITICAL - MAXIMUM STEPS REACHED … Tools are disabled for this final response. Respond with text only. … MUST provide a text response summarizing the work done so far … a list of any remaining tasks … recommendations for what should be done next." Appended as an **assistant**-role message (opencode's shape) to `req.messages`; it is **transient** (never written to the durable log).
  - `src/core/llama_client.cpp`, the body build (`buildAndStartAttempt`): pass `req.finalStepNoTools` as the new `suppressTools` argument.

- [ ] **Step 5: Implement the final-step close** — in `stepToolCallPending`, **before** the cap branch: when `req.finalStepNoTools` is already set and the reply carries tool calls (the schema carrier writes the call as text), drop the calls and close the turn normally:
  ```cpp
  if (req.finalStepNoTools) {
    req.reply.toolCalls.clear();
    req.phase = InflightPhase::Done;
    req.finalReply = std::move(req.reply);
    req.finalOk = true;
    return false;
  }
  ```
  The prose reaches the UI through the same path the normal final reply uses (verify which sink call emits `req.finalReply.content` — the `stepFinalReply`/turn-close site — and route the final step's prose through **that** site, so the UI shows the summary as the turn's reply).

- [ ] **Step 6: Drain the steers at the final step** — the final step is a close site: drain the pending steers exactly like the sibling close sites (the interrupt path and the clean-close path) so a steer that arrived during the final step is never lost (Review Focus #2).

- [ ] **Step 7: Run the test to verify it passes** — `cmake --build build-cat --target test_tool_loop_cap && ./build-cat/tests/test_tool_loop_cap` → Expected: PASS (4 requests, request 4 tool-free, the final reply is the summary).

- [ ] **Step 8: Add the Review Focus pins** — extend `tests/test_tool_loop_cap.cpp`:
  - the **schema carrier** case: the final request's body carries `response_format` (not `tools`), the server answers with a text-shaped native message containing a `tool_calls` array → the engine keeps the prose, drops the call, and the turn ends normally;
  - the **steer** case: a steer queued while the final step is in flight is not lost (it is delivered after the turn closes).
  Assert the same four invariants as the main case.

- [ ] **Step 9: Register the test** — `tests/CMakeLists.txt`: add `test_tool_loop_cap` (the same target shape as `test_steer_rearm`: the sources it needs — `src/core/llama_client.cpp`, `src/core/context_manager.cpp`, `src/core/model_catalog.cpp`, `src/core/session_projection.cpp`, `src/core/tool_validator.cpp`, `src/core/http_retry.cpp`, `src/core/build_request_body.cpp`, `src/core/sse_adapter.cpp`, `src/tools/tool_manager.cpp`, `src/tools/job_registry.cpp`, `src/tools/subagent.cpp` — copy the exact list from the `test_steer_rearm` target) **and** add `test_tool_loop_cap` to the aggregate `add_custom_target(tests DEPENDS …)` list (the "Not Run" trap: a test missing from `DEPENDS` is never run by the gate).

- [ ] **Step 10: Stage nothing; report the diff.**

---

### Task 3: The compaction summary as a markdown row (B1)

**Files:**
- Modify: `src/core/llama_client.h` (the sink type + setter + snapshot), `src/core/llama_client.cpp` (`compactSurface`)
- Modify: `src/agent.h` (`AgentEvent`), `src/agent.cpp` (the wiring)
- Modify: `src/main.cpp` (the painter + the replay handler)
- Test: `tests/test_compaction_summary.cpp` (new), `tests/CMakeLists.txt`

**Interfaces:**
- Consumes: nothing from Tasks 1–2.
- Produces:
  - `nexus::LlamaClient::CompactionSink` — `std::function<void(const std::string& summary)>`; `void setCompactionSink(CompactionSink sink);`
  - `agent::AgentEvent::CompactionSummary` — a new `Type`; the summary body rides the existing `text` field.
  - The transcript event kind `"compaction_summary"` with payload `{"text": "<summary>"}`.

- [ ] **Step 1: Write the failing test** — `tests/test_compaction_summary.cpp` (new): two blocks.
  - **Block A (the engine seam):** drive a compaction through `LlamaClient` (a fake server whose summarizer call answers with a markdown summary: `"## Earlier work\n\n- did **X**\n- did Y"`), wire `setCompactionSink`, and assert the sink fired **once** with that markdown body (and that the Info sink received the header but **not** the summary body).
  - **Block B (the renderer):** assert `nexus::renderMarkdown(summary, …)` yields styled spans for the heading and the bold run (the markdown renderer is the one the agent replies use — `src/tui/mini_highlight.h`).
  Model the fake-server + client setup on `tests/test_steer_rearm.cpp`; the compaction is forced through the client’s public compaction entry (the `/compact` control verb path or the public compaction method — use whichever the header exposes; if none is public, drive the automatic gate by lowering `cfg.maxContextTokens`).

- [ ] **Step 2: Run the test to verify it fails** — `cmake --build build-cat --target test_compaction_summary && ./build-cat/tests/test_compaction_summary` → Expected: FAIL (no compaction sink exists).

- [ ] **Step 3: Add the engine sink** — `src/core/llama_client.h`: `using CompactionSink = std::function<void(const std::string& summary)>;` + `void setCompactionSink(CompactionSink sink);` + a `compactionSinkSnapshot()` helper (the same mutex-guarded snapshot shape as `infoSinkSnapshot`). `src/core/llama_client.cpp`, `compactSurface`: replace `info(summary)` with the compaction sink call, **and keep the Info fallback** when no sink is wired (Review Focus #3 — the summary is never dropped):
  ```cpp
  if (auto cs = compactionSinkSnapshot()) cs(summary);
  else if (auto info = infoSinkSnapshot()) info(summary);
  ```

- [ ] **Step 4: Add the typed event** — `src/agent.h`: `CompactionSummary,` in the `Type` enum with a doc comment. `src/agent.cpp`: wire the engine's compaction sink to `sink_({AgentEvent::CompactionSummary, s});` (the sink marshals to the UI thread as every other event does).

- [ ] **Step 5: Paint the markdown row** — `src/main.cpp`:
  - a new painter lambda `appendCompactionSummary(const std::string& text)` that renders the body through the **agent-reply renderer** (`nexus::renderMarkdown` + `nexus::appendSpans` + `miniTheme()`, exactly as `addAgentRow` does at `main.cpp:1510-1515`) into a plain paragraph (no ● gutter — the "✻ compacted N message(s)…" Info row above carries the marker);
  - the event handler: `case agent::AgentEvent::CompactionSummary:` → the painter;
  - **persist**: the painter records a transcript event of the kind `"compaction_summary"` with the payload `{"text": …}` via `curTarget->record("compaction_summary", payload)` (the same recorder the other rows use);
  - **replay**: in the replay loop (`main.cpp` ~line 2817), add `else if (e.kind == "compaction_summary")` → the same painter, so a resumed session paints the identical markdown row (the replay must not re-record itself — use the file's existing replay-suppression mechanism, the same one `appendLine` relies on).

- [ ] **Step 6: Run the test to verify it passes** — `cmake --build build-cat --target test_compaction_summary && ./build-cat/tests/test_compaction_summary` → Expected: PASS.

- [ ] **Step 7: Register the test** — `tests/CMakeLists.txt`: add `test_compaction_summary` (the source list it needs — copy the shape of `test_steer_rearm`'s list minus the mailbox-specific parts) **and** add it to the aggregate `tests` target's `DEPENDS`.

- [ ] **Step 8: Live-test the UI** — start the fake SSE server (`scripts/loadtest/fake_sse_server.py`) with an isolated `db_path`, drive a turn that compacts, and **capture the pane**: the summary must render as markdown (a heading/bold run visibly highlighted), and a `--resume` of the same session must show the identical row. Eyeball the capture before reporting.

- [ ] **Step 9: Stage nothing; report the diff.**

---

### Task 4: The binary guard — one recursive walk over the decoded envelope (I1 + I2)

**Files:**
- Modify: `src/core/tool_output.h`
- Test: `tests/test_tool_output.cpp`

**Interfaces:**
- Consumes: nothing.
- Produces: `inline bool neutralizeBinaryMembers(rapidjson::Value& node, rapidjson::Document::AllocatorType& alloc)` — walks objects/arrays recursively; every **string** member judged by `looksBinary` is replaced **in place** with `binaryMarker(value.size())`; returns true when anything was replaced. `truncateToolResult`'s existing signature and contract are unchanged.

- [ ] **Step 1: Write the failing test** — extend `tests/test_tool_output.cpp`:
  - **Block 15 (I1, the escape hole):** the input `{"exit_code":0,"data":"<7 C0 control bytes>"}` → the result must NOT contain the raw control bytes, must still parse as JSON, and must still carry `"exit_code":0`.
  - **Block 16 (nested):** `{"exit_code":0,"nested":{"deep":["<4 control bytes>","ok"]}}` → the nested member is replaced in place, the envelope stays valid JSON, `"ok"` survives.
  - **Block 17 (I2, the structure survives):** an envelope whose **un-inspected** field carries invalid UTF-8 → the result is still valid JSON and keeps its other members (no whole-envelope collapse).
  - **Block 18 (an array root):** `["<7 control bytes>","ok"]` → the offending element is replaced, the array stays valid JSON.
  - **Block 19 (the log is untouched / purity):** the input string is unchanged after the call, and calling the helper twice yields byte-identical output (idempotence — the live path and the replay path each apply it once to the same raw log string, so the two copies stay identical).

- [ ] **Step 2: Run the test to verify it fails** — `cmake --build build-cat --target test_tool_output && ./build-cat/tests/test_tool_output` → Expected: FAIL (Block 15 passes the control bytes through; Blocks 16–18 collapse the envelope).

- [ ] **Step 3: Implement the walk** — `src/core/tool_output.h`:
  ```cpp
  /// Replace every BINARY string member of the DECODED tree in place.
  /// The verdict is taken on the decoded value (the writer escapes control
  /// bytes, so the raw text cannot be judged) and only the offending member
  /// is replaced — the envelope stays valid JSON and its metadata survives.
  inline bool neutralizeBinaryMembers(rapidjson::Value& node,
                                      rapidjson::Document::AllocatorType& alloc);
  ```
  - objects: iterate `MemberBegin()`…`MemberEnd()`, recurse into each member's value;
  - arrays: iterate the elements, recurse;
  - a string member: `if (looksBinary(v.GetString(), v.GetStringLength())) v.SetString(binaryMarker(len).c_str(), alloc);`
  - `truncateToolResult`: when the parsed root is an **object or an array** → walk it, then re-serialize (the structure and the metadata survive). When the root is a **string** → the existing plain-text path. When the root is a **scalar** or the parse **fails** → the existing raw-text path (the last-resort net).
  - Remove the field whitelist (`stdout, stderr, output, content, text`) — the walk covers every string member.
  - Update the file's banner: the "keeps its structure / the metadata survives" claim becomes true; document the threshold semantics (≥ 4 control bytes) and the U+FFFD rule as deliberate trade-offs.

- [ ] **Step 4: Run the test to verify it passes** — `cmake --build build-cat --target test_tool_output && ./build-cat/tests/test_tool_output` → Expected: PASS (all blocks, including the pre-existing 7–14).

- [ ] **Step 5: Stage nothing; report the diff.**

---

### Task 5: The background-job notice gate (I3)

**Files:**
- Modify: `src/core/tool_output.h` (a small public helper), `src/tools/job_registry.cpp` (the notice assembly), `src/agent.cpp` (the delivery, if the body is assembled there)
- Test: `tests/test_job_notice.cpp`

**Interfaces:**
- Consumes: Task 4's `looksBinary` / `binaryMarker`.
- Produces: `inline std::string textOnlyOrBinaryMarker(const std::string& s)` — `s` when it is text, `binaryMarker(s.size())` when it is binary.

- [ ] **Step 1: Write the failing test** — extend `tests/test_job_notice.cpp`: a job whose stdout contains 7 C0 control bytes (and whose stderr is ordinary text) → the settle notice the registry produces must contain the marker `[binary output omitted: N bytes]` and **not** the raw control bytes, and must still carry the exit status and the stderr text (Review Focus #5).

- [ ] **Step 2: Run the test to verify it fails** — `cmake --build build-cat --target test_job_notice && ./build-cat/tests/test_job_notice` → Expected: FAIL (the raw bytes reach the notice).

- [ ] **Step 3: Implement the gate** — `src/core/tool_output.h`: add `textOnlyOrBinaryMarker`. `src/tools/job_registry.cpp`: run the assembled stdout tail and stderr tail through it **before** they enter the notice body (the tails are built at `job_registry.cpp:421-465`); if the notice body is assembled in `src/agent.cpp` instead, gate it there. The exit status and the notice's framing stay untouched.

- [ ] **Step 4: Run the test to verify it passes** — `cmake --build build-cat --target test_job_notice && ./build-cat/tests/test_job_notice` → Expected: PASS.

- [ ] **Step 5: Check the plugin boundary** — `src/tools/job_registry.cpp` is **host-side** (not a plugin), so including `core/tool_output.h` is allowed; confirm no **plugin** source changed → the tracked `tools/lib/libtool_*.so` need no rebuild (verify with a byte comparison against the fresh build anyway).

- [ ] **Step 6: Stage nothing; report the diff.**

---

### Task 6: The remaining pins (I4) + the full gate

**Files:**
- Modify: `tests/test_tool_output.cpp`, `tests/test_memory_capture.cpp` (pins only)

**Interfaces:**
- Consumes: Tasks 4–5.
- Produces: no new interfaces.

- [ ] **Step 1: Add the distiller pin** — `tests/test_memory_capture.cpp`: a `tool/result` event whose envelope carries a binary payload in an **un-inspected** field → the distilled record carries the marker, not the raw bytes (the distiller path shares the guard).

- [ ] **Step 2: Add the live-vs-replay identity pin** — `tests/test_tool_output.cpp`: the **same raw log string** fed through the live-path call site and the replay-path call site yields **byte-identical** output (both call `truncateToolResult`; the pin asserts the two call sites stay in sync — if one of them changes, the pin fails).

- [ ] **Step 3: Run the three guard test binaries** — `cmake --build build-cat --target test_tool_output test_memory_capture test_job_notice && ./build-cat/tests/test_tool_output && ./build-cat/tests/test_memory_capture && ./build-cat/tests/test_job_notice` → Expected: PASS.

- [ ] **Step 4: Run the FULL gate** —
  `cmake --build build-cat --clean-first --target tests && cmake --build build-cat && ctest --test-dir build-cat --output-on-failure`
  → Expected: all tests pass (the tree sits at **76/76** today; the three new test binaries make it **79**). Report the exact count and the wall time.

- [ ] **Step 5: Verify the tracked plugin binaries** — compare `tools/lib/libtool_*.so` with the fresh build's copies (19 files) → Expected: identical (no plugin source changed). If any differ, rebuild and report it (still **no commit**).

- [ ] **Step 6: Update the durable notes** — `plans/reference-notes/`: refresh `binary-tool-output-guard.md` with the decoded-tree walk + the job-notice gate, and add a note for the tool-loop cap's graceful final step (the opencode port). The tracker `.superpowers/sdd/2026-12-11-catalog-refresh-and-token-accounting-plan/progress.md` gets the new tasks' status.

- [ ] **Step 7: Stage nothing; report the diff + the gate output.**
