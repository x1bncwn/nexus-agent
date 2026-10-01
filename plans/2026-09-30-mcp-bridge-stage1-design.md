# MCP Bridge — Stage 1 (Outbound stdio MCP server) — Design

Status: APPROVED design spec (2026-09-30). Roadmap Phase 4 entry.
Baseline: `df9983e` (tree clean, 17/17 gate green).

## Context

Roadmap `plans/2026-09-29-enhancement-roadmap.md` Phase 4 is a two-stage MCP
bridge. Stage 1 (this spec) exposes nexus-agent's dlopen'd tools AS a stdio
MCP server, so external MCP clients (Claude Desktop, opencode, other agents)
can drive nexus-agent tools with the standard protocol. Stage 2 (inbound —
nexus-agent as MCP client) is a separate later spec.

The 2026-09-30 stalled nexus-agent run attempted this phase but its plan and
skeleton never landed on disk; this spec is the authoritative restart.

## Goal

`nexus-agent --mcp-serve` speaks MCP over stdin/stdout: initialize handshake,
tools/list, tools/call. External clients get a curated, schema-validated tool
surface backed by the SAME dlopen plugin path the TUI uses (one manifest, one
validation path — zero drift).

## Non-goals (Stage 1)

- No inbound MCP client (external servers feeding nexus-agent) — Stage 2.
- No proxy to a live TUI instance (ask_user across processes) — later stage.
- No SQLite: serve mode opens no DB, touches no conversation state.
- No concurrent request execution: serial, one tools/call at a time.
- No notifications FROM server to client (job settle notices etc.); clients
  poll job state by calling the shell/job tools again.

## Process mode & lifecycle

- `main.cpp` gains an early `--mcp-serve` branch, parsed before any TUI
  construction. It loads config via the normal `loadConfig(path, overlayPath)`
  path, constructs `mcp::McpServer`, and runs its loop.
