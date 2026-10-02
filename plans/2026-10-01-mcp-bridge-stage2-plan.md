# MCP Bridge — Stage 2 (Inbound stdio MCP client) — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `nexus-agent` connects to external stdio MCP servers from config `mcp_servers` at startup and registers their tools as `mcp__<server>__<tool>` virtuals the model can call through the normal tool path.

**Architecture:** New `src/mcp/mcp_client.{h,cpp}` (`McpClient` — one child process, ndjson JSON-RPC; `McpClientManager` — eager connectAll + registration). `ToolManager` gains a host-side `registerVirtualTool` path (virtuals feed catalog/validation/dispatch unchanged). Serial, poll()-bounded, NO new threads — spawn/handshake on the main thread at Agent startup, calls on the worker inside `executeTool`.

**Tech Stack:** C++17, jsoncpp, fork+execvp (argv-only), poll(). No new deps.

**Spec:** `plans/2026-10-01-mcp-bridge-stage2-design.md` (approved). The plan argues from the spec — read both.

## Global Constraints

- argv-only fork+execvp for server spawns — NEVER `system()`/`sh -c` (shell-plugin boundary). Child env = parent env minus `NEXUS_*`, overlaid with configured `env`.
- No new threads anywhere; McpClient is single-threaded-by-convention (all methods on the caller's thread; document in the header like JobRegistry's worker-thread-only note).
- `"Error: ..."` prefix = the model-facing failure convention on every client-side failure path.
- Operator-facing rows/logs use the RAW server name; normalization (`[^a-zA-Z0-9_-]` → `_`, server segment ≤ 64 chars) is internal to tool names only.
- Timeouts: connect 5000ms default; tools/call per-server `timeout_ms` default 60000. A timed-out call does NOT kill the child.
- Line cap 1 MiB on client reads (mirror of the Stage-1 server cap).
- Schema entry is load-bearing (`schemas/config.schema.json` root has `additionalProperties:false`).
- `mcp__` virtuals: duplicates rejected (false + WARN); shadowing a manifest or loaded plugin name rejected.
- Tests: plain `main()` + CHECK, EXCLUDE_FROM_ALL, wired into the `tests` aggregate target, `-rdynamic` + `ENABLE_EXPORTS` for binaries that dlopen plugins.
- Clean gate before every commit: `rm -rf build && cmake -B build -G Ninja && cmake --build build --target tests && ctest --test-dir build` — all green or no commit.

## Review Focus

Failure modes the spec implies but no happy-path test pins — each pinned to its owning task:

1. **Server emits a >1 MiB single line** — the client's read must cap (drain, no memory blowout); the request fails with `"Error:"`, the connection survives for the next call. Test in Task 2.
2. **Server responds with a different `id` than requested** — not treated as our response; the wait continues within budget, mismatched lines skipped+logged. Test in Task 2.
3. **Server interleaves notification lines with the response** (e.g. progress) — skipped, call still completes on the matching id. Test in Task 2.
4. **A virtual tool's dispatcher THROWS** — `executeTool` catches → `"Error: ..."` response, process survives. Test in Task 1.
5. **`mcp_servers` entry missing `command`** — rejected by the config schema at load (bad knobs never reach the manager). Test in Task 3.

---

### Task 1: ToolManager virtual tools

**Files:**
- Modify: `src/tools/tool_manager.{h,cpp}`
- Test: `tests/test_mcp_client.cpp` (created here; grows through Task 4); Modify: `tests/CMakeLists.txt`

**Interfaces (produces — Tasks 3 and 5 depend on these exactly):**

```cpp
// tool_manager.h
struct VirtualTool {
  std::string description;
  Json::Value parameters;   // JSON-Schema, model-facing
  std::function<std::string(const Json::Value&)> dispatcher;
};
// class ToolManager:
bool registerVirtualTool(const std::string& name,
                         const std::string& description,
                         const Json::Value& parameters,
                         std::function<std::string(const Json::Value&)> dispatcher);
// virtuals appear in getToolsJson() (same function-shape entries as plugins),
// executeTool() (validation via ToolValidator BEFORE dispatch, then
// dispatcher in try/catch), and isToolLoaded() returns true for them.
// isAdminOnly: false (not in tools_; virtuals have no admin concept).
```

