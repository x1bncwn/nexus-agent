# MCP Bridge — Stage 1 (Outbound stdio MCP server) — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `nexus-agent --mcp-serve` exposes the dlopen'd tool plugins as a stdio MCP server (initialize / tools/list / tools/call).

**Architecture:** New `src/mcp/mcp_server.{h,cpp}` module (pure jsoncpp + existing `nexus::ToolManager`), an early `--mcp-serve` branch in `main.cpp` before any TUI construction, config-driven curated tool surface. Serial request loop; JobRegistry pumped at request boundaries; no DB, no LLM client.

**Tech Stack:** C++17, jsoncpp, existing dlopen plugin path (`tools/tools.json` + `tools/lib/*.so`). No new dependencies.

**Spec:** `plans/2026-09-30-mcp-bridge-stage1-design.md` (approved 2026-09-30). The plan argues from the spec — read both.

**Reference shapes (validated against a real MCP client** — the leaked Claude Code source at `~/claude/claude-code`: `mcp-server/src/server.ts` (server side) and `src/services/mcp/client.ts` (client side)): tools/list entries are `{name, description, inputSchema}` — `annotations` is optional and safely ignored when absent (our `admin_only` is vestigial; do NOT map it). tools/call result is `{content: [{type:"text", text}], isError}`; a real client throws on `isError:true` using the first content block's text. Clients wait essentially indefinitely on tools/call (default ~27.8h timeout) — our 60s shell cap + background-job poll pattern is the right shape. Client stdio config pipes stderr away: stdout must carry ONLY protocol ndjson.

## Global Constraints

- C++17, 2-space indent, `NEXUS_*_H` include guards, Google-ish naming, heavy contract comments (repo norm).
- New dependency: NONE. jsoncpp + existing sources only.
- Transport: newline-delimited JSON-RPC 2.0 over stdio. Serial: one request at a time, strictly in order.
- stdout carries ONLY protocol responses (one JSON object per line, `\n`-terminated). Everything else goes to the per-run log (`Logger`).
- `isError: true` iff ToolManager's returned string starts with `"Error:"` (the model-facing failure convention, tool_manager.cpp:267-306).
- Serve mode constructs NO SQLite, NO LlamaClient, NO ContextManager. `session` injected = fixed `"mcp"`.
- shell plugin stays argv-only fork/execvp — do not regress.
- Every binary that dlopens the plugins needs exported host symbols: `set_target_properties(... PROPERTIES ENABLE_EXPORTS ON)` + `target_link_options(... PRIVATE "-rdynamic")` (root CMakeLists does this for `nexus-agent` at :102-103; `test_subagent` does it in tests/CMakeLists.txt:165).
- Clean-build gate before every commit: `rm -rf build && cmake -B build -G Ninja && cmake --build build --target tests && ctest --test-dir build` — all green or no commit.
- Known MCP protocol versions: `{"2025-06-18", "2025-03-26", "2024-11-05"}`; unknown → respond `"2025-06-18"`.
- Curated default surface (13): `read_file, write_file, edit_file, glob, grep, web_fetch, web_search, shell, think, todo, job_output, job_list, job_kill`.
- `mcp.expose` config key REPLACES the default when present (non-empty array of names); unknown names dropped with a per-run log warning, not fatal.
- Repo paths: tests register via `add_executable(<t> EXCLUDE_FROM_ALL ...)` + `add_test`; tests use `NEXUS_SOURCE_DIR` define; plugin `.so` targets must exist first via `add_dependencies`.

## Review Focus

Failure modes the spec implies but no happy-path test exercises — each pinned to its owning task:

1. **tools/call before initialize** — a client that skips the handshake gets JSON-RPC `-32002` (Server not initialized), and the loop survives. Test in Task 3.
2. **Oversized single line** — a >1 MiB line must not balloon memory: read cap `kMaxLineBytes = 1 << 20`; over-cap lines are drained and answered `-32600` like any malformed line. Test in Task 4 (the cap lives in `run()`, not `handleLine`).
3. **Immediate EOF / empty stdin** — the serve loop exits 0 with no output. Test in Task 4 (`run()` on an empty `std::istringstream`).
4. **Notification with no `id`** (e.g. `notifications/cancelled`, unknown notifications) — never answered; produces no output line. Test in Task 3.
5. **tools/call with missing or non-object `arguments`** — treated as `{}`; flows into schema validation → `"Error:"` → `isError: true` (no crash). Test in Task 3.

---

### Task 1: McpServer core — framing, initialize handshake, tools/list

