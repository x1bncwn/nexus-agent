# MCP Bridge — Stage 2 (Inbound stdio MCP client) — Design

Status: APPROVED design spec (2026-10-01). Roadmap Phase 4, second stage.
Baseline: master @ 8b8a094 (Stage 1 outbound shipped; 18/18 gate green).
Stage 1 spec: plans/2026-09-30-mcp-bridge-stage1-design.md.

## Context

Stage 1 made nexus-agent a stdio MCP SERVER. Stage 2 completes the bridge's
ecosystem direction: nexus-agent as an MCP CLIENT — spawning external MCP
servers listed in config, fetching their tools, and registering those tools
so the model can call them like any native tool (schema-validated, same
gutter rows, same catalog). Reference shapes validated against the leaked
Claude Code source (`~/claude/claude-code/src/services/mcp/`: client.ts,
config.ts, normalization.ts) and by our own Stage-1 implementation.

## Goal

With `mcp_servers` configured, `nexus-agent` at startup connects to every
enabled external stdio MCP server, merges each server's tools into the
model-facing catalog under `mcp__<server>__<tool>` names, and dispatches
`tools/call` for those names to the owning server. One config, one catalog,
one dispatch path.

## Non-goals (Stage 2)

- No remote transports (sse/http, OAuth) — Stage 3.
- No server->client notifications, roots, or elicitation: strictly
  client-initiated request/response; unsolicited lines are drained+logged.
- No auto-restart of dead servers; no `/mcp` command; no hot reload of
  `mcp_servers` (config read at boot, app restart applies changes).
- No chaining: Stage-1 serve mode does NOT expose `mcp__` virtual tools
  (its surface filter stays plugin-only) — one hop.
- No new threads anywhere (actor rule).

## Components

### McpClient (src/mcp/mcp_client.{h,cpp})

One server connection. Contract:

- **Spawn:** fork+execvp with an argv array ONLY — never `system()`/`sh -c`
  (the shell-plugin security boundary; do not regress). argv[0]=command,
  then args. Child env = parent env minus `NEXUS_*` entries, overlaid with
  the configured `env` map (npx-based servers need PATH/HOME — inherit).
  Child stderr is drained (capped, ~64KiB) into the per-run log.
- **Framing:** ndjson JSON-RPC 2.0 on the child's stdin/stdout — the
  mirror of our Stage-1 server framing. Responses matched by `id`;
  notification/unsolicited lines are skipped + logged (no state changes).
- **Handshake:** `initialize` with the newest protocol version we know
  (2025-06-18), capabilities `{}`; accept the server's negotiated version
  whatever it is (we only use core methods); send `notifications/initialized`.
- **Serial per client:** one request in flight at a time; `poll()`-bounded
  waits; NO internal threads. Calls run on the caller's thread (worker,
  inside executeTool dispatch, or main at startup).
