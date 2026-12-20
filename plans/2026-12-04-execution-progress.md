# Execution tracker — RapidJSON everywhere → one transport shape

Started 2026-12-04. Operator approved both plans; execution inline.
**No commits without explicit operator instruction.**

## Plan 1 — RapidJSON everywhere

- [x] Task 1: vendor upstream Tencent/rapidjson @ 297637b (2026-11-03) + `rapidjson` INTERFACE target
      (`RAPIDJSON_HAS_STDSTRING=1`), configure + build clean.
- [x] Task 2: atomic swap
  - [x] 2.0 `src/core/json_util.h` (parse + serialize, the only JSON utility)
  - [x] 2.1 leaf core headers
  - [x] 2.2 SSE path
  - [x] 2.3 request builder
  - [x] 2.4 engine (`llama_client`)
  - [x] 2.5 tool ABI + ToolManager + 19 plugins
  - [x] 2.6 outer layers (`agent`, `config`, `main`, `mcp_*`, `tui/transcript_layout`)
  - [x] 2.7 tests (+ the two pins: `parseJsonObject("21 of 22 passed")` false;
        `"temperature":0.95` shortest-round-trip)
  - [x] 2.8 remove jsoncpp from CMake; grep proof (zero hits, comments included)
  - [x] 2.9 AGENTS.md
  - [x] 2.10 clean gate (clean-first tests + app + ctest: **69/69 pass**)
  - [x] 2.11 rebuild 19 tracked .so (19 modified)
  - [x] 2.12 `ldd`/`nm` proof (app + every plugin: no jsoncpp; 0 `Json::` symbols;
        ninja command lines show the vendored include + `RAPIDJSON_HAS_STDSTRING=1`)
- [x] Task 3: verification (live battery, flood re-measure, SSE A/B, notes)
  - [x] 3.1 clean gate: **69/69 pass**
  - [x] 3.2 live battery: `nativetool` (tool row + bounded result + final prose)
        and manual `tool` (two tool rows + results + final prose) — unchanged
  - [x] 3.3 flood re-measure: worker **5.26 s** (< 8.22 s gate),
        `req_serialize` **0.922 s** (< 1.31 s), `sse_feed` **0.295 s** (< 0.70 s)
  - [x] 3.4 SSE A/B: production is RapidJSON now; outputs byte-identical at
        4 KB / 1 KB / 16 KB chunks (102 events, 204 849 B)
  - [x] 3.5 `plans/reference-notes/json-migration-rapidjson.md` §8/§9

## Plan 2 — one transport shape (10 tasks)

- [x] Task 1: `src/core/assistant_reply.h` + `tests/test_assistant_reply.cpp`
      (13 cases, PASS) — both carriers → one typed reply, native writer, §6.2 schema.
- [x] Task 2: `ToolCallMode{native,schema}` + `sendTools` (provider + rotation-wide),
      loader inheritance + legacy `send_native_tools` mapping, schema/example updated,
      `tests/test_provider_knobs.cpp` (7 cases, PASS).
- [x] Task 3: request side — `shipTools = sendTools && non-empty` in BOTH modes;
      `response_format` only in schema mode; `response_schema.h` structural check =
      the native message; `schemas/default.json` = the §6.2 schema;
      `test_build_request_body` (ALL PASS) + `test_response_schema` (PASS).
- [x] Task 4: the typed reply core — `src/core/reply_parse.h` (`classifyReply`),
      `src/core/history_message.h` (the ONE history writer: the assistant turn +
      the addressed `role:"tool"` result), `ProjectedMessage::toolCalls` typed
      (move-only), `src/core/assistant_reply.h` (atomic parse).
      `tests/test_reply_parse.cpp` + `tests/test_assistant_reply.cpp` PASS.
- [x] Task 5: the engine speaks the typed reply — `llama_client.{h,cpp}`
      (`reply`/`finalReply`/`finalOk`/`TurnResult`/`takeTurnResult()`),
      `src/core/tool_call_parse.h`'s repair re-targeted at the NESTED
      `function.arguments` form, `envelope_text.h` trimmed to `opensWithBrace`
      (native-only), `src/core/llama_envelope.h` DELETED (+ its test).
      `tests/test_tool_call_parse.cpp` (26 cases) + `tests/test_envelope_text.cpp`
      (2 suites) PASS.