**Files:**
- Create: `src/mcp/mcp_server.h`, `src/mcp/mcp_server.cpp`
- Modify: `src/tools/tool_manager.h` (add one public accessor)
- Test: `tests/test_mcp_server.cpp`; Modify: `tests/CMakeLists.txt`

**Interfaces (produces — later tasks depend on these exactly):**

```cpp
// src/mcp/mcp_server.h   (guard NEXUS_MCP_SERVER_H, namespace mcp)
class McpServer {
 public:
  // Curated default surface (13 names, spec-pinned; sorted alphabetically).
  static const std::vector<std::string>& defaultExpose();
  // tm must already be loaded (loadFromFile) and state-pushed. exposeList
  // REPLACES the default when non-empty; unknown names dropped + logged.
  McpServer(std::shared_ptr<nexus::ToolManager> tm,
            const std::vector<std::string>& exposeList);
  // Handle one ndjson line. Returns the response object (serialized,
  // WITHOUT trailing newline) or std::nullopt for notifications/malformed
  // notifications. Pure function of (line, state); no I/O — the run loop
  // (Task 4) owns stdin/stdout. Thread-safety: single-threaded only.
  std::optional<std::string> handleLine(const std::string& line);
  bool initialized() const;
  // Protocol edge cases live here too (Task 3 extends, same signature).
 private:
  std::shared_ptr<nexus::ToolManager> tm_;
  std::vector<std::string> exposed_;  // effective surface, sorted
  bool initialized_ = false;
};
```

- `src/tools/tool_manager.h` — add public: `std::vector<std::string> toolNames() const;` (sorted keys of `tools_`; implement in tool_manager.cpp, 4 lines). `getTool(name)` already returns `const ToolDefinition*` with `.parameters` (the inputSchema).

**Response shapes (exact, client-validated):**
- `initialize` success: `{"jsonrpc":"2.0","id":<echo>,"result":{"protocolVersion":<negotiated>,"capabilities":{"tools":{}},"serverInfo":{"name":"nexus-agent","version":"dev"}}}`
- `tools/list`: `{"jsonrpc":"2.0","id":<echo>,"result":{"tools":[{"name":"<n>","description":"<d>","inputSchema":<parameters verbatim>}, ...]}}` — only names in the effective surface; `id` echoed verbatim (string or number, preserve type).

- [ ] **Step 1: Write the failing test** — `tests/test_mcp_server.cpp`, plain `main()` + asserts (repo test style; no framework):

```cpp
// helper: feed one line, parse the returned JSON with Json::CharReader.
// 1. initialize with protocolVersion "2025-03-26" → result.protocolVersion == "2025-03-26"
// 2. initialize with protocolVersion "1999-01-01" → result.protocolVersion == "2025-06-18"
// 3. initialized() == true after initialize
// 4. notifications/initialized line (no id) → handleLine returns nullopt, no throw
// 5. tools/list (default expose) → 13 tools; names sorted; every entry has
//    inputSchema.isObject() and inputSchema["properties"].isObject();
//    "shell" present, "ask_user" absent, "subagent" absent
// 6. tools/list with id as STRING ("abc") → response id == "abc" (string type preserved)
// 7. ping → result == {}
```

Load the ToolManager exactly like `tests/test_tools.cpp:41-47`: lib dir from `NEXUS_SOURCE_DIR "/tools/lib"` when it exists, manifest `NEXUS_SOURCE_DIR "/tools/tools.json"`, then `pushStateToPlugins()`.

- [ ] **Step 2: Wire the test executable** — in `tests/CMakeLists.txt`, mirror the `test_subagent` treatment (tests/CMakeLists.txt:146-165):

```cmake
add_executable(test_mcp_server EXCLUDE_FROM_ALL test_mcp_server.cpp
  ../src/mcp/mcp_server.cpp
  ../src/tools/tool_manager.cpp
  ../src/tools/job_registry.cpp
  ../src/tools/skill_manager.cpp
  ../src/core/tool_validator.cpp)
add_dependencies(test_mcp_server tool_read_file tool_glob tool_grep
  tool_shell tool_think tool_todo)
target_include_directories(test_mcp_server PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(test_mcp_server PRIVATE
  NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_mcp_server PRIVATE jsoncpp_lib SQLite::SQLite3 CURL::libcurl)
set_target_properties(test_mcp_server PROPERTIES ENABLE_EXPORTS ON)
target_link_options(test_mcp_server PRIVATE "-rdynamic")
if(HAVE_VALIJSON)
  target_compile_definitions(test_mcp_server PRIVATE HAVE_VALIJSON)
endif()
add_test(NAME mcp_server COMMAND test_mcp_server)
```