- [ ] **Step 1: Write the failing test** — create `tests/test_mcp_client.cpp` (repo test style; CHECK macro as in test_mcp_server.cpp). Cases:
  1. `registerVirtualTool("virt_echo", "test", schema(object with required ["path"]), dispatcher echoing args["path"])` returns true; `getToolsJson()` contains it with the right parameters; `executeTool("virt_echo", {"path":"x"})` returns the dispatcher's echo.
  2. Duplicate name → false, second registration does not replace the first.
  3. Name shadowing a manifest plugin ("read_file") → false.
  4. Validation-before-dispatch: `executeTool("virt_echo", {"wrong":1})` → `"Error: ..."` and the dispatcher NEVER ran (a flag-capturing dispatcher proves it).
  5. Dispatcher throws `std::runtime_error` → `executeTool` → `"Error: ..."` containing the exception message, process alive (Review Focus 4).
  6. `isToolLoaded("virt_echo")` true; unknown name still false.

- [ ] **Step 2: Wire the test binary** — in `tests/CMakeLists.txt`, mirror `test_mcp_server`'s block (TU list: test_mcp_client.cpp + `../src/mcp/mcp_client.cpp` + `../src/tools/tool_manager.cpp` + `../src/tools/job_registry.cpp` + `../src/tools/skill_manager.cpp` + `../src/core/tool_validator.cpp` + `../src/config.cpp`; deps on plugin targets incl. `tool_read_file`; `-rdynamic`; NEXUS_SOURCE_DIR define; `add_test` + ADD `test_mcp_client` TO THE `tests` AGGREGATE — Stage-1 lesson, the gate enforces it).

- [ ] **Step 3: Run to verify it fails** — `cmake --build build --target test_mcp_client && ./build/tests/test_mcp_client` → compile FAIL: no `registerVirtualTool`.

- [ ] **Step 4: Implement** — `virtuals_` map in ToolManager; integrate the three paths (catalog append after `tools_` loop; `executeTool` falls through `loaded_` miss → `virtuals_` hit; `isToolLoaded` ORs the maps). Guard with the existing `mutex_`.

- [ ] **Step 5: Run to verify it passes.** Then clean gate + commit: `git commit -m "mcp: ToolManager virtual-tool registration path (host-side dispatch)"`.

### Task 2: McpClient — protocol against the Stage-1 fixture

**Files:**
- Create: `src/mcp/mcp_client.h`, `src/mcp/mcp_client.cpp`
- Test: `tests/test_mcp_client.cpp`; Modify: root `CMakeLists.txt` (add `src/mcp/mcp_client.cpp` to the app sources)

**Interfaces (produces — Tasks 3 and 5 depend on these exactly):**

```cpp
// namespace mcp. Single client == one child server process.
class McpClient {
 public:
  McpClient(std::string serverName, std::vector<std::string> argv,
            std::map<std::string, std::string> envOverrides,
            std::string workdir = "");
  ~McpClient();  // shutdown() if still connected
  bool connect(int connectTimeoutMs);      // spawn + initialize + initialized
  struct ToolDef { std::string name; std::string description;
                   Json::Value inputSchema; };
  std::vector<ToolDef> listTools(int timeoutMs);
  std::string callTool(const std::string& name, const Json::Value& args,
                       int timeoutMs);    // "Error: ..." on any failure
  bool alive() const;
  void shutdown();                        // stdin EOF, TERM, 2s KILL, reap
  const std::string& name() const;        // RAW server name (rows/logs)
  static std::string normalizeServerName(const std::string& raw);
};
```

