# nexus-agent

A single-binary, C++17 interactive LLM coding agent with a terminal UI (TUI).
It talks to OpenAI-compatible chat-completions endpoints, runs a tool-call
loop, streams replies over SSE, and persists conversation history in SQLite.

Its distinguishing property: it is **both an MCP client and an MCP server**
over the same tool manifest, sharing one validation path.

## Features

- **Tool calling, one shape** — native OpenAI tool calls by default; a
  schema carrier for providers that need it. Both carriers produce the same
  assistant message shape and the same addressed tool results.
- **21 dlopen'd tool plugins** — `shell` (argv-only exec, background jobs),
  `read_file`, `write_file`, `edit_file`, `patch` (batch edits in one call),
  `glob`, `grep`, `todo`, `think`, `history` (read back the session's typed
  event log), `web_search`, `web_fetch`, `skill`, `job_output`, `job_list`,
  `job_kill`, `subagent`, `subagent_status`, `ask_user`, `remember`,
  `self_prompt`.
- **Memory system** — a content-addressed record store with revision chains,
  an LSH-sketch similarity index, a background distiller that turns finished
  turns into durable facts, scheduled condensation, and hash-committed seed
  snapshots handed to subagent children.
- **Background jobs** — `shell` with `background:true` runs detached; a
  settle notice steers the live turn (or surfaces as the next one).
- **Subagents** — parallel waves of child agents with reduced tool sets,
  depth-gated, with a live status surface.
- **Context management** — token-budgeted compaction (opencode-shaped),
  cached checkpoint summaries, and a measured-baseline context gauge.
- **MCP both ways** — `--mcp-serve` exposes a curated tool surface over
  stdio JSON-RPC; `mcp_servers` connects to external MCP servers whose tools
  register as virtuals.
- **Streaming TUI** — live thinking/reply deltas, child lanes, click-to-
  expand results, themes, session picker, skills catalog.

## Requirements

- A C++17 compiler, CMake >= 3.16
- System libraries: libcurl, OpenSSL, SQLite3
- Optional: valijson (enables JSON-Schema validation of tool arguments)
- Vendored in-tree (no download): RapidJSON (the only JSON library) and a
  renamed cpp-tui fork (`third_party/`).

## Build

```sh
cmake -B build -G Ninja
cmake --build build                          # the nexus-agent binary
cmake --build build --target tests           # the unit-test binaries
ctest --test-dir build                       # run all tests (offline)
```

The clean-build gate before any commit:

```sh
cmake --build build --clean-first --target tests && \
cmake --build build && \
ctest --test-dir build
```

## Configure

`config.json` is the main config — see [`config.example.json`](config.example.json)
and [`schemas/config.schema.json`](schemas/config.schema.json). A local
overlay (e.g. `config.local.json`, gitignored) is applied on top; **live API
keys go in the overlay — the committed files stay key-free.**

The inference block carries the provider pool (rotation, per-provider
compat knobs, role-reserved endpoints for the distiller), sampling knobs,
streaming, and the memory/compaction knobs. Tools load from
`tools/tools.json` (the manifest) + `tools/lib` (the plugin binaries).

## Run

```sh
./build/nexus-agent                     # a fresh session
./build/nexus-agent --resume            # the most-recent session (-c works too)
./build/nexus-agent --session NAME      # open (or create) a named session
./build/nexus-agent --config PATH       # an alternate base config
./build/nexus-agent --mcp-serve         # headless: serve tools over stdio MCP
```

Sessions live in the SQLite DB (`db_path`, default `nexus-agent.db`); every
run writes its own `nexus-agent-<epoch>.log`.

## MCP

- **Serve (Stage 1):** `--mcp-serve` speaks ndjson JSON-RPC 2.0 on stdio and
  exposes the same dlopen plugin path as the TUI. `mcp.expose` in the config
  curates the surface (a read-only subset is the safe posture for
  untrusted consumers — the exposed tools run with the operator's
  privileges, no sandbox).
- **Client (Stage 2):** `mcp_servers` in the config connects to external
  MCP servers at startup; their tools register as `mcp__<server>__<tool>`
  virtuals, schema-vetted (regex `pattern` keywords stripped).

## Documentation

There is no sprawling doc tree on purpose. The authoritative documentation
lives in **comments at the top of the headers** (`src/agent.h`,
`src/core/llama_client.h`, `src/core/provider.h`, …) and in
[`AGENTS.md`](AGENTS.md) — the contracts, conventions, and hard-won rules
the code follows. `plans/` holds the design and execution documents,
`prompts/` the system prompts, and `docs/` the architecture analyses.

## License

See the repository for licensing details of the vendored dependencies
(RapidJSON: MIT; the cpp-tui fork follows its upstream).