(ToolManager pulls `core/tool_validator.h`; job_registry + skill_manager are seeded in Task 4 but linked from the start so the TU set never churns.)

- [ ] **Step 3: Run to verify it fails** — `cmake --build build --target test_mcp_server && ./build/test_mcp_server` → FAIL: missing `src/mcp/mcp_server.h`.

- [ ] **Step 4: Implement** `src/mcp/mcp_server.{h,cpp}` + the `toolNames()` accessor. Handle: line → `Json::parse` (use `Json::CharReaderBuilder`); malformed → `{"jsonrpc":"2.0","id":null,"error":{"code":-32600,"message":"Invalid Request"}}`. No `id` member → treat as notification: `notifications/initialized` flips `initialized_`; anything else silently dropped. Method dispatch: `initialize`, `tools/list`, `ping` (Task 2 adds `tools/call`). Echo `id` verbatim by copying the `Json::Value`. Contract comment at top of the header: single-threaded, stdout is the caller's concern, state machine (uninitialized → initialized).

- [ ] **Step 5: Run to verify it passes** — build + run test_mcp_server → all asserts green.

- [ ] **Step 6: Commit** — `git add src/mcp/ src/tools/tool_manager.{h,cpp} tests/test_mcp_server.cpp tests/CMakeLists.txt` + `git commit -m "mcp: serve-mode protocol core (initialize/tools/list/ping)"`

### Task 2: tools/call dispatch + isError convention

**Files:**
- Modify: `src/mcp/mcp_server.cpp`
- Test: `tests/test_mcp_server.cpp`

**Interfaces:** consumes Task 1's `handleLine`; produces nothing new. Dispatch is internal.

- [ ] **Step 1: Write the failing test** — append to `tests/test_mcp_server.cpp` (server already initialized + tools listed):

```cpp
// 8. tools/call read_file {"path": <temp file with known contents>} →
//    result.content[0].type=="text", text contains the file contents;
//    isError == false. (Create the temp file under /tmp.)
// 9. tools/call read_file {"path": "/nonexistent-file-xyz"} → isError == true,
//    content[0].text starts with "Error:"
// 10. tools/call read_file {"bogus_key": 1} → isError == true (validation)
// 11. tools/call with unknown tool name "not_a_tool" → isError == true,
//     text contains "tool not loaded"
```

- [ ] **Step 2: Run to verify it fails** — build + run → asserts 8-11 FAIL (`tools/call` currently returns `-32601`).

- [ ] **Step 3: Implement** — `tools/call` handler: require `initialized_` (else `-32002 "Server not initialized"`); `params.name` string (missing → `-32602 Invalid params`); `params.arguments` object or absent → `Json::Value(Json::objectValue)`; pass through `tm_->executeTool(name, args)`; build result:

```cpp
// content[0].text = the raw tool-manager return string (it is already the
// JSON envelope OR "Error: ..."; do NOT re-serialize — copy verbatim).
// isError = result.rfind("Error:", 0) == 0
```

Serial by construction (single `handleLine` call at a time).

- [ ] **Step 4: Run to verify it passes** — build + run → green.

- [ ] **Step 5: Commit** — `git commit -m "mcp: tools/call dispatch with isError convention"`

### Task 3: Protocol edge cases

**Files:**
- Modify: `src/mcp/mcp_server.cpp`
- Test: `tests/test_mcp_server.cpp`

**Interfaces:** none new — extends `handleLine`. This task pins Review Focus items 1, 2, 4, 5.

- [ ] **Step 1: Write the failing tests:**

```cpp
// 12. tools/call BEFORE any initialize → error.code == -32002, loop state intact
//     (a subsequent initialize still succeeds)
// 13. unknown method "resources/list" (with id) → error.code == -32601
// 14. malformed line "{not json" → error.code == -32600, id == null
// 15. notification line without id and unknown method ("notifications/cancelled")
//     → nullopt, no output
// 16. tools/call with NO arguments member (read_file) → isError == true
//     (required "path" missing → validation "Error:"), NOT a JSON-RPC error
// 17. tools/call with arguments as a STRING ("\"foo\"") → same path as 16
```

- [ ] **Step 2: Run to verify they fail** (12, 15, 16/17 will fail; 13, 14 may already pass — keep the asserts regardless, they pin behavior).

