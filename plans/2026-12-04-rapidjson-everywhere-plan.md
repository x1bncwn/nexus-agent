# RapidJSON Everywhere — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Remove jsoncpp from the tree entirely and make RapidJSON the only JSON implementation — in the engine, the MCP layer, the tests, the valijson adapters, and across the plugin ABI.

**Architecture:** RapidJSON 1.1.0 is vendored header-only under `third_party/rapidjson/` and exposed as an INTERFACE CMake target `rapidjson` (the `third_party/nexus-tui/` precedent). Every `Json::Value` becomes a `rapidjson::Document`/`rapidjson::Value`; every tree producer becomes a RapidJSON `Writer`. There is **no bridge**: a jsoncpp→RapidJSON conversion layer would keep only 1.05–1.8× of the measured win (design §4.3) and would leave two JSON stacks in the build. The plugin ABI crosses `rapidjson::Value` instead of `Json::Value`; host and plugin compile the *same vendored headers*, so the layout guarantee is stronger than today's "both link the same system libjsoncpp".

**Tech Stack:** C++17, RapidJSON 1.1.0 (vendored, MIT), valijson (optional, `rapidjson_adapter.hpp`), CMake/Ninja.

**Spec:** `plans/2026-12-04-one-json-one-shape-design.md` (read §4 for the measurements, §6.8 for the ABI)

**Runs first:** this plan lands **before** `plans/2026-12-04-one-transport-shape-plan.md`. The swap is mechanical and behavior-preserving; the transport plan then writes the unified shape once, in RapidJSON, with no jsoncpp type in any new interface (operator directive 2026-12-04: *"IF WE ARE USING RAPIDJSON ANYWHERE, WE USE IT EVERYWHERE"*).

## Global Constraints

- **One JSON library at the end.** The swap is one atomic change: the tree does **not** compile between Task 2's steps, and that is expected. Do **not** add a `Json::Value`↔`rapidjson::Value` bridge, a conversion helper, or a temporary overload to get an intermediate build — a file that includes both `<json/json.h>` and `<rapidjson/document.h>` is a failure.
- **No bridge.** Do not introduce a `JsonCppAdapter`-style conversion shim or any file that includes both headers. Every file is converted wholesale.
- RapidJSON's DOM is a template: `rapidjson::Value` is
  `GenericValue<UTF8<>, MemoryPoolAllocator<>>`. Both sides of the plugin
  ABI use the **default** instantiation (design C2).
- A `rapidjson::Value` handed across the ABI is owned by the host's
  `Document` and is valid **only for the duration of the call** (design C3).
- The tracked plugin binaries (`tools/lib/libtool_*.so`, 19) are build
  artifacts: rebuild and commit them whenever the plugin sources or the
  ABI change (AGENTS.md policy).
- `rapidjson::Value` construction sites must use an **explicit allocator**
  (`doc.GetAllocator()`), never the default `MemoryPoolAllocator<>` —
  mixing allocators across a `Document` is a heap-corruption bug.
- Reading a member: `v.HasMember("x")`, `v["x"].IsString()`,
  `v["x"].GetString()`, `v["x"].GetInt()`, `v["x"].GetBool()`,
  `v["x"].GetArray()`, `v["x"].Size()`, `v["x"].IsObject()`,
  `v["x"].IsNull()`. Writing: `v.AddMember("x", val, alloc)`,
  `v.PushBack(val, alloc)`, `v.SetString(s, len, alloc)`.
- **jsoncpp's lenient reader is gone**: RapidJSON rejects a non-object
  root with a parse error only in `kParseStopWhenDoneFlag`-less strict
  mode; by default `"21 of 22 passed"` parses as the **number** 21 with
  the tail ignored. The tree-wide typed-parse gate (`parseJsonObject`)
  must therefore still check `IsObject()` — that check is what rejects it.
- RapidJSON's `Writer` needs `RAPIDJSON_HAS_STDSTRING` (the default) for
  `std::string` support — verify the vendored copy's `rapidjson.h` does
  not disable it.
- **Double formatting is pinned.** `serializeRequestBody` must emit the
  shortest round-trip form (`0.95`, never `0.94999999999999996`). The
  test asserts it.
- Clean gate before every commit:
  `cmake --build build-fix --clean-first --target tests && cmake --build build-fix && ctest --test-dir build-fix`.