- **Fixture (test helper):** spawn OUR Stage-1 server: write a temp config `{"tools_config_path": "<NEXUS_SOURCE_DIR>/tools/tools.json", "tools_lib_dir": "<NEXUS_SOURCE_DIR>/tools/lib", "mcp": {"expose": ["read_file"]}}`, argv = `{NEXUS_SOURCE_DIR "/build/nexus-agent", "--mcp-serve", "--config", <tempCfg>}` — CWD-independent (the serve mode takes --config). The temp config file is the overlay path problem: `--config X` sets overlay `X.local.json` — absent overlay is fine.
- **I/O mechanics (decided):** pipes via `pipe()`+`fork()`+`execvp` in the given workdir; write request line + flush; `poll()` loop on the read fd until the matching `id` arrives or the deadline; per-line parse; `kMaxLineBytes = 1 << 20` cap with drain. Serial: one request in flight (an int request-id counter).

- [ ] **Step 1: Write the failing tests** (append to test_mcp_client.cpp):
  7. connect(5000) → true; listTools(5000) → exactly [read_file] with object inputSchema (spec case 1).
  8. callTool("read_file", {"path": tempFile}, 10000) → contains the file body, no `"Error:"` prefix (case 2).
  9. Dead server: `shutdown()` then `callTool` → `"Error: ... not connected"`, `alive()` false (case 7 in spec).
  10. Timeout: a `sleep 300` "server" (reads nothing, never answers) → `callTool` returns `"Error: ... timed out"` within the budget, child NOT killed (case 8).
  11. Notification + garbage interleave: a python one-liner "server" that emits a progress notification line AND a non-JSON garbage line before its response → both skipped, callTool still returns the right payload (Review Focus 3 + failure semantic 6).
  12. Id-mismatch server: a python one-liner that answers with `id: 999` then, after another request, the correct id → first call times out with `"Error:"`, second call (fresh client) completes on matching id (Review Focus 2).
  13. Huge-line server: a python one-liner emitting a 2 MiB line then a valid response to the NEXT request → first call `"Error: ... exceeds 1 MiB"`; `alive()` true; next listTools succeeds (Review Focus 1).
  14. normalizeServerName: `"my-fs.x"` → `"my-fs_x"`; 70-char raw name → 64-char normalized segment.
  15. Connect-timeout: a `sleep 300` server → `connect(1000)` returns FALSE within budget (spawn fine, handshake never comes) — the client is shut down and usable=false.
  16. isError passthrough (spec failure semantic 5): a python one-liner answering tools/call with `isError:true` and text `"boom"` (no Error: prefix) → `callTool` returns text STARTING with `"Error:"` containing `"boom"`.
  17. Env scrub: set `NEXUS_TEST_MARKER=1` in the test process env, spawn a python one-liner server that answers initialize by echoing its environment keys → the echoed env contains NO key starting with `NEXUS` (spec: parent env minus NEXUS_*).

- [ ] **Step 2: Run to verify they fail** — compile FAIL: no `mcp/mcp_client.h`.