- [ ] **Step 3: Implement** — uninitialized gate for `tools/list` and `tools/call` too (`-32002`); over-cap/oversized handled by the run loop (Task 4) but `handleLine` stays total: never throws, always returns a response or nullopt.

- [ ] **Step 4: Run to verify they pass.**

- [ ] **Step 5: Commit** — `git commit -m "mcp: JSON-RPC edge cases (-32002/-32600/-32601, notifications, argument coercion)"`

### Task 4: Jobs, lifecycle, and the run loop

**Files:**
- Modify: `src/mcp/mcp_server.{h,cpp}`
- Test: `tests/test_mcp_server.cpp`

**Interfaces (produces — Task 6 consumes):**

```cpp
// Seeded in the constructor: own JobRegistry + SkillManager.
//   tm_->setJobRegistry(jobs_); tm_->setSkillManager(skills_);
//   tm_->setSession("mcp"); tm_->pushStateToPlugins();
// (setContextManager is NOT called; ask/self-prompt/subagent runners NOT set.)
int run(std::istream& in, std::ostream& out);   // returns process exit code (0)
// Loop: while (std::getline(in, line)) { line > kMaxLineBytes (1<<20) → drain
//   the rest of that line, respond -32600; else pump jobs, handleLine,
//   if response → out << resp << '\n' and out.flush(). }
// EOF → jobs_->killAll() (blocking reap; JobRegistry dtor also does this),
// return 0.
// `stopRequested()` — checked at each loop boundary; SIGTERM handler (Task 6)
// sets it via setStopRequested(). NOTE (documented limitation): a blocked
// getline with no inbound data will not observe the flag; stdin EOF is the
// primary shutdown path, TERM is honored at the next request boundary.
```

- [ ] **Step 1: Write the failing test:**

```cpp
// 18. run() on an empty istringstream → returns 0, ostream stays empty
// 19. run() fed: initialize/initialized/tools/call shell {"command":"sleep",
//     "args":["0.3"],"background":true} → output lines contain a tools/call
//     result whose text parses as JSON with a job id (envelope field);
//     then tools/call job_output with that id → output contains the job row;
//     then job_kill → kill result. (shell schema: verify the exact arg names
//     from tools/tools.json — "command"/"args" as declared.)
// 20. after run() returns, no orphaned process: JobRegistry list is empty
//     (killAll ran — assert via a fresh job_list call pre-return OR keep a
//     handle: simplest is: spawn `sleep 30` background in test 19, let run()
//     hit EOF, assert the child pid is reaped: system("kill -0 <pid>") fails)
// 21. run() fed a >1MiB single line (2^20+1 chars of 'x', then a valid
//     initialize line) → first output line is -32600 with id null, second
//     is the initialize result — loop survives the oversized line
```

- [ ] **Step 2: Run to verify failure** — 18 passes trivially once `run` exists; 19-20 fail (no run loop yet).