- [x] Task 6: the ONE history shape — the live writers and the replay path's
      projection produce byte-identical messages
      (`tests/test_request_shape.cpp`: the history-writer shape + the
      projection-parity pin) and `tests/test_session_projection.cpp` PASS.
- [x] Task 7: the subagent's typed child result — `ChildOutcome`/`childOutcome()`
      in `src/tools/subagent.h`, both call sites rewired,
      `tests/test_subagent.cpp` (`test_typed_child_result`) PASS.
- [x] Task 8: the salvage + nudge paths speak the native shape.
- [x] Task 9: the prompt contract — `prompts/system.md`'s "Output Format" is
      the native assistant-message contract (`content` + `tool_calls[]`, the
      nested entry, `function.arguments` as a JSON string);
      `prompts/native-output-format.md` states the same entry's fields.
- [x] Task 10: LIVE verification (both carriers) — the fake server is
      carrier-aware (`_carrier()`: `response_format` present ⇒ the model writes
      the message as text; absent ⇒ the server structures the tool_calls).
      - [x] 10.1 clean gate: **71/71 pass**
      - [x] 10.2 the fake server speaks the ONE shape (`tool` mode + the
            carrier-aware emitter)
      - [x] 10.3 native carrier (live, isolated db): the tool rows + their
            results + the final prose; 2 requests
      - [x] 10.4 schema carrier (live, isolated db): the SAME four outcomes,
            AND the request carries the 19-tool catalog (the Task 3 red test)
      - [x] 10.5 the wire proof: both carriers' second request carry an
            assistant turn with the native `tool_calls` + two addressed
            `role:"tool"` results, and the two histories have the IDENTICAL
            shape (`/tmp/opencode/perf/compare_history.py`: HISTORY PROOF PASS);
            the session logs are identical too (the assistant turn's
            `tool_calls` + the results' `toolCallId`s)
      - [x] 10.6 commit gate — **NO COMMIT** (the operator's instruction)

## Notes / deviations

- Vendored **upstream master @ 297637b** (2026-11-03), not the distro's 2016
  v1.1.0: master carries the `Writer::WriteString` integer-overflow fix.
  Headers are unpatched; `RAPIDJSON_HAS_STDSTRING=1` is a target definition.
- Tests-only include fix: targets that included only `${CMAKE_SOURCE_DIR}/src/core`
  now also get `${CMAKE_SOURCE_DIR}/src` (the converted headers include
  `"core/json_util.h"`).
- Real bug caught by `mcp_client`: the M11 pattern-strip in
  `tool_validator.cpp::validateWithSchema` erased the whole PROPERTY instead of
  only its `pattern` keyword, so `additionalProperties:false` rejected every
  real argument. Fixed (`RemoveMember("pattern")` on the property).
- Test-conversion hazard fixed everywhere: `asString() == "literal"` became
  `GetString() == "literal"` (a POINTER compare) in 4 places; now
  `nexus::getString(...)`/`jstr(...)`. `args.Empty()` → `ObjectEmpty()`
  (RapidJSON's `Empty()` is arrays-only and asserts).
- `tests/test_mcp_client.cpp` serve fixture: `NEXUS_TEST_AGENT_BIN` =
  `${CMAKE_BINARY_DIR}/nexus-agent` (the binary built alongside the tests)
  instead of the hardcoded `build/nexus-agent` — the stale pre-swap binary
  dlopen'd the new-ABI plugins and mis-read every argument.
- **The carrier is a WRITER choice, not a shape choice** (the live proof):
  `tool_call_mode` picks who writes the assistant message — the server
  (native: `delta.tool_calls` deltas) or the model (schema: the message as
  text inside `response_format`). Everything after the parse is identical:
  same typed `ToolCall`s, same native history, same UI, same log.
- **The fake server's carrier probe must DECODE the raw body**: the stashed
  request body is BYTES (the socket read) — comparing it against a str
  raised `TypeError` inside `_carrier()` and killed the response BEFORE a
  single SSE byte reached the client (the whole test suite's tool rounds
  "hung"). Same class of bug as the `GetString() == "literal"` pointer
  compare: a wire-level type assumption.
- **One HTTP response per request**: a mode that emitted its own
  `send_response(200)`/headers AND called the shared emitter produced TWO
  status lines in one stream (the second read as body garbage). The shared
  emitter owns the headers; a mode that must stream reasoning first passes
  it in (`reasoning=` / `reasoning_chunks=` + `on_reasoning_sent=`).
- **The stale-binary trap**: the OLD `build/nexus-agent` (2026-12-03) parsed
  tool calls with the FLAT parser (`{"id","name","arguments"}`), so the NEW
  prompt's nested shape (`{"id","type","function":{...}}`) was rejected as
  "malformed tool call rejected: missing/empty/non-string 'name'" — the
  operator's live screenshot. The NEW binary parses both carriers. Lesson:
  the canonical `build/` binary must be rebuilt with the sources, or the
  operator runs a protocol-mismatched build.
- The projection's tool-call blocks are the NESTED wire entry: a flat
  `toolCall` block no longer pairs with its result (the pairing guard) —
  `tests/test_session_export.cpp` had the stale flat fixture and the result
  rode as a `user` row (the export lost its "## Tool" section). The LIVE
  writer already emits the nested shape ✓.

## 2026-12-07/08 — the `history` elimination, the segfault's defect class,
## and the `subagent_status` tool

### The `history` tool — ELIMINATED (operator ruling 2026-12-07)

The tool was **never used** by the model and it was **the crash trigger**.
Removed: the plugin source (`src/tools/plugins/tool_history.cpp`), the
tracked binary (`tools/lib/libtool_history.so`), the manifest entry, the
CMake target, and the MCP serve surface entry (15 → **14** tools). The
serve-mode "newest session" override in `main.cpp` went with it — it
existed only so an external client's bare `history{action:"recent"}`
would read the live transcript, and **no tool declares a `session` schema
property any more** (the ToolManager's session auto-inject has nothing to
fill). The transcript is read through the resume/replay path instead.

### The crash investigation — outcome

The original segfault's root cause was **not isolated**: five harnesses
could not reproduce it, and no backtrace survived. Two findings did
survive and are recorded: the silent-`appendEvent` anomaly (an event
append that produced no row) and the disk-full candidate. Neither was
confirmed.

### The plugin-ABI use-after-free — CONFIRMED (2026-12-08)

A **different, deterministic** defect of the same shape WAS confirmed, with
a poisoning-deleter repro (TSan cannot map memory in this environment):
`plans/reference-notes/plugin-abi-shared-ptr-race.md`.

- `ToolManager::pushStateToPlugins()` writes each plugin's `std::shared_ptr`
  global from the **UI thread** (`Agent::setSession` → `/session`, the
  session picker) and takes **NO `mutex_`** — while `executeTool()` HOLDS
  `mutex_` across the whole plugin execution, on the **worker thread**.
- For a **non-const lvalue** `shared_ptr`, `operator->` makes **no**
  temporary copy → **no refcount protection** → the object is freed under
  the reader → a use-after-free.
- Repro: 4 of 5 runs detected it (2148 / 5739 / 262 / 780 poisoned reads).
- **Fix:** `toolPublish` / `toolAcquire` in `src/tools/tool_abi.h` (the
  atomic free functions — C++11-safe; `std::atomic<shared_ptr>` is C++20).
  The atomic LOAD returns a COPY that holds a reference, so the pointee
  cannot die mid-call. Applied to `tool_remember`, `tool_subagent`, and
  the new `tool_subagent_status` (born fixed). Unit test:
  `tests/test_tool_abi_atomic.cpp`.
- **Rejected alternative:** locking `pushStateToPlugins` with `mutex_` —
  `executeTool` holds it for the WHOLE plugin execution (minutes for
  `shell`), so the UI thread's session switch would freeze the UI.

### The `subagent_status` tool — NEW (2026-12-08)

The main agent's supported way to ask "is my background child still
running, and what has it produced so far?". Design:
`plans/2026-12-08-subagent-status-design.md`; plan:
`plans/2026-12-08-subagent-status-plan.md`.

- A **dedicated** tool (not an `action` on `subagent` — the engine groups
  ≥2 same-round `subagent` calls into ONE parallel wave, which would
  mis-dispatch two status calls as child spawns).
- It reads `SubagentRunner::statusSnapshot()` — the runner's IN-MEMORY
  registry, on the **worker thread** (same thread as the tool call → no
  lock, no DB read, no UI-thread dependency). The answer is **O(children)**,
  never O(history).
- The registry is registered at `prepChildSession` — the ONE place a child
  session id is minted — so it covers the sequential, parallel-wave AND
  background paths (a scan of the engine's background registry alone would
  MISS the foreground children).
- Bounded by construction: the progress tail keeps the LAST 4 KiB per
  child, the settled ring keeps the newest 16 terminal rows.
- State vocabulary: `queued` / `running` / `settled` / `failed` /
  `cancelled` — honest to THIS codebase ("settled" means the child's
  engine finished, not that the answer was good).
- NOT on the MCP serve surface (that host never seeds a runner); the
  curated surface stays at **14** tools.

### Two implementation rulings worth keeping

- The status tap rides the child's stream **independently of the lane**.
  The first attempt chained it into the lane sink — which made the lane
  sink NON-EMPTY and **killed the parent's forwarder fallback**
  (`wireChildToolEvents` branches on `if (!childSink)`), breaking five
  existing assertions (the cancel-mid-wave probe, the utf8 tag, the
  attribution prefix). The tap is now its own `beginChild` parameter.
- The ToolManager hands its runner to the plugins **at load time** — so
  the runner must be set BEFORE `loadFromFile` (the Agent's own order:
  `agent.cpp:238` sets it, `:257` loads the manifest).

### Live-reply extractor — wired (2026-12-08)

The dead local `liveReplyText()` in `main.cpp` (the old manual-envelope
shape) was deleted; both call sites now use `nexus::tui::liveReplyText`
(`src/tui/live_reply_text.h`) — which handles BOTH carriers (the native
carrier's deltas ARE the prose; the schema carrier's deltas are the
assistant-message JSON, and only its `content` member's VALUE is the
reply). A stream that opens with `{` yields `""` — a leaked tool call
never paints as the user's answer.

### The steer-at-turn-close stall — CONFIRMED + FIXED (2026-12-10)

Found by the `subagent_status` live rig (the first rig run showed the app
busy with one queued prompt and no further request). **Pre-existing** —
the same shape is in `HEAD` (the jsoncpp tree) — and NOT caused by this
feature set.

**The defect.** A steer (the operator's Ctrl+S, or a background child's
settle notice) that arrives while the FINAL request is in flight is
drained at the turn close: the request's phase goes back to
`BuildingBody` and the dispatch loop must re-kick it. But a
`BuildingBody` request has **NO curl handle in the multi** — so nothing
woke the single blocking wait (its budget is the **1-hour** safety net).
The turn never closed: the UI stayed busy and the operator's next prompt
sat in the queue forever.

**The fix.** The wait's budget is forced to **0** whenever a request is
parked at `BuildingBody` (a pending re-kick) — the next `pumpCore` kicks
it in block 3 and the request goes straight back on the wire. One hunk in
`src/core/llama_client.cpp`; it covers every current and future re-arm
site (the steer drain, the operator-cancel drain, the context-overflow
salvage, the abort path).

**The proof.** `tests/test_steer_rearm.cpp` (ctest `steer_rearm`) drives
the real async dispatch loop against a local fake server that delays its
first reply: the steer lands while that reply is in flight, so the drain
happens at the CLOSE. Without the fix: 1 request, the busy edge never
closes, no reply (3 failures). With the fix: the second request goes out,
the turn ends, the reply lands. The live rig agrees — without the fix 5
requests and a stuck `queued (1)`; with the fix 7 requests and the queue
drained.

Analysis: `plans/reference-notes/steer-at-turn-close-rearm-stall.md`.

### The fresh-context review — the response pass (2026-12-11)

A fresh-context reviewer (no prior knowledge of the session) read the
whole change set and returned **do-not-ship**: 3 MAJOR, 8 MINOR, 1 NIT.
Every finding is now closed, each with a proof.

**The MAJORs.** (1) The honest miss now names the requested child even
against an EMPTY registry (before: "(no subagents)" — which could not
tell the model whether the id or the registry was wrong). (2) The answer
is bounded by construction: the summary shows the newest 32 rows plus an
honest "N older child(ren)", the stored description is capped at 200
bytes and the rendered one at 120, and the plugin validates its own
`child_session` argument (a non-string, an empty id or an oversized id
are errors — the manifest's schema validation is OPTIONAL, so the plugin
enforces its own contract). (3) The stall regression test is now
DETERMINISTIC: the fake server parks its first reply on a
condition-variable barrier instead of sleeping 600 ms, so the steer is
queued while the request is provably in flight.

**The MINORs/NIT.** The tests that exercise the new plugin now depend on
building it (a targeted build had been running them against a STALE
tracked `.so` — the failure mode the reviewer predicted, which then
happened here first-hand); the plugin-ABI test gained real teeth (a
poisoning deleter for the lifetime property, a per-object liveness flag
under contention for the atomic property — the mutated non-atomic helpers
SEGFAULT — and a source-level guard against the `g_ctx->` trap itself);
the status state machine is exception-safe (a RAII `StatusGuard` marks a
row `failed` as the stack unwinds, so a child whose drive throws can
never be left "running" forever); the fake server's descriptor race and
the test's incomplete SQLite cleanup are fixed; the successful-child
fixture now asserts `settled` (not "settled or failed") and the detail
form asserts the ACTUAL streamed text; the documented counts are correct
(73 test binaries / 74 CTest entries / 19 plugin TUs) and the testing
contract now describes the loopback fake-server tests honestly; and the
elapsed time uses the monotonic clock.

Full detail (with the RED→GREEN and mutation evidence) is in the
ledger: `.superpowers/sdd/2026-12-08-subagent-status-plan/progress.md`.

## 2026-12-11 — the audit's D1/D2, the `PluginOwner` hardening, and the
## control-byte repair (the RapidJSON strictness regression)

Three defects closed in one iteration, each with a **mutation-verified**
pin.

### D2 — the plugin-ABI race, hardened by TYPE (not convention)

The 2026-12-11 audit found the defect class was **still live** in five
plugins the 2026-12-08 fix had missed: `tool_job_list`, `tool_job_kill`,
`tool_job_output`, `tool_shell` (the injected `JobRegistry`) and
`tool_skill` (the `SkillManager`) — all consuming through the GLOBAL
(`g_jobs->listJobs(g_jobs->ownerSession(), views)` — a DOUBLE global read
through a raw pointer ✓). The host publishes `jobs_` on the UI thread
WITHOUT holding `mutex_` (`ToolManager::pushStateToPlugins`) while the
worker may be inside `tool_execute` — the exact use-after-free class in
`plans/reference-notes/plugin-abi-shared-ptr-race.md`.

**THE FIX IS A TYPE, NOT A CONVENTION.** The free-function pair
(`toolPublish`/`toolAcquire`) made the correct form *possible* but left the
trap *writable* — a plain `std::shared_ptr` global accepts `g_jobs->...`
and only review catches it. The injected collaborator now lives in a
`nexus::PluginOwner<T>` (`src/tools/tool_abi.h`) with **NO `operator->`** —
so the trap **does not compile**. The ABI setter signature is unchanged
(`void(*)(std::shared_ptr<T>)` ✓ — the host's `dlsym` contract ✓); the
wrapper publishes atomically.

**THE TEETH** (mutation-verified): reintroducing `operator->` on
`PluginOwner` **BREAKS THE BUILD** — three `static_assert`s fire with a
named message. The old source-level grep guard is GONE (the operator's
rule: no string matching in the tests ✓ — and a grep a COMMENT can defeat
✓ is not a guard ✓).

**THE FIXTURE**: `tests/test_tool_abi_atomic.cpp` keeps the lifetime and
atomicity properties (the poisoning deleter ✓ — the liveness flag ✓ — NOT
a byte-poison ✓: the `ContextManager` owns a SQLite handle ✓ and memseting
its bytes corrupts the heap's metadata ✓ — a crash in the FREE ✓, the
wrong signal ✓) and adds the real-plugin race ✓ (the REAL
`libtool_remember.so` ✓ dlopened ✓, a publisher thread swapping the
injected owner ✓ while the worker calls the tool ✓ — the same
interleaving `pushStateToPlugins` creates ✓).

### D1 — the log writer's empty arguments (FIXED + pinned)

`llama_client.cpp`'s `assistant/message` event and its `tool/call` event
wrote `arguments` as the **EMPTY STRING** when the args object was empty
(or not an object) — while `history_message.h` writes `"{}"`. The replay
parses the LOG's event, so a no-argument tool call replayed as
`arguments:""` — which NVIDIA's request validator rejects with HTTP 400
(the exact bug `history_message.h` documents). Both log sites now ship
`"{}"` ✓ — the same shape as the history writer ✓.

`tests/test_audit_probe.cpp` was a **probe, not a pin** — it asserted the
defects STILL EXISTED ✓, so it FAILED on the fixed code ✓ and had been
reporting "Not Run" for a month ✓. It is now three PINS ✓ (D1 ✓, D1b —
the two writers AGREE ✓, D3 — the schema carrier's tool-round content
rides the reply channel ✓, not the raw envelope ✓) — each mutation-verified
✓ (the reintroduced D1 bug → 3 failures ✓).

### D1b — the audit probe's wiring (the "Not Run" gate)

`test_audit_probe` had `add_test` but was **missing from the aggregate
`tests` target's DEPENDS list** — the same failure mode the file's own
comment warns about for other targets ✓. A clean build left it unbuilt and
ctest reported it as "Not Run" ✓ (the 2026-12-11 gate: **74/75** ✓). Fixed
✓ — and the same trap is now watched for the NEW `test_json_repair` ✓.

### The control-byte repair — the RapidJSON strictness regression

The last open backlog item ("raw newlines inside tool-call arguments
strings cause trigger=invalid nudges and turn aborts") is a **migration
regression** ✓: jsoncpp's lenient reader accepted raw control bytes
inside string values ✓; RapidJSON rejects them ✓.

**THE MECHANISM.** A tool-call argument value may legitimately contain a
newline ✓ (a multi-line file body ✓). The model emits it ESCAPED ✓
inside `function.arguments` ✓ — but `function.arguments` is ITSELF a JSON
string ✓, so the outer layer DECODES the `\n` ✓ into a RAW newline ✓, and
the inner re-parse ✓ sees a raw control byte inside a string value ✓ —
which strict JSON forbids ✓ (`Invalid encoding in string.` ✓). The tool
call is DROPPED ✓ → the engine nudges ✓ → the model re-emits the same
shape ✓ → the nudge budget exhausts ✓ → the turn ABORTS ✓. The model was
CORRECT ✓; the transport rejected it ✓.

**THE FIX**: `escapeControlBytesInStrings()` (`src/core/json_repair.h` ✓) —
re-escapes the raw control bytes inside string values before the inner
parse ✓ — applied at BOTH argument-parse sites ✓
(`assistant_reply.h`'s native gate ✓ and `tool_call_parse.h`'s flat gate
✓). The tool then receives the model's ORIGINAL text ✓ (a real newline ✓,
not a literal backslash-n ✓).

**SCOPED ON PURPOSE**: loosening the READER would accept corrupt
emissions everywhere ✓ — including the corrupted-entry echo the
`nameOrIdIsCorrupted` gate exists to catch ✓ (the live 2026-10-16
64-round self-mirroring loop ✓). The repair touches only the arguments
string ✓, and only the bytes illegal inside a string VALUE ✓ — so a
GENUINELY malformed payload ✓ (a missing value ✓, a stray brace ✓, a
truncated string ✓, a non-object ✓) is STILL REJECTED ✓ with an honest
error ✓.

**THE PIN**: `tests/test_json_repair.cpp` (12 checks ✓) — the pure seam ✓
(the escape forms ✓, the in-string scope ✓, the untouched cases ✓), BOTH
carriers end-to-end ✓ (the schema carrier's whole-message text ✓ and the
native carrier's message object ✓), the NEGATIVES ✓ (malformed ✓,
truncated ✓, non-object ✓ — all still rejected ✓), the clean control ✓,
and the FULL ROUND TRIP ✓ (parse → typed → `writeAssistantMessage` →
re-parse ✓ — the value survives ✓). Mutation-verified ✓: removing the
repair → **6 clean failures** ✓ (both carriers ✓, newline and tab ✓).

### The gate

`cmake --build build-fix --clean-first --target tests` → **285/285** ✓;
`ctest --test-dir build-fix` → **76/76** ✓ (75 before + the new
`json_repair` ✓ — and `audit_probe` now RUNS ✓ instead of "Not Run" ✓).

**NO COMMIT** — the operator's standing instruction ✓.