- **Commits require the operator's explicit instruction.**
- Never modify `nexus-agent.db` or any production DB.

## Review Focus

1. **A RapidJSON parse of a digit-leading scalar** (`"21 of 22 passed"`) —
   RapidJSON parses this as the number 21 with the tail ignored, exactly
   like jsoncpp. Any code that reaches a member on it would crash; the
   `IsObject()` gate must reject it. (Design anti-goal A1's cousin: the
   typed-parse contract must survive the library swap.)
2. **A `rapidjson::Value` whose `Document` dies before the value is used**
   — the classic RapidJSON lifetime bug. The plugin ABI is the exposed
   surface: a plugin that retains a pointer into the args is a
   use-after-free in the host. The MCP path's args document must outlive
   `executeTool`; the virtual-tool schema must be copied into a host-owned
   document at registration.
3. **The request body must remain byte-identical in meaning** — the same
   fields, the same numbers, the same escaping. `jsoncpp`'s
   `StreamWriterBuilder` with `precision: 6` +
   `precisionType: "significant"` was chosen because jsoncpp's default
   17-significant-digit output (`0.94999999999999996`) is rejected by
   some providers with HTTP 400. **RapidJSON's default double output is
   shortest-round-trip** — assert `0.95` does not become
   `0.94999999999999996`.
4. **A 9 MB request body** — the real captured bodies are 8–9.5 MB. The
   RapidJSON writer must handle them without a pathological allocation
   pattern (the jsoncpp path was 50–68 ms/serialize).
5. **A plugin built against a different RapidJSON than the host** — the
   layout guarantee now depends on the *vendored headers*, not on a
   system package version. A stale tracked `.so` from before the swap is
   exactly this case: `dlopen`ing it against the new host is undefined
   behavior. The ABI change must ship with all 19 rebuilt binaries.

---

### Task 1: Vendor RapidJSON and make it a build target

**Files:**
- Create: `third_party/rapidjson/` (the upstream headers)
- Create: `third_party/rapidjson/LICENSE.txt`
- Create: `third_party/rapidjson/README`
- Modify: `CMakeLists.txt` (add the INTERFACE target; **do not** remove
  `find_package(jsoncpp REQUIRED)` yet — Task 2 does that)
- Test: none (the build is the test)

**Interfaces:**
- Consumes: nothing.
- Produces: the CMake target `rapidjson` — an INTERFACE library carrying
  the include directory:
  ```cmake
  add_library(rapidjson INTERFACE)
  target_include_directories(rapidjson INTERFACE ${CMAKE_SOURCE_DIR}/third_party/rapidjson/include)
  ```
  Every target that includes a RapidJSON header links `rapidjson`.

- [ ] **Step 1: Copy the headers**

  Copy the RapidJSON 1.1.0 headers from the installed system package
  (`/usr/include/rapidjson/`, from `rapidjson-dev 1.1.0+dfsg2-7.4`) into
  `third_party/rapidjson/include/rapidjson/`. Copy the MIT license text
  from `/usr/share/doc/rapidjson-dev/copyright` into
  `third_party/rapidjson/LICENSE.txt`.

- [ ] **Step 2: Write `third_party/rapidjson/README`**

  Follow the `third_party/nexus-tui/README` convention: the upstream
  project + version, the snapshot date (2026-12-04), the upstream URL, the
  license, and the reason for vendoring (hermetic build; no JSON system
  dependency; the plugin ABI's layout guarantee depends on these exact
  headers). Record that no local patches exist.

- [ ] **Step 3: Add the CMake target**

  In `CMakeLists.txt`, next to the `nexustui` target:
  ```cmake
  add_library(rapidjson INTERFACE)
  target_include_directories(rapidjson INTERFACE
    ${CMAKE_SOURCE_DIR}/third_party/rapidjson/include)
  ```

- [ ] **Step 4: Verify the target compiles**

  Run: `cmake -G Ninja -B build-fix && cmake --build build-fix --target nexus-agent`
  Expected: unchanged build (nothing links `rapidjson` yet) — the point is
  that the configure succeeds and the tree still builds.

- [ ] **Step 5: Commit gate**

  Staged set: `third_party/rapidjson/**`, `CMakeLists.txt`.

---

### Task 2: The atomic swap