- [ ] **Step 3: Implement** per the interface block; python one-liner "servers" use `sys.executable` with `-c` inline scripts (they are TEST fixtures, not the shell tool — the argv-only rule binds nexus-agent's tool surface, not test scaffolding).

- [ ] **Step 4: Run to verify they pass** (fixture binary must exist: `cmake --build build` builds the app since Task 2 adds mcp_client.cpp to the app sources).

- [ ] **Step 5: Clean gate + commit** — `git commit -m "mcp: McpClient — stdio server protocol (handshake/list/call/timeouts/death)"`.

### Task 3: Config — mcp_servers + schema + env expansion

**Files:**
- Modify: `src/config.{h,cpp}`, `schemas/config.schema.json`, `config.example.json`
- Test: `tests/test_mcp_client.cpp`

**Interfaces (produces — Tasks 3 consumers and 5 depend on these exactly):**

```cpp
// config.h, namespace agent
struct McpServerConfig {
  std::string command;                     // REQUIRED
  std::vector<std::string> args;
  std::map<std::string, std::string> env;  // values ${VAR}-expanded at spawn
  bool enabled = true;
  std::vector<std::string> allow;          // empty = all tools
  int timeoutMs = 60000;
};
// Config gains: std::map<std::string, McpServerConfig> mcpServers;
// Free function (test-visible):
std::string expandEnvRefs(const std::string& in);  // ${VAR} from ::getenv,
                                                  // unset -> empty
```

- [ ] **Step 1: Write the failing tests:**
  23. Temp config with one full mcp_servers entry → parsed field-by-field (chdir NEXUS_SOURCE_DIR for schema-active validation, Stage-1 pattern).
  24. Missing `command` → `loadConfig` FALSE (Review Focus 5); wrong-typed `args` → FALSE.
  25. Defaults: absent enabled/allow/timeout_ms → true/empty/60000.
  26. `expandEnvRefs("a-${USER}-z")` contains the real `$USER`; `${NEXUS_DEFINITELY_UNSET_XYZ}` → empty string.
  27. Empty `mcp_servers: {}` → zero entries, config loads.

- [ ] **Step 2: Run to verify they fail.** **Step 3: Implement** (parse + schema entry: per-server object, `required: ["command"]`, `command` string, `args` array-of-string, `env` object of strings, `enabled` boolean, `allow` array-of-string, `timeout_ms` integer; example documents the filesystem server). **Step 4: Run to verify they pass.** **Step 5: Clean gate + commit** — `git commit -m "mcp: mcp_servers config + schema + ${VAR} env expansion"`.

### Task 4: McpClientManager — connectAll + registration

**Files:**
- Modify: `src/mcp/mcp_client.{h,cpp}` (manager class in the same files)
- Test: `tests/test_mcp_client.cpp`

**Interfaces (produces — Task 5 depends on these exactly):**

```cpp
// namespace mcp
struct ConnResult { std::string server; bool ok; int toolCount = 0;
                     std::string reason; };
class McpClientManager {
 public:
  // Eager, sequential, per-server bounded. On success registers every
  // allowlisted tool into tm as a virtual. Never throws.
  std::vector<ConnResult> connectAll(
      const std::map<std::string, agent::McpServerConfig>& servers,
      nexus::ToolManager* tm, int connectTimeoutMs, int defaultCallTimeoutMs);
  void shutdownAll();           // staged kill + reap every live child
  bool empty() const;
};
```

- [ ] **Step 1: Write the failing tests:**
  18. connectAll with one fixture server → one ConnResult ok=true, toolCount=1; `tm->getToolsJson()` contains `mcp__<normalized>__read_file`; `tm->executeTool` on it returns the file body through the bridge (END-TO-END through ToolManager).
  19. Allowlist: config `allow: ["glob"]` → read_file filtered out (0 tools registered, ConnResult ok=true toolCount=0).
  20. Failure row: command = `/nonexistent-binary-xyz` → ok=false with a reason, no crash, boot-equivalent continues (assert the returned vector, not a thrown).
  21. Collision: two fixture servers with the same raw name → second registration rejected (registerVirtualTool false), ConnResult notes the skips; first server's tools stay.
  22. shutdownAll → waitpid(-1, WNOHANG) == -1 (no orphans; test 20's Stage-1 pattern).

- [ ] **Step 2: Run to verify they fail** (no McpClientManager). **Step 3: Implement** — build each McpClient's envOverrides by applying `agent::expandEnvRefs` to every configured env VALUE at construction (the spec's "expanded at spawn"); registration closure captures the McpClient pointer owned by the manager's map — lifetime note in the header: shutdownAll() MUST outlive the ToolManager's virtuals; document that Agent destroys tools_ before the manager). **Step 4: Run to verify they pass.** **Step 5: Clean gate + commit** — `git commit -m "mcp: McpClientManager — eager connectAll, allowlist, virtual registration"`.

### Task 5: Agent wiring — boot connect, row flush, teardown