- The loop terminates on stdin EOF or SIGTERM; exit code 0. SIGINT ignored
  (clients often Ctrl-C the child's process group; EOF is the real close).
- Per-run log file as today (`nexus-agent-<epoch>.log`); stdout carries ONLY
  protocol ndjson (all other output — tool stderr tails, logs — stays out of
  stdout; the per-run log is the diagnostic channel).

## Protocol layer

- Transport: stdio, newline-delimited JSON-RPC 2.0 (MCP stdio transport —
  one JSON object per line; no LSP Content-Length framing).
- `initialize` → respond with protocolVersion: echo the client's version if
  it is in our known set (`"2025-06-18"`, `"2025-03-26"`, `"2024-11-05"`),
  else respond `"2025-06-18"`; capabilities: `{ tools: {} }`;
  serverInfo: `{ name: "nexus-agent", version: <app version> }`.
- `notifications/initialized` → notification, no response (accept, ignore).
- `tools/list` → `{ tools: [ { name, description, inputSchema } ] }` where
  inputSchema is the tool's `parameters` object from tools/tools.json verbatim
  (already JSON-Schema: properties, required, additionalProperties — the
  valijson schemas are the SAME objects MCP needs; verified 1:1).
- `tools/call` → execute via ToolManager; result is
  `{ content: [ { type: "text", text: <tool JSON envelope pretty-printed> } ],
     isError: bool }`. `isError=true` iff the ToolManager returned the
  model-facing failure convention — a result string starting with
  `"Error:"` (not-loaded, validation failure, exception — the three paths in
  tool_manager.cpp:267-306).
- `ping` → `{}`. Any other method → `-32601 Method not found`.
- Malformed JSON line → single-line parse: respond `-32600` with the request
  id null, keep the loop alive.
- Notifications (no `id`) never get responses; unknown notifications ignored.
- Serial execution: requests are handled strictly in order. A tools/call
  blocks until the tool returns (shell foreground cap 60s as in the TUI).

## Tool surface

Default curated set (13):
`read_file, write_file, edit_file, glob, grep, web_fetch, web_search, shell,
think, todo, job_output, job_list, job_kill`.

The job tools ARE in the default surface: background `shell` (background:true)
is core shell semantics, returns a job id immediately, and the job tools are
exactly how a client polls/controls those jobs (same pattern as the TUI's
gutter rows + settle notices, minus the notifications — clients poll).

Excluded by default (actor-coupled or session-scoped): `ask_user` (blocks on
TUI keystrokes — dead in headless), `self_prompt` (feeds OUR turn loop),
`skill` (nexus-session scoping), `subagent` (needs the LLM client + worker
actor), `remember` (needs ContextManager/DB).

- Config `mcp.expose: ["name", ...]` REPLACES the default set when present
  (absent key = defaults). Unknown names in the list are dropped with a
  per-run log warning, not fatal.
- `mcp.expose` naming `ask_user` → tool listed but every call returns
  `isError: true, "Error: ask_user unavailable in MCP serve mode"` (no ask
  handler is seeded; plugin's own null-handler guard reports it — verify the
  plugin's guard text in the plan and, if it derefs null, seed a handler that
  always errors).

## State seeding

- `McpServer` owns a `nexus::ToolManager` (fresh instance; dlopen path,
  `tools/tools.json` manifest, valijson validation when built with it).
- ABI setters populated:
  - `tool_set_job_registry` — own `nexus::JobRegistry`. Pumped at every
    request boundary (top of each request handling). Background shell
    returns its envelope (job id) immediately; the client polls via
    job_output. Owner-fence session = the injected session below.
  - `tool_set_skill_manager` — real `nexus::SkillManager` (read-only disk
    discovery; harmless, ready if `skill` is opted into later).
  - `tool_set_session("mcp")` — fixed session string (fences job
    ownership; the ToolManager injects `session` into args whose schema
    declares it, exactly as in the TUI host).
  - NOT seeded: `tool_set_context_manager` (only tool_remember consumes it —
    it is not in the default surface), `tool_set_ask_handler`,
    `tool_set_self_prompt_handler`, subagent runner.
- Shutdown kills live jobs (JobRegistry::killAll) before exit, same as the
  TUI's shutdown verb.

## Config

`config.json`:
```json
"mcp": { "expose": ["read_file", "glob", "grep"] }
```
- Key absent → curated default surface.
- `schemas/config.schema.json`: add `mcp` object with optional
  `expose: array of string`. `config.example.json`: document with the
  default set spelled out.
- No other knobs Stage 1 (no auth, no transport options — stdio trust
  boundary is the parent process that spawned us).

## Files

- `src/mcp/mcp_server.{h,cpp}` — protocol loop, framing, dispatch. Pure
  jsoncpp + the existing ToolManager. No curl, no TUI includes.
- `src/main.cpp` — `--mcp-serve` branch (~30 lines: parse, loadConfig,
  run, exit).
- `src/config.{h,cpp}` — carry `mcp.expose` into the Config struct.
- `schemas/config.schema.json`, `config.example.json`.
- Root `CMakeLists.txt`: add `src/mcp/mcp_server.cpp` to the binary.
- `tests/test_mcp_server.cpp` + `tests/CMakeLists.txt` wiring.
- `AGENTS.md`: one-paragraph MCP serve-mode note (code organization +
  security: user-privilege tools, argv-only shell, no DB).

## Testing

Unit (`tests/test_mcp_server.cpp`, in-memory seam — feed lines, read
responses; the server class takes a line-source/line-sink pair of std::
function so the loop is testable without real pipes):
1. Handshake: initialize → version echo/negotiation + capabilities shape.
2. notifications/initialized produces no output line.
3. tools/list: curated 13 only (with default config); inputSchema present
   and object-shaped.
4. tools/call happy path: real `read_file` .so via
   `NEXUS_SOURCE_DIR "/tools/lib"` + a temp file (the test_tools.cpp
   loadFromFile pattern).
5. tools/call validation failure → isError:true + Error: text.
6. Unknown method → -32601; malformed line → -32600, loop survives.
7. mcp.expose replacement semantics (config with expose list → only those
   tools in tools/list).
8. Background shell: shell(background:true) → envelope has job id;
   job_output returns ring output; jobs killed at shutdown.

E2E (scripted): spawn `./build/nexus-agent --mcp-serve`, pipe ndjson
(initialize/initialized/tools/list/tools/call read_file on this repo's
AGENTS.md), assert responses. Not a TUI change, so the tmux eyeball rule
does not apply; the clean-build gate (`rm -rf build && cmake -B build
-G Ninja && cmake --build build --target tests && ctest --test-dir build`)
still gates the commit.

## Security

- Tools run with the user's privileges, no sandbox — SAME trust posture as
  the TUI. The stdio trust boundary is whoever spawned the process; MCP
  clients are operator-installed. No new exposure beyond what the TUI
  already runs, but the surface is remote-drivable: `mcp.expose` exists so
  an operator can ship a read-only surface if they choose.
- shell stays argv-only fork/execvp (no system()/sh -c) — do not regress.
- Serve mode opens no DB and receives no API keys on any path it uses
  (LLM client never constructed).