**Why one task:** every boundary is coupled. `llama_client.cpp` calls
`ToolManager::executeTool`, which crosses the plugin ABI, which the 19
plugins implement; the core headers are included by the engine; the tests
include every header. Converting any one scope alone leaves a file that
needs both JSON types. The honest unit is the whole tree — and the
operator's directive forbids a bridge. The steps below are an **order of
work**, not independently buildable milestones: do not run the build
between steps 1–7, and do not "fix" an intermediate error with a
conversion helper.

**Files:**
- Modify: every file in `src/` that contains `Json::Value` (56 files,
  442 occurrences)
- Modify: every file in `tests/` that contains `Json::Value` (14 files,
  315 occurrences)
- Modify: all 19 `src/tools/plugins/tool_*.cpp`
- Modify: `src/tools/tool_abi.h`, `src/tools/tool_manager.{h,cpp}`
- Modify: `CMakeLists.txt`, `tests/CMakeLists.txt`
- Modify: `AGENTS.md`
- Test: the whole suite + the new pins in Step 8

**Interfaces:**
- Consumes: `rapidjson` (Task 1).
- Produces:
  ```cpp
  // src/tools/tool_abi.h
  extern "C" {
  std::string tool_execute(const rapidjson::Value& args);
  ...
  }
  // src/tools/tool_manager.h
  std::string executeTool(const std::string& name,
                          const rapidjson::Value& args);
  bool registerVirtualTool(
      const std::string& name, const std::string& description,
      const rapidjson::Value& parameters,
      std::function<std::string(const rapidjson::Value&)> dispatcher);
  // src/core/build_request_body.h
  rapidjson::Document buildRequestBody(const Provider& p,
                                       const rapidjson::Value& messages,
                                       const rapidjson::Value& tools,
                                       const rapidjson::Value& responseFormat,
                                       bool sendToolChoice,
                                       bool stream = false);
  std::string serializeRequestBody(const rapidjson::Value& req);
  ```
  The host owns the `Document` that backs `args`; the plugin reads during
  the call only (design C3).

- [ ] **Step 1: Convert the leaf core headers**

  Convert, in this order (no build yet):
  1. `src/core/tool_output.h`, `src/core/job_notice.h`,
     `src/core/token_accounting.h`, `src/core/request_shape.h`
  2. `src/core/envelope_text.h` — `parseJsonObject(const std::string&,
     rapidjson::Document&)`; keep the `IsObject()` gate. The envelope
     helpers (`looksLikeToolCallEnvelope`, `sanitizeAssistantProse`,
     `extractReadableAssistantText`, `opensWithBrace`) are converted
     mechanically; the transport plan deletes most of them later.
  3. `src/core/tool_call_parse.h` — `ParsedToolCall::args` becomes
     `rapidjson::Document`; `repairUnescapedArguments` unchanged in
     behavior.
  4. `src/core/response_schema.h` — `validateResponseAgainstSchema(const
     std::string&, const rapidjson::Value&)`; swap
     `valijson::adapters::JsonCppAdapter` for
     `valijson::adapters::RapidJsonAdapter` **in this file now** (do not
     leave a dual-adapter file).
  5. `src/core/session_projection.{h,cpp}`, `session_export.cpp`,
     `context_manager.cpp`, `memory_capture.{h,cpp}`,
     `model_catalog.cpp`, `tool_validator.{h,cpp}` (swap the adapter
     here too), `llama_envelope.h` (mechanical; the transport plan
     deletes it).

- [ ] **Step 2: Convert the SSE path (the hot path)**

  `src/core/sse_adapter.cpp`'s `parseDataLine` becomes:
  ```cpp
  bool parseDataLine(const std::string& payload, bool& isDone,
                     rapidjson::Document& out);
  ```
  — **no `CharReaderBuilder`, no `istringstream`**. The adapter's event
  extraction reads the members with `HasMember`/`IsString`/`GetString`.
  `SseEvent::usage` becomes a `rapidjson::Document` (it owns its
  allocator; a bare `Value` would dangle). `src/core/sse_state.h`'s
  `synthesizeNonStreamingBody` builds a `Document` and serializes it with
  the new writer.