- [ ] **Step 3: Implement** — constructor seeds registry/skills/session (`SkillManager()` is default-constructible, skill_manager.h:73); `run()` as specified. Keep `handleLine` pure — `run()` owns I/O + pumping (pump also AFTER each tools/call so a just-exited job's state is settled before the next request).

- [ ] **Step 4: Run to verify they pass** — including the no-orphan check.

- [ ] **Step 5: Commit** — `git commit -m "mcp: serve loop, job registry seeding + pump, clean shutdown"`

### Task 5: Config plumbing — mcp.expose

**Files:**
- Modify: `src/config.h` (add field), `src/config.cpp` (parse), `schemas/config.schema.json`, `config.example.json`
- Test: `tests/test_mcp_server.cpp`

**Interfaces (produces — Task 6 consumes):** `agent::Config::mcpExpose` — `std::vector<std::string>`, default empty (== curated defaults).

- [ ] **Step 1: Write the failing test** — in `tests/test_mcp_server.cpp` (does not need the server; plain config load):

```cpp
// 25. write a temp config.json (tmp path) with {"mcp":{"expose":["read_file","glob"]}}
//     → loadConfig → cfg.mcpExpose == ["read_file","glob"]
// 26. temp config with NO mcp key → mcpExpose empty
// 27. mcp with non-array expose (e.g. "expose": "x") → loadConfig returns
//     false (validation rejects; match the loader's existing strictness for
//     malformed keys — if the loader tolerates unknown shapes, assert the
//     documented behavior instead and keep it non-fatal: empty list + log)
// 28. McpServer with exposeList {"read_file"} → tools/list shows ONLY read_file
```

(Use the loadtest DB rule: no DB is opened by these paths; temp files under /tmp only.)

- [ ] **Step 2: Run to verify failure.**

- [ ] **Step 3: Implement** — `config.cpp` parse: if `mcp` object and `expose` array of strings → fill; schema: add under `properties` (draft-07 file, sibling of `theme` at schemas/config.schema.json:10-13):

```json
"mcp": {"type": "object", "properties": {"expose": {"type": "array",
  "items": {"type": "string"}}}}
```

`config.example.json`: add an `"mcp": {"expose": [...]}` block spelling the 13 defaults with the replace semantics documented in one line.

- [ ] **Step 4: Run to verify they pass** (full test_mcp_server suite).

- [ ] **Step 5: Commit** — `git commit -m "mcp: config surface control (mcp.expose replace semantics) + schema/example"`

### Task 6: --mcp-serve entry point, E2E, docs, gate

**Files:**
- Modify: `src/main.cpp`, root `CMakeLists.txt`, `AGENTS.md`
- Create: `scripts/loadtest/mcp_e2e.py`

**Interfaces:** consumes `mcp::McpServer`, `agent::Config::mcpExpose`, `nexus::ToolManager`.

- [ ] **Step 1: Write the E2E script** — `scripts/loadtest/mcp_e2e.py` (python3, no deps; spawn `./build/nexus-agent --mcp-serve` with `subprocess.Popen(stdin=PIPE, stdout=PIPE, stderr=DEVNULL)` from the repo root; write ndjson lines; read one line per request; assert):
  - initialize (2025-06-18) → capabilities.tools present
  - notifications/initialized → no output line (assert by immediately doing a tools/list next and reading its response)
  - tools/list → 13 tools, shell present
  - tools/call read_file on `plans/2026-09-30-mcp-bridge-stage1-design.md` → text contains "Outbound stdio MCP server"
  - close stdin → process exits 0 within 5s
  - exit non-zero on any assertion failure.

- [ ] **Step 2: Wire the binary.** Root `CMakeLists.txt`: add `src/mcp/mcp_server.cpp` to the `nexus-agent` target sources (it already has ENABLE_EXPORTS + -rdynamic, CMakeLists.txt:102-103). `src/main.cpp`: after the existing arg-parsing loop (the one that sets `configPath`/`configOverlay`, ends ~:317) and BEFORE any cpptui/App construction, insert:

```cpp
if (serveMode) {  // --mcp-serve parsed in the same loop style as --session
  signal(SIGINT, SIG_IGN);           // clients Ctrl-C their own process group
  agent::Config cfg;
  if (!agent::loadConfig(configPath, configOverlay, cfg)) return 1;
  auto tm = std::make_shared<nexus::ToolManager>();
  tm->loadFromFile(cfg.toolsConfigPath);
  mcp::McpServer server(tm, cfg.mcpExpose);
  signal(SIGTERM, /* handler setting server stop flag */);
  return server.run(std::cin, std::cout);
}
```

(Use the `server.setStopRequested()`-style hook this implies; keep the TUI path below untouched.)

- [ ] **Step 3: Run the E2E** — `python3 scripts/loadtest/mcp_e2e.py` → all assertions pass.

- [ ] **Step 4: AGENTS.md** — add to the code-organization tree: `src/mcp/ mcp_server.{h,cpp} — Stage-1 outbound stdio MCP server (--mcp-serve; curated surface via mcp.expose; serial loop; no DB)`; extend the security section with the serve-mode trust line (user-privilege tools, stdio trust boundary = the spawning client, no keys/DB on the serve path).

- [ ] **Step 5: Clean gate** — `rm -rf build && cmake -B build -G Ninja && cmake --build build --target tests && ctest --test-dir build` → 18/18 (17 existing + mcp_server).

- [ ] **Step 6: Commit** — `git commit -m "mcp: --mcp-serve entry point + E2E + docs (Stage 1 outbound complete)"`

## Post-plan notes

- Stage 2 (inbound: nexus-agent as MCP client, `mcp_servers` config) is a separate spec; reference: `~/claude/claude-code/src/services/mcp/client.ts` (config shape, `mcp__<server>__<tool>` naming, `normalizeNameForMCP`).
- Plan reviewed against spec sections: process mode (Task 6), protocol layer (Tasks 1-3), tool surface (Tasks 1, 5), state seeding (Tasks 1, 4), config (Task 5), testing (all), security (Task 6 + global constraints).