**Files:**
- Modify: `src/agent.{h,cpp}`
- Test: covered at app level (Task 6); unit seam: the flush helper

**Interfaces:** consumes Task 4 `McpClientManager::connectAll/shutdownAll`, Task 3 `Config::mcpServers`/`McpServerConfig`, Task 1 virtuals; produces the runtime wiring:

- Agent ctor, immediately after the plugin-load block (agent.cpp:~140): if `cfg_.mcpServers` non-empty → `mcpClientManager_ = make_unique<...>`; `mcpPendingRows_ = connectAll(cfg_.mcpServers, tools_.get(), 5000, 60000)`; log each row (INFO ok / WARN failed) via Logger with the RAW name.
- `setEventSink(sink)`: after installing the sink, flush `mcpPendingRows_` as `AgentEvent::Info` rows (`"MCP 'name': N tools"` / `"MCP 'name': reason — 0 tools"`), then clear the vector. (Sink is set after ctor in main.cpp — the rows wait in the vector.)
- Agent destructor: worker stop (existing) → THEN `mcpClientManager_->shutdownAll()` — AFTER the worker can no longer call dispatchers (destruction order documented: tools_ dies after the manager — the closures capture raw client pointers; a dispatcher call after shutdownAll would return `"Error: ... not connected"`, never UB, because clients keep their state until manager destruction).

- [ ] **Step 1: Build** (no unit test — the actor harness is too heavy; Task 6 proves it live). **Step 2: Clean gate (18/18 + mcp_client suite) + commit** — `git commit -m "mcp: agent boot wiring — connectAll, info rows, staged teardown"`.

### Task 6: Live E2E (mcpcall harness) + AGENTS.md + finish

**Files:**
- Modify: `scripts/loadtest/fake_sse_server.py` (MODE=mcpcall), AGENTS.md
- Create: `scripts/loadtest/mcp_client_e2e.py` (thin wrapper doc) — OR fold docs into the harness; decided: document the manual tmux procedure in the plan's step, no new file (YAGNI)
- Fixture config: `scripts/loadtest/config.mcp.json` (gitignored runtime DB concerns; committed — it's key-free like the loadtest config)

- [ ] **Step 1: Extend the fake server** — `MODE=mcpcall`: one envelope turn whose `tool_calls` entry is `mcp__fixture__read_file` with `{"path": <a known file under the loadtest dir>}`; after the tool result, a final envelope text `"done"`.
- [ ] **Step 2: Write the loadtest fixture config** — `scripts/loadtest/config.mcp.json`: points providers at the fake server, `mcp_servers: {"fixture": {command: "<repo>/build/nexus-agent", args: ["--mcp-serve", "--config", "<repo>/scripts/loadtest/config.mcpfixture.json"], timeout_ms: 10000}}` (absolute paths at write time is fine for a local harness; the doc notes it).
- [ ] **Step 3: Live tmux run** (the repo's live-test rule — this touches tool-result rendering): boot the app with the config, submit "go", capture the pane; ASSERT: an Info row `"MCP 'fixture': 1 tools"`, a gutter row `● mcp__fixture__read_file(...)`, and the `↳` result containing the file body. Eyeball, capture, THEN commit.
- [ ] **Step 4: AGENTS.md** — extend the `src/mcp/` tree entry (client + manager), amend the dlopen invariant line ("the .so path is the only path for COMPILED tools; registerVirtualTool is the host-side path for external MCP tools"), add the mcp_servers trust line to Security considerations.
- [ ] **Step 5: Full clean gate + e2e (both mcp_e2e.py runs) + commit** — `git commit -m "mcp: live mcpcall E2E + docs (Stage 2 inbound complete)"`.

## Post-plan notes

- Stage-1 deferred minors (owner fence, response-shape silence, UTF-8 sanitize, expose:[] semantics) remain deferred — Stage 2 does not touch them.
- Stage 3 (remote transports) is out of scope; this plan's McpClient isolates transport behind `connect/callTool`, the seam Stage 3 extends.