- **API:**
  - `bool connect()` — spawn + handshake + `notifications/initialized`.
  - `std::vector<ToolDef> listTools()` — from tools/list; ToolDef =
    {name, description, inputSchema(Json::Value)}.
  - `std::string callTool(name, args)` — tools/call; returns the first
    text content block's text, or `"Error: <reason>"`. isError:true in the
    server's response maps to the Error: convention (model-facing failure).
  - `bool alive()` — child not EOF'd/reaped.
  - `void shutdown()` — stdin EOF, then TERM with a bounded (2s) KILL
    grace + reap (JobRegistry's staged-kill discipline).
  - Timeouts: `connectTimeoutMs` (default 5000, from the manager) for
    spawn+handshake+list; `callTimeoutMs` (per-server config, default
    60000) per tools/call.

### McpClientManager (same files)

- Holds `std::map<std::string, std::unique_ptr<McpClient>>` keyed by the
  normalized server name.
- `connectAll(config, tm)` — for every `enabled` server: connect (bounded
  by connectTimeoutMs) → on failure: Info row `"MCP server '<n>': <reason>
  — 0 tools"` where `<n>` is the RAW config key (operator-facing rows and
  logs always use the raw name; normalization is internal to tool names),
  skip (NEVER fatal, never blocks boot past the per-server cap). On success: listTools, filter by the `allow` list (empty = all;
  match on the RAW tool name before prefixing), normalize, register.
- **Registration:** each tool becomes a ToolManager virtual:
  name `mcp__<normalizedServer>__<tool>`, description = server
  description prefixed `"MCP server '<server>': " + tool description`,
  parameters = the server's inputSchema verbatim, dispatcher = closure
  capturing the owning McpClient → `callTool(rawName, args)`.
  Name collisions across servers: first-wins + WARN log.
- `std::string normalized name`: `[^a-zA-Z0-9_-]` → `_` (Claude Code's
  normalizeNameForMCP), server segment truncated to 64 chars.
- `shutdownAll()` in the Agent destructor (main thread, after worker stop).
- **Ownership/lifetime:** clients are spawned and registered on the MAIN
  thread during Agent startup BEFORE the worker spawns — no cross-thread
  races at boot; the only later interaction is the worker calling the
  dispatcher closures (each closure touches exactly its own client,
  serially). McpClient methods are single-threaded-by-convention (document
  in the header contract, mirroring JobRegistry's worker-thread-only note).

### ToolManager virtual tools (src/tools/tool_manager.{h,cpp})

- `bool registerVirtualTool(const std::string& name,
    const std::string& description, const Json::Value& parameters,
    std::function<std::string(const Json::Value&)> dispatcher)` —
  stores in `virtuals_` (map<string, VirtualTool>); rejects duplicate
  names (false + WARN). Virtual names must not shadow plugin names
  (reject if loaded_ or tools_ has it).
- `getToolsJson` appends virtual entries (same {type:function, function:
  {name,description,parameters}} shape — the model's catalog is one list).
- `executeTool`: `loaded_` miss → virtual hit → validate args against the
  virtual's parameters via the existing ToolValidator (same "Error:"
  convention) → dispatcher(args) in a try/catch (exceptions → "Error: ...").
- `isToolLoaded`: virtuals count as loaded (Stage-1 surface filter honest
  by construction — though Stage 1 does not expose them by default).
- **Invariant amendment (AGENTS.md):** "dlopen is the only path" becomes
  "dlopen is the only path for COMPILED tools; `registerVirtualTool` is
  the host-side path for external (MCP) tools — no third path may appear."

### Config (src/config.{h,cpp}, schemas/config.schema.json, config.example.json)

```json
"mcp_servers": {
  "example-fs": {
    "command": "npx",
    "args": ["-y", "@modelcontextprotocol/server-filesystem", "/home"],
    "env": { "KEY": "value" },
    "enabled": true,
    "allow": [],
    "timeout_ms": 60000
  }
}
```

- `agent::McpServerConfig {command, args, env(map), enabled=true,
  allow(vector, empty=all), timeout_ms=60000}`;
  `std::map<std::string, McpServerConfig> mcpServers` in agent::Config.
- Schema entry under root properties (load-bearing — root has
  `additionalProperties:false`): object with per-server objects; required:
  `command`; strings/array-of-string for the rest.
- `env` values may reference `${VAR}` from the parent env (expanded at
  spawn; unset expands to empty — Claude Code's envExpansion behavior).

### Agent wiring (src/agent.{h,cpp})

- Startup (existing plugin-load point, main thread): construct the manager
  from `cfg.mcpServers`, `connectAll(cfg, tm)`, emit one Info row per
  server: `"MCP '<name>': N tools"` / `"... : <reason> — 0 tools"`.
- Shutdown: worker stop first (existing), then `shutdownAll()` on main.

## Failure semantics (pinned)

1. Spawn failure (missing binary) → Info row, no tools, app boots.
2. Handshake/list timeout (>5s) → same; partial connections are shut down.
3. Child dies mid-session → next call: `"Error: MCP server '<n>' is not
   connected"`; first detection also logs one WARN to the per-run log.
   No restart, no retry (Stage 2).
4. tools/call timeout → `"Error: MCP call timed out after <ms>ms"`; the
   child is NOT killed (one slow tool must not take the server down —
   matches serial-shell semantics).
5. isError:true from the server → text passed through with the Error:
   prefix ADDED if absent (isError convention on our side of the bridge).
6. Malformed/unsolicited server lines → skipped, logged, connection stays.

## Security

- argv-only execvp, never a shell string — same boundary as the shell tool.
- Operator-configured servers run with the user's privileges; the stdio
  trust boundary is the config file (operator-authored). `allow` gates
  which tools reach the model; `enabled:false` disables a server wholesale.
- No keys, no DB writes on this path. Child stderr never reaches stdout of
  serve mode (Stage-2 runs in the TUI process; stderr goes to the log).

## Testing

`tests/test_mcp_client.cpp` — the fixture is OUR OWN Stage-1 server:
spawn `nexus-agent --mcp-serve` (config: `mcp.expose: ["read_file"]`,
run from a temp dir with a minimal config + tools paths) as the "external"
server. Self-hosting: zero external dependencies, and it exercises both
sides of the bridge every run.

Pinned cases:
1. connect + handshake + listTools → exactly [read_file], schema object.
2. callTool read_file on a temp file → contents present, no Error: prefix.
3. Allowlist: `allow: ["glob"]` → read_file filtered out, 0 tools.
4. Name mapping + normalization: server key "my-fs.x" → tool name prefix
   `mcp__my-fs_x__`; catalog via getToolsJson contains the prefixed name.
5. Registration: registerVirtualTool duplicates rejected; shadowing a
   plugin name rejected.
6. Dispatch through ToolManager: executeTool on the virtual name hits the
   dispatcher; validation failure (missing required arg) → "Error:" BEFORE
   the dispatcher runs.
7. Dead server: kill the child → callTool → "Error: MCP server ... not
   connected"; alive() false.
8. callTool timeout: server that never responds (a `sleep` "server" — a
   process that reads but never answers) → timed-out Error within budget.
9. Manager failure row: config pointing at a nonexistent command → 0 tools,
   no crash (assert via connectAll return/Info sink capture).
10. shutdownAll: no orphaned fixture processes after the test (waitpid
    parity with Stage-1 test 20).

E2E (app-level, the unit suite does not cover it): the fake_sse_server
toolcall harness gains an `mcpcall` mode — the fake LLM emits one envelope
whose tool_calls entry invokes `mcp__<fixture>__read_file` on a known temp
file. Boot the REAL app (tmux, loadtest config + a minimal mcp_servers
entry pointing at the Stage-1 serve binary), submit a prompt, eyeball the
gutter row + the tool result containing the file body. This rides the
existing live-test rule (any tool-result rendering change gets a tmux
pass), so it doubles as the visual check.

## Files

- Create: `src/mcp/mcp_client.{h,cpp}`, `tests/test_mcp_client.cpp`,
  `scripts/loadtest/mcp_client_e2e.py` (thin).
- Modify: `src/tools/tool_manager.{h,cpp}` (virtuals), `src/config.{h,cpp}`
  + `schemas/config.schema.json` + `config.example.json` (mcp_servers),
  `src/agent.{h,cpp}` (startup/shutdown wiring), root `CMakeLists.txt`
  (sources + test target), `tests/CMakeLists.txt` (wire + aggregate),
  `AGENTS.md` (component entry + invariant amendment + security line).

## Roadmap note

Closes Phase 4's inbound half. Remaining Phase 4 follow-ups (deferred):
remote transports, notifications, `/mcp` command, auto-restart, hot config.