- [ ] **Step 3: Convert the request builder**

  `src/core/build_request_body.{h,cpp}`:
  - `buildRequestBody` returns a `rapidjson::Document` by value. It
    deep-copies the borrowed `messages`/`tools`/`responseFormat` into its
    own document (`AddMember` moves a non-const `Value&`; for a borrowed
    `const Value&`, copy with `Value(v, alloc)` or `CopyFrom`).
  - `serializeRequestBody(const rapidjson::Value&)` uses
    `rapidjson::StringBuffer` + `rapidjson::Writer` (compact). Pin the
    double output (review focus #3).
  - The `response_format`/`tools` gates are unchanged in this plan
    (behavior-preserving); the transport plan changes them.

- [ ] **Step 4: Convert the engine**

  `src/core/llama_client.{h,cpp}` (96 occurrences):
  - The owned trees in `InflightRequest` (`messages`, `tools`,
    `responseFormatSnap`, the usage snapshot) become
    `rapidjson::Document` members — each owns its allocator, so a stored
    `Value` cannot dangle.
  - The request assembly, the reply parse, the event-log writers, the
    `envelopeOf` sites, and the error envelopes all use Documents.
  - `emitReplyAndLog` parses with `Document::Parse` and iterates the
    members directly.
  - Convert in this order within the file: the struct fields, the request
    assembly, the parse paths, the event-log writers.

- [ ] **Step 5: Convert the tool boundary and the 19 plugins**

  - `src/tools/tool_abi.h`: include `<rapidjson/document.h>`; change the
    signature; rewrite the banner sentence to "C++ TYPES cross the
    boundary (std::string, rapidjson::Value, shared_ptr) — plugins and
    the host compile the SAME vendored RapidJSON headers
    (third_party/rapidjson), so the DOM layout and the default allocator
    match".
  - `src/tools/tool_manager.{h,cpp}`: `executeTool` takes a `const
    rapidjson::Value&`; the args object it builds (the schema-validated
    args plus the injected `session`) is a function-local
    `rapidjson::Document`; the value handed to the plugin is a reference
    into it. `registerVirtualTool` takes a `const rapidjson::Value&`
    schema and **copies it into a host-owned `rapidjson::Document`**
    stored in `VirtualTool` (a stored reference would dangle); the
    dispatcher takes `const rapidjson::Value&`. The permission handler's
    args parameter follows.
  - The 19 plugins: replace `args["x"].asString()` → `args["x"].GetString()`,
    `args["x"].isString()` → `args["x"].IsString()`,
    `args["x"].isArray()` → `args["x"].IsArray()`,
    `args["x"].size()` → `args["x"].Size()`,
    `args["x"].asInt()` → `args["x"].GetInt()`,
    `args["x"].asBool()` → `args["x"].GetBool()`,
    `args.get("x", default)` → `args.HasMember("x") ? args["x"] : default`,
    and every `Json::Value` construction → `rapidjson::Value` with the
    document's allocator.
  - No plugin and no virtual dispatcher may retain a pointer/reference
    into the args after returning; state the contract in the banner.

- [ ] **Step 6: Convert the outer layers**

  `src/agent.{h,cpp}`, `src/config.cpp` (including the two
  `RapidJsonAdapter` uses — do not leave a dual-adapter file),
  `src/main.cpp`, `src/mcp/mcp_client.{h,cpp}`, `src/mcp/mcp_server.cpp`
  (the JSON-RPC objects become `Document`s; the `params.arguments`
  document must outlive the `executeTool` call), and
  `src/tui/transcript_layout.h`.

- [ ] **Step 7: Convert the tests**

  The 14 test files (315 occurrences). Each `Json::Value` becomes a
  `rapidjson::Document`/`Value`; the `CHECK_EQ(req["model"].asString(), …)`
  idiom becomes `CHECK_EQ(std::string(req["model"].GetString()), …)`.
  Add the two pins:
  - `parseJsonObject("21 of 22 passed", doc)` → false (`IsObject()`).
  - `serializeRequestBody` of a body with `temperature: 0.95` → contains
    `"temperature":0.95`, not `0.94999999999999996`.

- [ ] **Step 8: Remove jsoncpp from the build**

  - `CMakeLists.txt`: delete `find_package(jsoncpp REQUIRED)`; the
    nexus-agent target links `rapidjson` instead of `jsoncpp_lib`; the
    plugin targets link `rapidjson`.
  - `tests/CMakeLists.txt`: every `jsoncpp_lib` link becomes `rapidjson`
    (RapidJSON is header-only, so the link is an include-path carrier).
  - Prove it: `grep -rn "json/json.h\|Json::Value\|jsoncpp" src/ tests/
    CMakeLists.txt tests/CMakeLists.txt` → **no output**.

- [ ] **Step 9: Update `AGENTS.md`**

  - The technology stack: "jsoncpp" → "RapidJSON (vendored, header-only,
    `third_party/rapidjson/`)".
  - The plugin-ABI bullet: "the same system libstdc++/libjsoncpp" → "the
    same system libstdc++ and the same vendored RapidJSON headers".
  - The tracked-plugin-binary bullet: the ABI now crosses
    `rapidjson::Value`; the rebuild obligation is unchanged.
  - The dependency list: remove jsoncpp.

