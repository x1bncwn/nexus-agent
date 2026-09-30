# Enhancement Roadmap — 2026-09-29

Status: DRAFT. Baseline: HEAD `43fde1e` (background-jobs port #5) plus the
uncommitted arc (tool-plugin ABI rework, transport hardening, per-prompt key
rotation, subagent port, self_prompt). Tree verified 17/17 on the clean gate
this session (incl. double-forward fix, tests/CMake repair, self_prompt).

## Phase 0 — Land the arc (BLOCKING; split user-approved)

Clean-build gate first (`rm -rf build && cmake -B build -G Ninja && ...`),
then TWO commits:

- **Batch A — transport hardening:** `src/core/llama_client.{cpp,h}`
  (zombie-SSE guard, appdata watchdog, transient rotate/retry, stall-drain
  fix, inline re-arm), `api_key_rotator.{cpp,h}` (seeding ctor,
  advanceForNextRequest), `http_retry.*`, `provider.h`,
  `build_request_body.cpp`, `messagequeue.hpp`, `logger.hpp`,
  `context_manager.{cpp,h}`, `config.{h,cpp}` + `schemas/`,
  `scripts/loadtest/fake_sse_server.py` (LOG_REQ), `.gitignore`,
  `tests/test_api_key_rotator.cpp`, `tests/test_build_request_body.cpp`.
- **Batch B — plugin/feature rework:** everything else — `src/tools/`
  (tool_abi.h, schema_helpers.h, fs_walk.h, plugins/ 18 TUs, tools/
  manifests, subagent, tool_manager/job_registry/skill_manager moves),
  the monolith deletions (builtin_tools/native_tool/agent_tools),
  `agent.{cpp,h}` (trampolines, PromptRequest kinds), `main.cpp`,
  `nexus_tui.hpp`, root `CMakeLists.txt`, `tests/CMakeLists.txt` + remaining
  tests, `AGENTS.md`, `config.example.json`, `.gate.sh`.

## Phase 1 — Transport finish line

- **Live NIM smoke** of the three stacked guards E2E using the recorded
  stall/flood harness (stall@PORT → 60s → rotate → flood@PORT2 → envelope).
  Doubles as the #14 gauge live-verification session.
- **Sync-path consistency:** `generate()`/`generateRaw()` (compaction summary)
  should carry the same zombie/watchdog posture as the async engine — audit,
  align, or document why one-shot non-streaming is exempt.
- **429 pool-walk verification:** exhaustion of a provider's keys must walk to
  the next provider before the honest error envelope — covered by unit tests;
  verify once against live 429 behavior.

## Phase 2 — Reasoning + context polish

- **#14 close-out:** `peakWindowTokens` is monotonic in-tree (resets only at
  compaction / model switch / session switch); confirm on a real session and
  close the finding.
- **#15 close-out:** live header tint + braille animation landed with the
  opencode-format rework (AGENTS.md documents it); verify against the spec'd
  two-span split and close.
- **Reasoning titles:** confirm `∴ Thinking: <title>` surfaces when the
  provider emits segment titles; extend SSE fold if titles stream in a
  separate field.

## Phase 3 — Subagent depth & parallelism

- Parallel in-flight subagents (N concurrent, each a structured row set in
  the transcript; today the port is one-shot sequential).
- Per-child tool-budget reporting: tokens in/out per subagent surfaced in the
  `↳ result` preview.
- Depth gating already exists (KV `subagent.depth`, maxDepth 1 default) —
  add a config knob and a `/subagent` picker for saved child prompts.

## Phase 4 — MCP bridge (ecosystem play)

- **Outbound shim:** expose our dlopen plugins AS an MCP server (stdio), so
  other agents can drive nexus-agent tools. The ABI (tool_execute + JSON
  schema) maps almost 1:1 onto MCP tool semantics.
- **Inbound:** connect nexus-agent to external MCP servers, registering their
  tools through the existing ToolManager (tools.json-equivalent entries,
  schema-validated args, same gutter rows).
- Config: `mcp_servers` in config.json (name, command, env, allowlist).

## Phase 5 — Transcript deferred items (2026-09-14 redesign leftovers)

- Markdown **table** rendering (mini_highlight has diff/markdown; tables
  remain the gap).
- **Collapsed read/search grouping:** consecutive read_file/grep results
  under one header row with a count.
- **ctrl+o transcript-mode expansion** (full-screen review of the turn).

## Phase 6 — Plugin ecosystem hardening

- **Permissions:** config-gated ask-gate for destructive tools
  (edit_file/write_file/shell) routed through the existing ask_user handler —
  the ABI setter (tool_set_ask_handler) is already in place.
- **Telemetry:** per-tool call counts + durations into the usage KV; surface
  via `/tools`.
- **Hot-reload live-test:** reload() short-circuits on mtime; add an E2E
  rebuild-in-flight test using the existing `.so` rebuild flow.

## Phase 7 — Performance & sizing (as-needed)

- Reply-path re-render: apply the reasoning-path wrap-cache treatment
  (content_version_) if profiling shows O(n²) on long markdown replies.
- Startup: cold-start profile (config + catalog + DB open), target first
  paint <300ms.
- Token planning: optional real tokenizer for compaction estimates (today
  chars/4 with peak-based planning).

## Standing / queued (not phase-gated)

- **ClaudeX soft-keyboard wake:** investigate how `~/claude/ClaudeX` wakes
  the Android IME on tap (opencode deliberately does not). Suspect pty ioctl
  or focus-event signal; our tap-to-type refocus already works.
- **A1 key rotation (OPERATOR):** five live nvapi keys permanently in git
  history — rotate regardless; `git filter-repo` only if the repo is ever
  shared.
- **Handoff-note machinery:** haiku summarizer wiped the note twice this
  week; keep the manual-rewrite rule until stable.

## Priority order

P0 (commit) → P1/P2 (finish the resilience + polish arc) → P3/P4 (the next
feature leap: parallel subagents, MCP) → P5/P6 (transcript + ecosystem
polish) → P7 (as profiling demands).
