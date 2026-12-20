# One Transport Shape — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the manual (schema) and native tool-call carriers produce, consume, and persist the *same* OpenAI-native assistant-message shape, so there is one shape, one executor, and one history — written entirely in RapidJSON.

**Architecture:** A new header-only core (`src/core/assistant_reply.h`) owns the shape: a typed `AssistantReply {content, toolCalls}` plus the two parse directions (native carrier → typed; schema carrier → typed) and the one writer (typed → native assistant-message JSON). `llama_client.cpp` stops treating the reply as a JSON *string*: `stepParsingReply` builds an `AssistantReply`, `stepToolCallPending` consumes `std::vector<ToolCall>` directly (the serialize→re-parse round-trip dies), and the history echo + tool-result messages use the native shape. The request side always ships the `tools` catalog; the schema carrier differs only by carrying the same shape inside `response_format`.

**Tech Stack:** C++17, **RapidJSON 1.1.0 (vendored, the only JSON library)**, valijson (optional, `rapidjson_adapter.hpp`), plain-assert unit tests, CMake/Ninja.

**Spec:** `plans/2026-12-04-one-json-one-shape-design.md` (read §6 for the shape, §7 for the verification map)

**Prerequisite:** `plans/2026-12-04-rapidjson-everywhere-plan.md` is **complete and merged first**. After it, the tree has no jsoncpp: no `Json::Value`, no `jsoncpp_lib`, no `JsonCppAdapter`. This plan therefore introduces **no jsoncpp type anywhere** — every new interface is RapidJSON.

## Global Constraints

- The wire shape is fixed by the spec §6.1:
  `{"role":"assistant","content":"<prose>","tool_calls":[{"id","type":"function","function":{"name","arguments"}}]}`
  where `arguments` is a **JSON-encoded string**.
- The history shape is fixed by the spec §6.3: the assistant turn carries
  `tool_calls`; each result is a separate `{"role":"tool","tool_call_id":"<id>","content":"<result>"}` message.
- **Both carriers are first-class.** The schema carrier is not a fallback:
  it ships the same `tools` catalog, produces the same native assistant
  message, and appends the same `role:"tool"` results. The only wire
  difference is `response_format`.
- **RapidJSON only.** No new file, signature, or test may mention
  `Json::Value`, `<json/json.h>`, `jsoncpp`, or `JsonCppAdapter`. The
  prerequisite removed them; this plan must not reintroduce one.
- The schema-mode `response_format` schema is exactly the spec §6.2 schema —
  copy it verbatim; it replaces `schemas/default.json`'s envelope schema.
- No production DB rows are read-modified-written. The transport change
  touches no persistence format (spec N3).
- Tests are pure-logic, no network, no TUI; every new test is registered in
  `tests/CMakeLists.txt` and uses the repo's `CHECK`/`CHECK_EQ` macros
  (see `tests/test_tool_call_parse.cpp` for the idiom).
- Clean gate before every commit:
  `cmake --build build-fix --clean-first --target tests && cmake --build build-fix && ctest --test-dir build-fix`
  (use `build-fix/`; the canonical `build/` may be held by a running agent).
- **Commits require the operator's explicit instruction.** Each task ends
  with a "Commit gate" step that states the staged file set — do not commit
  without the operator saying go.
- Never modify `nexus-agent.db` or any production DB.

## Review Focus

Five input classes the spec implies; each is pinned by a test in the task
that owns the code.

1. **A provider that returns a tool call with `arguments` as an inline
   object** (not a JSON string) — must be accepted, not rejected, and must
   execute identically. (Spec C7/§6.1; the entry parser tolerates both
   carriers on the flat entry. The wire entry itself is the nested native
   entry; the flat form is internal only.)
2. **A schema-mode reply with a tool call and prose in the same turn**
   (`content` non-empty *and* `tool_calls` non-empty) — both must survive:
   the prose is shown, the call executes, and neither is dropped.
3. **A schema-mode reply whose `tool_calls` is empty and whose `content` is
   empty** — a degenerate turn must produce the honest empty/error reply,
   never a crash and never a silent "success" with no output.
4. **A provider that emits a truncated JSON reply** (the model hit the
   token cap mid-JSON) — the salvage path must repair what it can and
   nudge the model, not dispatch a half-parsed call.
5. **A tool result that must reach the model addressed to its call** — the
   `role:"tool"` message must carry the `tool_call_id` the assistant used,
   or the provider cannot associate result ↔ call (the current code sends
   the result as an unaddressed `role:"user"` message).

---

### Task 1: The typed reply core (`assistant_reply.h`)

**Files:**
- Create: `src/core/assistant_reply.h`
- Test: `tests/test_assistant_reply.cpp`
- Modify: `tests/CMakeLists.txt` (register the new test)