- [ ] **Step 10: Build and run the clean gate**

  Run: `cmake -G Ninja -B build-fix && cmake --build build-fix --clean-first --target tests && cmake --build build-fix && ctest --test-dir build-fix --output-on-failure`
  Expected: all pass, with no jsoncpp in the configure output. Fix every
  error; there is no intermediate green state to fall back to.

- [ ] **Step 11: Rebuild the tracked plugin binaries**

  Run: `cmake --build build-fix`
  Expected: the 19 `tools/lib/libtool_*.so` are refreshed by the
  POST_BUILD copy step. Verify with `git status --short -- tools/lib/`
  (19 modified `.so`).

- [ ] **Step 12: Prove the binary does not link jsoncpp**

  Run: `ldd build-fix/nexus-agent | grep -i jsoncpp` → **no output**.
  Run: `nm -D build-fix/nexus-agent | grep -c Json` → 0 (or only
  unrelated symbols).

- [ ] **Step 13: Commit gate**

  Staged set: every modified `src/` and `tests/` file, the 19
  `src/tools/plugins/tool_*.cpp`, `src/tools/tool_abi.h`,
  `src/tools/tool_manager.{h,cpp}`, `CMakeLists.txt`,
  `tests/CMakeLists.txt`, `AGENTS.md`, **and the 19 rebuilt
  `tools/lib/libtool_*.so`** (AGENTS.md: the tracked binaries are build
  artifacts and must ship with their sources).

---

### Task 3: Verification — the gate, the live battery, and the measurement

**Files:** none (verification only)

**Interfaces:**
- Consumes: everything above.
- Produces: the evidence that the tree has one JSON library and that the
  swap is behavior-preserving, plus the measured CPU effect.

- [ ] **Step 1: The clean gate**

  Run: `cmake -G Ninja -B build-fix && cmake --build build-fix --clean-first --target tests && cmake --build build-fix && ctest --test-dir build-fix --output-on-failure`
  Expected: all pass.

- [ ] **Step 2: The live battery (behavior-preserving)**

  Run the fake-server rig in `nativetool` mode and in the current manual
  mode with an isolated `db_path`; drive one prompt that emits a tool
  call. Verify the tool row, the result row, and the final prose — the
  current (pre-unification) behavior must be unchanged by the library
  swap. The transport plan re-runs this battery after the shape change.

- [ ] **Step 3: Re-measure the flood run**

  Run: `bash /tmp/opencode/perf/measure_threads.sh` (isolated DB + port;
  the operator's live agent and fake servers are untouched).
  Expected, against the design §4.4 projection:
  - worker CPU **below** 8.22 s (the projection: ~7.15 s);
  - `req_serialize` below 1.31 s (projection ~0.60 s);
  - `sse_feed` below 0.70 s (projection ~0.35 s).
  Record the actual numbers in the plan's verification notes — **a
  projection that does not materialize is a finding, not a failure to
  hide**: report it and investigate.

- [ ] **Step 4: Re-run the in-situ SSE A/B**

  Run: rebuild and run `/tmp/opencode/perf/sse_ab.cpp` against the
  converted adapter with `/tmp/opencode/perf/real_sse.txt`.
  Expected: the RapidJSON side is now the **production** side; the
  outputs still match the captured wire bytes byte-for-byte.

- [ ] **Step 5: Update the durable notes**

  `plans/reference-notes/` gains (or extends) a note recording the
  migration's measured before/after, the vendored RapidJSON version, and
  the bridge-vs-native finding (design §4.3) — the portable lesson for
  the next JSON decision.

- [ ] **Step 6: Commit gate**

  None — verification only. Report the evidence in the session.