**Interfaces:**
- Consumes: `rapidjson` (the prerequisite's INTERFACE target) and the
  existing flat-entry validator `nexus::parseToolCallEntry`
  (`src/core/tool_call_parse.h`, already RapidJSON after the prerequisite).
- Produces:
  ```cpp
  namespace nexus {
  struct ToolCall {
    std::string id;
    std::string name;
    rapidjson::Document args;   // root is a JSON object on success
  };
  struct AssistantReply {
    std::string content;        // the prose reply to the user
    std::vector<ToolCall> toolCalls;
  };
  // Parse ONE nested wire entry {id,type,function:{name,arguments}} into
  // the flat ToolCall. Used by parseNativeMessage and by the log projection.
  bool parseNativeToolCallEntry(const rapidjson::Value& entry, ToolCall& out,
                                std::string& err);
  // Parse the NATIVE carrier: a chat-completion body's message object.
  bool parseNativeMessage(const rapidjson::Value& message, AssistantReply& out,
                          std::string& err);
  // Parse the SCHEMA carrier: the JSON text the model wrote.
  bool parseSchemaMessage(const std::string& text, AssistantReply& out,
                          std::string& err);
  // Serialize the typed reply to the native assistant-message JSON.
  std::string writeAssistantMessage(const AssistantReply& reply);
  // The native assistant-message JSON Schema (spec §6.2), verbatim.
  const rapidjson::Value& assistantMessageSchema();
  }
  ```
  **`rapidjson::Document` is move-only** (its copy constructor is
  private). `ToolCall` and `AssistantReply` are therefore move-only:
  every assignment moves (`req.finalReply = std::move(req.reply)`), and
  no code copies a reply. `std::vector<ToolCall>` works because its
  elements are movable.

- [ ] **Step 1: Write the failing test**

  `tests/test_assistant_reply.cpp` — plain `main()`, `CHECK`/`CHECK_EQ`
  macros, RapidJSON documents (`rapidjson::Document d; d.Parse(text);`),
  covering:
  - `parseNativeMessage` on `{"role":"assistant","content":"hi","tool_calls":[{"id":"call_1","type":"function","function":{"name":"shell","arguments":"{\"cmd\":\"ls\"}"}}]}`
    → `out.content == "hi"`, `out.toolCalls.size() == 1`,
    `out.toolCalls[0].id == "call_1"`, `.name == "shell"`,
    `.args["cmd"].GetString() == std::string("ls")`.
  - `parseNativeMessage` with `arguments` as an **inline object**
    `{"cmd":"ls"}` → accepted, same result (review focus #1).
  - `parseNativeMessage` on a message with **no** `tool_calls` member →
    `out.toolCalls.empty()`, `out.content` preserved, returns true.
  - `parseNativeMessage` on a non-object → false, `err` non-empty.
  - `parseSchemaMessage` on the same object as **text** → identical result
    to the native parse (the two carriers converge).
  - `parseSchemaMessage` on `""`, `"21 of 22 passed"`, `"[]"`,
    `"{\"content\""` → false (the typed-parse gate: a scalar/array root is
    a failure; a truncated object is a failure).
  - `parseSchemaMessage` on the **old envelope shape**
    `{"messages":[{"message":"hi"}],"tool_calls":[]}` → false (the manual
    carrier speaks the native message, not a private dialect).
  - `parseNativeMessage` on a **flat** `tool_calls` entry
    `{"id":"call_1","name":"shell","arguments":"{}"}` → false (the wire
    entry is nested; the flat form exists only inside `ToolCall`).
  - `parseSchemaMessage` with `content` **and** `tool_calls` both non-empty
    → both survive (review focus #2).
  - `parseSchemaMessage` with `content:""` and `tool_calls:[]` → returns
    true with an empty reply (the caller decides; the parser does not
    invent an error) (review focus #3).
  - `writeAssistantMessage({content:"hi", toolCalls:{…}})` → parses back to
    an object with `role=="assistant"`, `content=="hi"`, and a
    `tool_calls[0].function.name == "shell"`; the `arguments` member is a
    **string** (assert `IsString()`), not an object.
  - `writeAssistantMessage` of a reply with no tool calls → `tool_calls` is
    an **empty array**, and the JSON has no newline (compact).
  - `assistantMessageSchema()` has `required` at the root, on each
    `tool_calls` item, and inside `function` (the strict-mode pin).

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-fix --target test_assistant_reply && ./build-fix/tests/test_assistant_reply`
  Expected: FAIL — the build errors on the missing `core/assistant_reply.h`.

- [ ] **Step 3: Implement `src/core/assistant_reply.h`**

  Header-only, `namespace nexus`, Doxygen `///` comments on every public
  member and method. Include `<rapidjson/document.h>`, `<rapidjson/writer.h>`,
  `<rapidjson/stringbuffer.h>`, `<vector>`, `<string>`.

  - `parseNativeToolCallEntry`: require an object; require a non-empty
    string `function.name` and take `id` when it is a string; decode
    `function.arguments` — a JSON-encoded string is parsed with
    `rapidjson::Document::Parse` into an object; an inline object is
    copied with `CopyFrom`; anything else is an error. Reject an entry
    whose name or id contains JSON-structural or control characters by
    **calling** the existing `nexus::nameOrIdIsCorrupted`
    (`src/core/tool_call_parse.h`) — do not re-implement it. A flat entry
    (no `function` object) is an error.
  - `parseNativeMessage`: require an object; copy `content` if it is a
    string (null/absent → empty string); for each entry of a `tool_calls`
    array, call `parseNativeToolCallEntry` and report the offending index
    in the error.
  - `parseSchemaMessage`: parse the text with a RapidJSON `Document`
    (require `IsObject()` — the typed gate), then require a `content`
    string member and a `tool_calls` array member, then parse each entry
    with `parseNativeToolCallEntry`. A missing `content` or `tool_calls`
    member → false with a reason.
  - `writeAssistantMessage`: build a `rapidjson::Document` with `role`,
    `content`, `tool_calls` (each `{id,type:"function",function:{name,arguments}}`
    where `arguments` is a compact `Writer` rendering of the args object,
    or `""` when the args are empty) and serialize with
    `rapidjson::StringBuffer` + `rapidjson::Writer`.
  - `assistantMessageSchema`: a function-local `static const
    rapidjson::Document` parsed once from the spec §6.2 schema literal;
    return it as a `const rapidjson::Value&`.

- [ ] **Step 4: Run the test to verify it passes**

  Run: `cmake --build build-fix --target test_assistant_reply && ./build-fix/tests/test_assistant_reply`
  Expected: PASS (no output, exit 0).

- [ ] **Step 5: Register the test and run the suite**

  Add to `tests/CMakeLists.txt`, next to the other core tests:
  ```cmake
  add_executable(test_assistant_reply test_assistant_reply.cpp)
  target_link_libraries(test_assistant_reply PRIVATE rapidjson)
  add_test(NAME assistant_reply COMMAND test_assistant_reply)
  ```
  and add `test_assistant_reply` to the aggregate `tests` target's
  `DEPENDS` list.
  Run: `cmake --build build-fix --target tests && ctest --test-dir build-fix -R "assistant_reply" --output-on-failure`
  Expected: PASS.

- [ ] **Step 6: Commit gate**

  Staged set: `src/core/assistant_reply.h`, `tests/test_assistant_reply.cpp`,
  `tests/CMakeLists.txt`. Commit only on the operator's instruction.

---

### Task 2: The provider knob (`tool_call_mode`)

**Files:**
- Modify: `src/core/provider.h` (the `Provider` struct)
- Modify: `src/core/llama_client.h` (`LlamaConfig`)
- Modify: `src/config.cpp` (the loader)
- Modify: `schemas/config.schema.json`
- Modify: `config.example.json` (tracked)
- Modify (local only): `config.json` — it is **gitignored and untracked**
  (the live key file), so it is an edit, never a staged file
- Test: create `tests/test_provider_knobs.cpp` and register it. It must
  compile `../src/config.cpp` itself (`test_provider_pool.cpp` does not
  link the loader; only `test_mcp_server`/`test_mcp_client` compile
  `config.cpp` and they are heavyweight MCP rigs):

**Interfaces:**
- Consumes: nothing from Task 1.
- Produces:
  ```cpp
  enum class ToolCallMode { native, schema };
  // in namespace nexus (src/core/provider.h)
  ToolCallMode toolCallMode = ToolCallMode::native;  // per-provider
  bool sendTools = true;                             // tools + tool_choice
  // in LlamaConfig (src/core/llama_client.h)
  ToolCallMode toolCallMode = ToolCallMode::native;  // rotation-wide default
  ```
  Loader precedence: per-provider `tool_call_mode` → rotation-wide
  `inference.tool_call_mode` → `native`. The mode selects **who writes the
  call**, not what shape the call is: both modes ship the catalog and both
  produce the native message.

- [ ] **Step 1: Write the failing test**

  - A provider block with `"tool_call_mode": "schema"` loads with
    `toolCallMode == ToolCallMode::schema`.
  - A provider block with `"tool_call_mode": "native"` loads with
    `toolCallMode == ToolCallMode::native`.
  - A provider block with **no** `tool_call_mode` inherits
    `inference.tool_call_mode` (`"schema"` → schema).
  - A provider block with `"send_tools": false` loads with
    `sendTools == false`.
  - An **unknown** `tool_call_mode` value falls back to `native` and logs a
    WARN (never throws, never aborts).

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-fix --target test_provider_knobs && ./build-fix/tests/test_provider_knobs`
  Expected: FAIL — the fields do not exist.

- [ ] **Step 3: Implement the knobs**

  - `src/core/provider.h`: add the enum + the two members with Doxygen
    comments stating the defaults and the semantics (spec §6.5).
  - `src/core/llama_client.h`: add the rotation-wide `toolCallMode` to
    `LlamaConfig`, replacing `sendNativeTools`.
  - `src/config.cpp`: in `applyInference`, read `tool_call_mode` into
    `cfg.toolCallMode` (unknown → `native` + WARN); in the provider loader,
    read `tool_call_mode` and `send_tools`, inheriting the rotation-wide
    mode when the provider key is absent. Replace the `send_native_tools`
    reads.
  - `schemas/config.schema.json`: add `tool_call_mode` (enum
    `["native","schema"]`) and `send_tools` (boolean) to **both** the
    `inference` properties and the provider properties; replace
    `send_native_tools` in both.
  - `config.json` (local, gitignored): replace `"send_native_tools": true`
    with `"tool_call_mode": "native"`. The loader keeps mapping the old
    key, so a stale local file still works.
  - `config.example.json`: replace every `send_native_tools` with
    `tool_call_mode` (`true` → `"native"`, `false` → `"schema"`).

- [ ] **Step 4: Run the test to verify it passes**

  Run: `cmake --build build-fix --target test_provider_knobs && ./build-fix/tests/test_provider_knobs`
  Expected: PASS.

- [ ] **Step 5: Commit gate**

  Staged set: `src/core/provider.h`, `src/core/llama_client.h`,
  `src/config.cpp`, `schemas/config.schema.json`, `config.example.json`,
  `tests/test_provider_knobs.cpp`, `tests/CMakeLists.txt`. **Not**
  `config.json` (gitignored).

---

### Task 3: The request side — one request, two carriers

**Files:**
- Modify: `src/core/build_request_body.cpp` (the tools/response_format gates)
- Modify: `src/core/build_request_body.h` (the contract comment)
- Modify: `src/core/response_schema.h` (the schema source + structural check)
- Modify: `schemas/default.json` (the schema body — replaced by the spec
  §6.2 schema)
- Test: `tests/test_build_request_body.cpp` (extend),
  `tests/test_response_schema.cpp` (extend)

**Interfaces:**
- Consumes: `nexus::ToolCallMode` + `Provider::sendTools` (Task 2),
  `nexus::assistantMessageSchema()` (Task 1).
- Produces: the existing
  `rapidjson::Document buildRequestBody(const Provider&,
  const rapidjson::Value& messages, const rapidjson::Value& tools,
  const rapidjson::Value& responseFormat, bool sendToolChoice,
  bool stream)` — **signature unchanged** — with the new semantics:
  - `tools` + `tool_choice` ship whenever `p.sendTools` is true and the
    tools array is non-empty, **regardless of mode**.
  - `response_format` ships when `p.toolCallMode == schema` and
    `p.sendResponseFormat` and the schema is non-null. Its value is the
    **native assistant-message schema**, not the caller's envelope schema.

- [ ] **Step 1: Write the failing tests**

  In `tests/test_build_request_body.cpp`:
  - A **schema-mode** provider with a non-empty tools array → the request
    **has** `tools` and `tool_choice` (today it has neither — this is the
    red test).
  - A **native-mode** provider → the request has `tools` + `tool_choice`
    and **no** `response_format` (unchanged behavior).
  - A **schema-mode** provider → the request has `response_format` whose
    `json_schema.schema` equals `nexus::assistantMessageSchema()` (compare
    the serialized forms), and the schema's `properties` contain
    `content` and `tool_calls` and **not** `messages`.
  - A provider with `sendTools == false` → the request has **no** `tools`
    member and **no** `tool_choice` member, even in native mode (the
    escape hatch).
  - A provider with an empty tools array → no `tools` member, and (schema
    mode) `response_format` still ships (the schema describes the reply
    shape regardless of whether tools exist).
  - The `response_format` suppression under native mode still holds.

  In `tests/test_response_schema.cpp`:
  - `validateResponseAgainstSchema(content, nativeSchema)` accepts
    `{"content":"hi","tool_calls":[]}`.
  - It accepts `{"content":"","tool_calls":[{"id":"call_1","type":"function","function":{"name":"shell","arguments":"{}"}}]}`.
  - It rejects `{"messages":[{"message":"hi"}],"tool_calls":[]}` (the old
    envelope shape is **no longer valid** — this pins the deletion).
  - It rejects `{"content":"hi"}` (missing `tool_calls`).

- [ ] **Step 2: Run the tests to verify they fail**

  Run: `cmake --build build-fix --target test_build_request_body test_response_schema && ./build-fix/tests/test_build_request_body && ./build-fix/tests/test_response_schema`
  Expected: FAIL on the new cases.

- [ ] **Step 3: Implement the request builder**

  - `build_request_body.cpp`: replace the `nativeTools` gate with
    `const bool shipTools = p.sendTools && tools.IsArray() && !tools.Empty();`
    and ship `tools`/`tool_choice` on that gate alone. Ship
    `response_format` when `p.toolCallMode == ToolCallMode::schema &&
    p.sendResponseFormat && !responseFormat.IsNull()`.
  - `build_request_body.h`: rewrite the contract comment — the request now
    differs between modes by the presence of `response_format` **only**.
  - `response_schema.h`: the structural check becomes the native shape —
    an object with a `content` string member and a `tool_calls` array
    member; a reply is valid iff `content` is non-blank **or**
    `tool_calls` is non-empty. The valijson path uses
    `RapidJsonAdapter` (already the only adapter after the prerequisite);
    the structural check stays for valijson-less builds.
  - `schemas/default.json`: replace the
    `response_format.json_schema.schema` body with the spec §6.2 schema;
    keep the outer `{"name": "default", "response_format": {…}}` wrapper
    and the `json_schema.name`/`strict` fields.

- [ ] **Step 4: Run the tests to verify they pass**

  Run: `cmake --build build-fix --target test_build_request_body test_response_schema && ./build-fix/tests/test_build_request_body && ./build-fix/tests/test_response_schema`
  Expected: PASS.

- [ ] **Step 5: Commit gate**

  Staged set: `src/core/build_request_body.{h,cpp}`,
  `src/core/response_schema.h`, `schemas/default.json`, the two test files.

---

### Task 4: The reply parse — two carriers, one typed reply

**Files:**
- Modify: `src/core/llama_client.cpp` — `stepParsingReply`
- Modify: `src/core/llama_client.h` — the `InflightRequest` fields
  (`content`/`finalContent`)
- Test: a new `tests/test_reply_parse.cpp` for the pure decision function.

**Interfaces:**
- Consumes: `nexus::parseNativeMessage`, `nexus::parseSchemaMessage`
  (Task 1), `ToolCallMode` (Task 2).
- Produces:
  ```cpp
  // src/core/llama_client.h — InflightRequest gains:
  nexus::AssistantReply reply;       // the parsed reply of the current round
  nexus::AssistantReply finalReply;  // the typed terminal reply (phase Done)
  ```
  and a **pure** decision function, extracted for testability into
  `src/core/reply_parse.h`:
  ```cpp
  namespace nexus {
  enum class ReplyOutcome { finalReply, toolCalls, malformed };
  ReplyOutcome classifyReply(ToolCallMode mode,
                             const rapidjson::Value& message,  // native carrier
                             const std::string& content,      // schema text
                             AssistantReply& out, std::string& err);
  }
  ```

- [ ] **Step 1: Write the failing test**

  `tests/test_reply_parse.cpp`:
  - **native mode**, message `{content:"hi"}` → `finalReply`,
    `out.content == "hi"`, `out.toolCalls.empty()`.
  - **native mode**, message `{content:"", tool_calls:[{id,type,function:{name:"shell",arguments:"{}"}}]}`
    → `toolCalls`, one call named `shell`.
  - **native mode**, message `{content:"", tool_calls:[…]}` → the prose is
    empty and the calls survive (review focus #2).
  - **schema mode**, content `{"content":"hi","tool_calls":[]}` →
    `finalReply`, `out.content == "hi"`.
  - **schema mode**, content `{"content":"","tool_calls":[{…}]}` →
    `toolCalls`.
  - **schema mode**, content `""` → `malformed`, `err` non-empty.
  - **schema mode**, content `"21 of 22 passed"` (a digit-leading scalar)
    → `malformed` (the typed-parse gate — never a value that reaches
    member access).
  - **schema mode**, content `{"content":"hi","tool_calls":[]}` where the
    JSON is **truncated** (`{"content":"hi"`) → `malformed` (review
    focus #4).
  - **native mode**, message with a `tool_calls` entry whose
    `function.name` is missing → `malformed`, `err` names the index.
  - **schema mode**, content in the old envelope shape
    `{"messages":[{"message":"hi"}],"tool_calls":[]}` → `malformed` (the
    manual carrier speaks the native message, not a private dialect).

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-fix --target test_reply_parse && ./build-fix/tests/test_reply_parse`
  Expected: FAIL — the header does not exist.

- [ ] **Step 3: Implement `src/core/reply_parse.h`**

  Header-only, pure. `classifyReply` dispatches on the mode:
  - native → `parseNativeMessage(message, out, err)`; on success, return
    `toolCalls` when `out.toolCalls` is non-empty, else `finalReply`.
  - schema → `parseSchemaMessage(content, out, err)`; same classification.
  - Any parse failure → `malformed` with `err` set.
  It does **not** nudge, does **not** salvage, and does **not** touch
  client state — those stay in `llama_client.cpp`.

- [ ] **Step 4: Rewire `stepParsingReply`**

  In `src/core/llama_client.cpp`:
  - Delete the `nativeTransport` / `envelopeParsed` split, the `synth`
    envelope rewrite and the re-parse of `req.content`.
  - Call `classifyReply(mode, message, contentStr, req.reply, err)`.
  - On `toolCalls`: `req.content = contentStr` (kept for the log/diagnostic
    only), `req.nudgeCount = 0`, `req.phase = ToolCallPending`.
  - On `finalReply`: `req.finalReply = std::move(req.reply);
    req.phase = Done;` — **no serialization**; the typed reply is the
    terminal value. (A move is required: `rapidjson::Document` is
    move-only.)
  - On `malformed`: keep today's nudge behavior — `req.phase =
    NudgePending` — with `err` in the log line.
  - **The native brace gate** (`opensWithBrace`) is applied on the
    **native carrier only**: a native final reply is prose, so
    brace-rooted content is a tool-call leak → nudge. On the schema
    carrier the reply must open with `{`; the gate is not applied there.

- [ ] **Step 5: Run the test to verify it passes**

  Run: `cmake --build build-fix --target test_reply_parse && ./build-fix/tests/test_reply_parse`
  Expected: PASS.

- [ ] **Step 6: Commit gate**

  Staged set: `src/core/reply_parse.h`, `src/core/llama_client.{h,cpp}`,
  `tests/test_reply_parse.cpp`, the `tests/CMakeLists.txt` registration.

---

### Task 5: The executor — one path, no re-parse

**Files:**
- Modify: `src/core/llama_client.cpp` — `stepToolCallPending`
- Test: `tests/test_tool_call_parse.cpp` (extend) — the validator's
  behavior is pinned there.

**Interfaces:**
- Consumes: `req.reply.toolCalls` (Task 4) — the typed calls, already
  validated by `parseNativeMessage`/`parseSchemaMessage`.
- Produces: no new public interface; the executor's inputs change from a
  JSON array (re-parsed from `req.content`) to `req.reply.toolCalls`.

- [ ] **Step 1: Write the failing test**

  In `tests/test_tool_call_parse.cpp`, add cases proving the validator
  still accepts both argument carriers **through the new parse path**:
  - `parseSchemaMessage` with `arguments` as a JSON-encoded string → the
    call's `args` is an object with the decoded members.
  - `parseSchemaMessage` with `arguments` as an inline object → the same.
  - A malformed entry (missing `function.name`) → the parse fails with an
    error naming the index, and **no** call is produced (so the executor
    can never dispatch a half-parsed call).

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-fix --target test_tool_call_parse && ./build-fix/tests/test_tool_call_parse`
  Expected: FAIL on the new cases (the parse helpers do not exist yet in
  the test's includes, or the behavior differs).

- [ ] **Step 3: Rewire the executor**

  In `stepToolCallPending`:
  - Delete the re-parse block and the `toolCallsArray` JSON array; iterate
    `req.reply.toolCalls` directly.
  - The executor does **not** re-validate the wire entry: the parse
    boundary already ran `parseToolCallEntry` on the flat call. A parse
    failure never reaches the executor (it becomes a nudge).
  - The rejected-entry tombstone (`(unparsed)`) and the "re-emit the
    tool_calls entry" error body remain for the case where the parse
    succeeded but the name/id is unusable; the error text teaches the
    **native** entry shape:
    `{"id":"call_1","type":"function","function":{"name":"<tool>","arguments":"{...}"}}`.
  - The "pre-tool-call feedback" block currently walks the envelope's
    `messages[]`; it now emits `req.reply.content` (one prose string) to
    the reply sink when non-blank.
  - Everything else (the two-pass subagent grouping, the tool/result
    events, the argument preview) is unchanged.

- [ ] **Step 4: Run the test to verify it passes**

  Run: `cmake --build build-fix --target test_tool_call_parse && ./build-fix/tests/test_tool_call_parse`
  Expected: PASS.

- [ ] **Step 5: Commit gate**

  Staged set: `src/core/llama_client.cpp`, `tests/test_tool_call_parse.cpp`.

---

### Task 6: The history — the native assistant turn + addressed results

**Files:**
- Modify: `src/core/llama_client.cpp` — the assistant echo, the tool-result
  message construction, and the request assembly
- Modify: `src/core/session_projection.{h,cpp}` — `ProjectedMessage.toolCalls`
  becomes typed
- Test: `tests/test_request_shape.cpp` (the request-shape pin) — extend.

**Interfaces:**
- Consumes: `req.reply` (Task 4), `nexus::ToolCall` + the entry parser
  (Task 1).
- Produces: `src/core/history_message.h`:
  ```cpp
  namespace nexus {
  void appendAssistantHistoryMessage(rapidjson::Value& messages,
                                     rapidjson::Value::AllocatorType& alloc,
                                     const AssistantReply& reply);
  void appendToolResultMessage(rapidjson::Value& messages,
                               rapidjson::Value::AllocatorType& alloc,
                               const std::string& toolCallId,
                               const std::string& result);
  }
  ```
  and `ProjectedMessage::toolCalls` becomes `std::vector<ToolCall>`.

- [ ] **Step 1: Write the failing test**

  In `tests/test_request_shape.cpp`, add a case that builds the two
  history messages from a typed reply and asserts:
  - The assistant message is an object with `role == "assistant"`,
    `content == "<prose>"`, and a `tool_calls` array whose entry is the
    native shape (`function.name`, `function.arguments` as a **string**).
  - The result message is `{"role":"tool","tool_call_id":"call_1","content":"<result>"}`
    — exactly these three members (no `name`), and the `tool_call_id`
    equals the assistant's call id (review focus #5).
  - The projection of an `assistant/message` event with a `toolCall`
    block and a paired `tool/result` event produces the **same two
    messages** the live writers produce (the parity pin).

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-fix --target test_request_shape && ./build-fix/tests/test_request_shape`
  Expected: FAIL — `core/history_message.h` does not exist.

- [ ] **Step 3: Implement `src/core/history_message.h` and rewire**

  - `appendAssistantHistoryMessage`: `role`, `content`, and `tool_calls`
    (the native entries, `arguments` as a JSON string), appended into the
    caller's `messages` array with the caller's allocator.
  - `appendToolResultMessage`: `role:"tool"`, `tool_call_id`, `content` —
    no `name`.
  - `session_projection.{h,cpp}`: `ProjectedMessage::toolCalls` becomes
    `std::vector<nexus::ToolCall>`; `projectSurface` parses each
    `toolCall` block with `parseNativeToolCallEntry` once. The request
    assembly calls `appendAssistantHistoryMessage` for an assistant row
    with calls instead of re-serializing a JSON string.
  - In `stepToolCallPending`, replace the assistant echo
    (`priorAssistant["content"] = req.content`) with
    `nexus::appendAssistantHistoryMessage(req.messages, alloc, req.reply)`.
  - Replace the single `role:"user"` results message with **one
    `role:"tool"` message per call**, appended in call order, each
    carrying that call's `tool_call_id`. The `resultsBody` text
    ("Tool results:\n… Please use these results to answer the user.") is
    **deleted**.
  - The pairing guard stays in the projection (an orphan result is
    `role:"user"`); the live path always appends the assistant turn
    before its results, so its calls are paired by construction.
  - The `req.msgRowIds` bookkeeping must stay index-aligned with
    `req.messages`: append one row id per new message (one per tool
    result).

- [ ] **Step 4: Run the test to verify it passes**

  Run: `cmake --build build-fix --target test_request_shape && ./build-fix/tests/test_request_shape`
  Expected: PASS.

- [ ] **Step 5: Commit gate**

  Staged set: `src/core/history_message.h`, `src/core/llama_client.cpp`,
  `src/core/session_projection.{h,cpp}`, `tests/test_request_shape.cpp`,
  the test registration.

---

### Task 7: The final reply — typed all the way to the UI and the subagent

**Files:**
- Modify: `src/core/llama_client.cpp` — `emitReplyAndLog` and the
  `envelopeOf(...)` call sites (21 sites)
- Modify: `src/core/llama_client.h` — `finalContent` → `finalReply`;
  `externalResult_` → typed; `takeTurnResult()`
- Modify: `src/core/llama_envelope.h` (delete)
- Modify: `src/tools/subagent.{h,cpp}` — `decodeChildResult` /
  `childOutcomeOk`, `takeTurnResult` call sites
- Modify: `src/core/envelope_text.h` — delete `sanitizeAssistantProse`,
  `extractReadableAssistantText`, `looksLikeToolCallEnvelope`; keep
  `parseJsonObject` and `opensWithBrace`
- Test: `tests/test_llama_envelope.cpp` (delete),
  `tests/test_subagent.cpp` (extend), `tests/test_envelope_text.cpp`
  (trim the envelope cases)

**Interfaces:**
- Consumes: `nexus::AssistantReply` (Task 1), `req.finalReply` (Task 4).
- Produces:
  ```cpp
  // src/core/llama_client.h
  struct TurnResult {
    nexus::AssistantReply reply;
    bool ok = false;          // false = a terminal error the engine emitted
  };
  TurnResult takeTurnResult();
  ```
  `nexus::envelopeOf` is **deleted**; every call site becomes a typed
  assignment. No code serializes a reply to JSON to read it back.

- [ ] **Step 1: Write the failing tests**

  - `tests/test_llama_envelope.cpp`: delete the file and its registration
    — Task 1's `test_assistant_reply` already pins
    `writeAssistantMessage`.
  - `tests/test_subagent.cpp`: a `TurnResult{reply:{content:"the answer"},
    ok:true}` yields the text `"the answer"`; a `TurnResult{ok:false,
    reply:{content:"Error: boom"}}` yields the failure text and `ok ==
    false` (never a JSON parse, never the raw JSON).
  - `tests/test_envelope_text.cpp`: delete the
    `looksLikeToolCallEnvelope` / `sanitizeAssistantProse` /
    `extractReadableAssistantText` cases; keep the `parseJsonObject` and
    `opensWithBrace` cases.

- [ ] **Step 2: Run the tests to verify they fail**

  Run: `cmake --build build-fix --target test_subagent test_envelope_text && ./build-fix/tests/test_subagent && ./build-fix/tests/test_envelope_text`
  Expected: FAIL (the typed result does not exist; the trimmed test still
  references the deleted helpers).

- [ ] **Step 3: Implement**

  - `llama_envelope.h`: delete the file. Every `nexus::envelopeOf(x)` call
    site sets `req.finalReply.content = x` with empty `toolCalls`; the
    terminal-error sites also set `ok = false`.
  - `emitReplyAndLog`: read `req.finalReply.content` directly — no
    `parseJsonObject`, no `messages[]` walk, no
    `extractReadableAssistantText`. The persisted assistant row and the
    `assistant/message` event use that string.
  - `llama_client.h`: `externalResult_` becomes `TurnResult`;
    `takeTurnResult()` returns it by value (a move). The external Done
    sites move the reply into `externalResult_.reply` and set `ok`.
  - `src/tools/subagent.{h,cpp}`: delete `decodeChildResult` and
    `childOutcomeOk`; the call sites read `result.ok` and
    `result.reply.content`. Update the `subagent.h` contract comment.
  - `src/core/envelope_text.h`: delete `looksLikeToolCallEnvelope`,
    `sanitizeAssistantProse`, and `extractReadableAssistantText`.
    `opensWithBrace` survives and stays **native-only** (Task 4 uses it
    only on the native carrier). `parseJsonObject` stays.

- [ ] **Step 4: Run the tests to verify they pass**

  Run: `cmake --build build-fix --target test_subagent test_envelope_text && ./build-fix/tests/test_subagent && ./build-fix/tests/test_envelope_text`
  Expected: PASS.

- [ ] **Step 5: Run the full suite**

  Run: `cmake --build build-fix --target tests && ctest --test-dir build-fix --output-on-failure`
  Expected: all pass (the removed `llama_envelope` test is gone).

- [ ] **Step 6: Commit gate**

  Staged set: `src/core/llama_client.{h,cpp}`, `src/core/llama_envelope.h`
  (deleted), `src/core/envelope_text.h`, `src/tools/subagent.{h,cpp}`,
  `tests/test_llama_envelope.cpp` (deleted), `tests/test_subagent.cpp`,
  `tests/test_envelope_text.cpp`, `tests/CMakeLists.txt`.

---

### Task 8: The salvage + nudge paths speak the native shape

**Files:**
- Modify: `src/core/tool_call_parse.h` — `repairUnescapedArguments`
- Modify: `src/core/llama_client.cpp` — the malformed-entry nudge and the
  reply nudge builder
- Test: `tests/test_tool_call_parse.cpp` (extend)

**Interfaces:**
- Consumes: the native entry shape (Task 1).
- Produces: `nexus::repairUnescapedArguments(const std::string& raw,
  std::string& out)` — same signature, new behavior: it rewrites an
  unescaped `arguments` string **inside a native `function` object** into
  an inline object, and returns false when there is nothing to repair.

- [ ] **Step 1: Write the failing test**

  In `tests/test_tool_call_parse.cpp`:
  - A raw schema-mode reply whose `function.arguments` is an unescaped
    JSON string —
    `{"content":"","tool_calls":[{"id":"call_1","type":"function","function":{"name":"shell","arguments":"{"cmd":"ls"}"}}]}`
    — is **repaired** into
    `{"content":"","tool_calls":[{"id":"call_1","type":"function","function":{"name":"shell","arguments":{"cmd":"ls"}}}]}`
    and the repaired text parses.
  - A well-formed reply is **not** modified (`repairUnescapedArguments`
    returns false).
  - A reply with no `arguments` at all → false.

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-fix --target test_tool_call_parse && ./build-fix/tests/test_tool_call_parse`
  Expected: FAIL on the repair case (today's regex matches the *envelope's*
  flat `arguments`, so the nested form is missed).

- [ ] **Step 3: Implement**

  - `tool_call_parse.h`: re-target the regex at the nested form: match
    `"arguments"\s*:\s*"(\{.*?\})"\s*` **inside** a `"function"`
    object. Keep the "only apply on a failed parse, re-verify after
    repair" contract. The fast path's probe (parse the raw; if it parses,
    return false) stays.
  - `llama_client.cpp`: the malformed-entry error teaches the **nested**
    entry:
    `{"id":"call_1","type":"function","function":{"name":"<tool>","arguments":"{...}"}}`.
  - `llama_client.cpp`: delete the `messages[]`-walking `emptyMsgTrigger`
    block. The nudge now classifies the typed outcome:
    - empty reply (`content` blank, no calls) → "Your previous response
      was empty…" (unchanged text);
    - malformed (parse failed) → teach the native message:
      `{"content":"<reply>","tool_calls":[]}` for prose, or the nested
      tool entry for a call;
    - the native brace-leak branch keeps its existing abort text.

- [ ] **Step 4: Run the test to verify it passes**

  Run: `cmake --build build-fix --target test_tool_call_parse && ./build-fix/tests/test_tool_call_parse`
  Expected: PASS.

- [ ] **Step 5: Commit gate**

  Staged set: `src/core/tool_call_parse.h`, `src/core/llama_client.cpp`,
  `tests/test_tool_call_parse.cpp`.

---

### Task 9: The prompt contract

**Files:**
- Modify: `prompts/system.md` — the "Output Format" section
- Modify: `prompts/native-output-format.md` — keep the native carrier's
  text, add the shape statement
- Test: none (prompts are not unit-tested; verified live in Task 10)

**Interfaces:**
- Consumes: the native shape (spec §6.1).
- Produces: the schema-mode prompt teaches the **native assistant-message
  JSON**; the native prompt teaches "emit the tool call through the
  platform; your prose is the reply". The two prompts describe the same
  entry — only the writer differs; the manual contract is not a dialect.

- [ ] **Step 1: Rewrite the schema-mode contract**

  In `prompts/system.md`, replace the "Output Format" section with the
  native-message contract:

  > Always respond with a single JSON object shaped like an assistant
  > message: `content` (your reply text) and `tool_calls` (the tools you
  > want to run). A plain answer is `{"content":"<reply>","tool_calls":[]}`.
  > A tool call is `{"content":"","tool_calls":[{"id":"call_1","type":"function","function":{"name":"<tool>","arguments":"{<json-args>}"}}]}`.
  > `arguments` is a JSON **string** holding the args object. `content` and
  > `tool_calls` may both be non-empty. Do not write anything outside the
  > JSON object.
  >
  > THE CHANNEL RULE: `content` is your reply TO THE USER. Tool
  > `arguments` are MACHINE PARAMETERS for the tool only. …
  >
  > A tool action happens ONLY by emitting its entry in THIS reply's
  > `tool_calls` array. …

  Keep the existing "Across tool rounds…" paragraph, re-pointed at
  `content` instead of `messages[]`.

- [ ] **Step 2: Adjust the native prompt**

  In `prompts/native-output-format.md`, add one sentence stating that a
  tool call is emitted through the platform's tool-calling mechanism with
  the standard fields (`id`, `type`, `function.name`, `function.arguments`)
  — the same entry the schema carrier writes by hand.

- [ ] **Step 3: Commit gate**

  Staged set: `prompts/system.md`, `prompts/native-output-format.md`.

---

### Task 10: Live verification (both carriers)

**Files:**
- Modify: `scripts/loadtest/fake_sse_server.py` — the `tool` mode still
  emits the old envelope; make it emit the native message

**Interfaces:**
- Consumes: everything above.
- Produces: the evidence that the unified shape works against a real
  server in both carriers, and that both carriers produce the same wire
  history.

- [ ] **Step 1: Build and run the clean gate**

  Run: `cmake --build build-fix --clean-first --target tests && cmake --build build-fix && ctest --test-dir build-fix --output-on-failure`
  Expected: all pass.

- [ ] **Step 2: Update the fake server's schema mode**

  `scripts/loadtest/fake_sse_server.py`'s `tool` mode still emits
  `{"messages":[…],"tool_calls":[…]}`. Replace its payload with the
  native message shape (`{"content":"…","tool_calls":[…]}`). Keep
  `nativetool` as the native carrier. The fake server is test
  infrastructure — it speaks the one shape, not a compatibility dialect.

- [ ] **Step 3: Live-test the native carrier**

  Start the fake server in `nativetool` mode on a free port with an
  isolated `db_path` (never the production DB), run the agent, and drive
  one prompt that emits a tool call. Verify from the captured pane and
  the per-run log:
  - the tool row appears with the tool's name and args preview;
  - the tool result appears;
  - the agent's final prose reply appears;
  - the log shows the assistant turn carrying `tool_calls` and a
    `role:"tool"` result message.

- [ ] **Step 4: Live-test the schema carrier**

  Same rig with `tool_call_mode: "schema"` (and a config whose provider
  is the fake endpoint). Verify the same four outcomes — and,
  additionally, that the **request body contains the `tools` array** (the
  red test from Task 3 proved it did not before) and that the model was
  able to name a tool at all (it could not before: the catalog was never
  sent).

- [ ] **Step 5: Verify the history on the wire**

  Capture the second request body (the fake server's `DUMP_REQ` hook) for
  **both** carriers and confirm each contains an assistant message with a
  `tool_calls` array and a `role:"tool"` message with the matching
  `tool_call_id`. The two captured histories must be identical in shape
  (modulo ids/content) — that is the operator's "no difference" proof.

- [ ] **Step 6: Commit gate**

  Staged set: `scripts/loadtest/fake_sse_server.py`. Commit only on the
  operator's instruction.
