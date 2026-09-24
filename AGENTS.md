# AGENTS.md

Guidance for AI coding agents working in this repository.

## Project overview

**nexus-agent** is a single-binary, C++17 interactive LLM coding agent with a terminal UI (TUI). It talks to OpenAI-compatible chat-completions endpoints (the default config targets NVIDIA NIM), runs a manual tool-call loop, streams replies via SSE, and persists conversation history in SQLite.

There is no README or other top-level documentation. The authoritative documentation lives in **comments at the top of headers** (e.g. `src/agent.h`, `src/core/llama_client.h`, `src/core/provider.h`) — read those before changing anything.

## Technology stack

- **Language:** C++17 (CMake `CMAKE_CXX_STANDARD 17`), plus C for SQLite.
- **Build system:** CMake >= 3.16 (root `CMakeLists.txt`; tests in `tests/CMakeLists.txt`).
- **Dependencies (system):** libcurl, OpenSSL, jsoncpp, SQLite3 (`find_package` REQUIRED).
- **Optional dependency:** valijson — enables JSON-Schema validation of tool arguments and config via the `HAVE_VALIJSON` compile definition. The build works without it.
- **Vendored dependency:** `cpp-tui` (single-header TUI) lived at upstream pinned commit `9543ee3c...` and is now **vendored in-tree at `third_party/cpptui/`** (CMake builds it as an INTERFACE target, NO FetchContent — patches would be wiped otherwise). Local patches are logged in `third_party/cpptui/README`; keep that list current. Two exist so far: Paragraph/TextList span boundaries count CHARS not bytes (multibyte glyphs shift colors otherwise), and `StyledText::colored_italic`.

## Build and test commands

```sh
cmake -B build
cmake --build build                          # builds the nexus-agent binary
cmake --build build --target tests           # builds all unit tests (EXCLUDE_FROM_ALL)
ctest --test-dir build                       # runs all tests
```

Runtime configuration:

- `config.json` is the main config (see `config.example.json` and `schemas/config.schema.json`).
- A local **overlay file** (e.g. `config.local.json`, which is gitignored) is applied on top and is where live API keys go — the committed file must stay key-free. See `src/config.h` (`loadConfig(path, overlayPath, out)`).
- Runtime artifacts (`nexus-agent.db`, `*.db-wal`, `*.db-shm`, `nexus-agent.log`) are gitignored.

## Code organization

```
src/
  main.cpp                    TUI entry point (cpp-tui); PickerDialog, key routing
  agent.{h,cpp}               Orchestration core (actor; see below)
  config.{h,cpp}              config.json loader (agent::Config -> nexus::LlamaConfig)
  core/
    llama_client.{h,cpp}      LLM HTTP client: request loop, tool-call loop, SSE,
                              async curl-multi batch processor, usage counters
    provider.h                Per-endpoint config struct + provider-compat knobs
    build_request_body.*      Request JSON construction
    sse_adapter.*             Server-sent-events parsing (openai/nim/anthropic)
    tool_call_parse.h         Header-only parse gate for tool_calls entries
    context_manager.*         SQLite persistence: conversation_history + sessions
                              + agent_memory (KV) tables
    context_compaction.h      Header-only compaction planner
    tool_manager.*            Tool registry (getToolsJson / executeTool / getToolInstance)
    tool_validator.*          Optional valijson-backed arg validation
    api_key_rotator.*         Key/provider pool for 429 rotation
    http_retry.*              429/5xx retry + backoff policy
    llm_rate_limiter.*        Rate limiting
    messagequeue.hpp             concurrency:: MessageQueue (spawn/send/receive actor kit)
    agent_inbox.h             The single mailbox message type (AgentInboxMsg)
    prompt_request.h          PromptRequest struct
    job_registry.*            Background job runtime (dsh packages/jobs port):
                              <kind>-N ids, bounded output ring (256KiB live /
                              16KiB settled, lossy reads name the spill
                              files), owner-session fence, staged TERM→KILL,
                              settle-notice-as-user-message. WORKER-THREAD-
                              ONLY (actor rule); pumped at the top of every
                              processAsyncBatch iteration; the idle mailbox
                              wait parks on 150ms while jobs are live.
    skill_manager.*           Skill registry + SKILL.md parser (qt-irc-test port).
                              Discovery: ~/.config/nexus-agent/skills then
                              .nexus/skills (project last — wins collisions);
                              system prompt gets the name/description catalog
                              only, bodies load on demand via the `skill` tool
                              (deepseek two-phase; never bulk-inject bodies).
    logger.hpp, tool_logger.hpp
  tools/
    native_tool.h             NativeTool abstract base (compiled-in tools, no plugins)
    web_policy.{h,cpp}        Web fetch/search policy (deepseek-harness port):
                              URL validation (CURLU), public-IP/NAT64 gates,
                              resolver seam (injectable; system default),
                              same-origin redirect discipline, content-type/
                              charset decode (latin-1 widen; loud-fail else),
                              single-pass HTML→text, round-robin search merge.
    builtin_tools.cpp         shell (background:true -> JobRegistry via
                              setShellJobRegistry), read_file, write_file,
                              edit_file, glob, grep,
                              web_search (multi-query 1-5, serper, round-robin
                              merged, capped 8, untrusted-notice + cite trailer),
                              web_fetch (SSRF-guarded: resolve-once-validate-
                              pin via CURLOPT_RESOLVE, same-origin redirects,
                              byte/char caps, non-2xx IS a result), think
                              (+ skill and job_output/job_list/job_kill,
                              registered separately from the Agent:
                              registerSkillTool(tm, skills) after discovery;
                              setShellJobRegistry(tm, jobs) +
                              registerJobTools(tm, jobs) for the jobs runtime)
    agent_tools.h             ask_user (blocking≤) / remember (KV) + typed accessors
  tui/
    file_tree_sidebar.*       File-tree sidebar widget
tests/                        8 unit-test binaries (pure logic only)
prompts/                      system.md (system prompt), init.md (/init), compact.md
schemas/                      config.schema.json, default.json
plans/                        Design/plan documents
```

## Architecture conventions (important)

- **Actor model, no ad-hoc threads.** The Agent worker is spawned via `concurrency::spawn` (`src/core/messagequeue.hpp`) and ALL work — user prompts, `/init`, `/compact`, model-catalog fetches, shutdown — flows through **one ordered mailbox** (`AgentInboxMsg`, `src/core/agent_inbox.h`). Do not introduce new threads; send messages to the mailbox.
- **UI backflow.** The worker emits `AgentEvent`s (`ReplyChunk`, `TextChunk`, `ReasonChunk`, `BusyChanged`, `Info`, `Error`, `ModelsFetched`, `AskQuestion`, `ToolCallStart`, `ToolCallEnd`) through the `EventSink` callback. The sink is invoked **on the worker thread** — recipients must marshal onto the UI thread (`cpptui::App::post`). Tool events are STRUCTURED (no "[tool]…" strings): `LlamaClient::ToolEvent{start,name,argPreview,resultPreview,…}` → UI paints gutter rows (`● name(args)` + `↳ result`).
- **Interactive tools**: `ask_user` and `remember` are the two that leave the worker thread. `ask_user` blocks it (worker waits for the next UI keystroke) — implementation in `src/tools/agent_tools.h.Just be careful with pendingAsk_`. `remember` writes into the `agent_memory` table (SQLite KV) and is session-scoped.
- **Namespaces:** `agent::` for top-level app glue (Agent, Config), `nexus::` for the core library, `concurrency::` for the message-queue kit.
- **Tool calling is manual-envelope by default:** the model emits tool calls inside a strict `response_format` JSON envelope with `messages` and `tool_calls` arrays; native OpenAI `tools`/`tool_choice` is opt-in per provider (`sendNativeTools`). The assistant must always reply with that envelope shape — see `prompts/system.md`.
- **Provider compatibility is data-driven**, not code-branchy: per-provider booleans in `Provider` gate `top_k`, `seed`, `response_format`, streaming, etc.; `maxTokensParam` selects the max-tokens field name. Add new provider quirks as config knobs, not `#if`.
- **Sampling knobs are `double`, never `float`** — float widening makes jsoncpp emit values like `0.949999988079071` which real providers reject with HTTP 400 (see the comment in `provider.h`).
- **SQLite timestamps are epoch milliseconds**; `getHistory` selects `ORDER BY id DESC LIMIT ?` then reverses in C++ — do not change this to `ORDER BY timestamp ASC` (see the comment in `context_manager.h`).
- **Context budget is the MODEL's context length in tokens** — there is NO message-count knob (the legacy `context_window` was removed; the config key is ignored with a warning). No hardcoded catalog table either (NIM's roster churns): `model_catalog.{h,cpp}` caches `https://models.dev/api.json` to `<dbPath>.models.json`, refreshes on miss/stale(7d) and on `/models`. **Precedence: explicit `inference.max_context_tokens` ALWAYS wins → catalog → 0 (unresolved, loud UI warning; never a guessed default).** Token-estimate (chars/4) planning lives in `context_compaction.h`; overflow is summarized by an LLM call into a cached summary prefix (`compactedHistorySummary`). `/compact` forces one pass. Engine emits Info rows when compaction fires (`LlamaClient::setInfoSink`).
- **Input semantics (kimi-code port):** Enter submits a new prompt; while a turn is busy the text parks in a UI-side FIFO (`queuedPrompts` in main.cpp), which turn-end auto-dispatches (BusyChanged "0" → pop head → submit). Ctrl+S while a turn runs **steers**: queue contents + current input combine into one user message to `LlamaClient::steer()`, which the tool loop appends at the next step boundary AND at turn-close (a steer arriving mid-final-request keeps the turn open — kimi's drain). Esc/Ctrl+G cancel only the running turn; the UI-side queue is untouched.
- **Sessions**: history is keyed per closed `session_id` inside `conversation_history`. CLI flags: `--session NAME` (or `--session=NAME`) and `--resume/-c/--continue` pick a named session (or the most recently used one). The active `session_id` drives `Agent::setSession`/`Agent::sessionName`, and the `remember` tool's scope. **cpptui key ordering:** REORDER pipeline events every time: `registered keys` fire FIRST, then the focused widget, then dialogs, then root. If you silently swallow input, the Input's `on_event` returning true for everything is almost always the cause. `Fixed_height`/`fixed_width` are REQUESTS; `width/height` are realized. **AskUserTool / RememberTool / `agent_tools.h`**: We expose these via typed accessors `nexus::getAskUserTool(ToolManager&)` and `nexus::getRememberTool(ToolManager&)` since the instances are deep in an anonymous namespace in `builtin_tools.cpp` and a `NativeTool*` down-cast here is dangerous.
- **Background jobs (dsh packages/jobs port):** JobRegistry is worker-thread-ONLY — pumped from the top of processAsyncBatch (LlamaClient::setJobPump hook); tools run on the worker; the settle sink enqueues a PromptRequest so an un-awaited settle surfaces as the next user turn. The idle mailbox receive parks on JobRegistry::kPumpIdleWakeMs (150ms) while jobs are live — zero-CPU idle preserved when none are. Shutdown kills jobs via the "shutdown" control verb ON THE WORKER (Agent::stop enqueues it before concurrency::stop). Ids are predictable (`shell-N`); the owner session fences access, not secrecy.
- **`shell` tool threat model:** fork+execvp with argv arrays only — never `system()`/`sh -c`. Keep it that way. Hardening (2026-09-24, dsh shell port): staged process-group kill (SIGTERM at the 60s timeout, SIGKILL after 2s grace — a TERM-trapping child cannot hang the tool); per-stream tail-retention (stdout 256KiB / stderr 64KiB in memory) with a complete-stream spill file kept when truncated and its path surfaced in-band (`[output truncated; full output: P]`) plus envelope fields; independent first-cause fields in the JSON envelope (`timed_out`, `timed_out_ms`, `signal`, `markers[]` — a run that trapped TERM and exited 0 still reports the interruption); `NEXUS_*` env entries scrubbed from children before exec (child-side unsetenv loop). Tests use the `NEXUS_TEST_SHELL_TIMEOUT_S` seam for kill-path coverage without 60s waits.

## Code style

- Follow the existing style: 2-space indent, `#ifndef` include guards (`NEXUS_*_H` / `AGENT_*_H`), Google-ish naming (classes `CamelCase`, methods `camelCase`, members `trailing_underscore_`).
- Heavy header comments are the norm — every non-trivial file and most public methods carry a contract comment (thread-safety, ownership, units). When you change behavior, update the comment; when you add a method, document its thread-safety and lifetime contract.
- Concurrency rules are documented inline (mutex guards, snapshot-at-entry patterns). Preserve them: e.g. curl/network calls must not be made while holding `LlamaClient::mutex_`.

## Testing

- Tests live in `tests/`, are **pure-logic only** (no network, no TUI), use no framework — plain `main()` with asserts — and are registered with CTest via `add_test`.
- Test binaries are `EXCLUDE_FROM_ALL`; build them with `cmake --build build --target tests`.
- Each test compiles only the translation units it needs (header-only components like `tool_call_parse.h` and `context_compaction.h` are tested standalone).
- When adding/changing core logic, add or extend the matching `tests/test_*.cpp` and wire it into `tests/CMakeLists.txt`.
- **Clean build + ALL tests green before EVERY commit** (2026-09-22, hard
  rule after a red commit slipped through): `rm -rf build && cmake -B build
  -G Ninja && cmake --build build --target tests && ctest --test-dir build`
  — all pass or the commit does not happen. Partial builds hide
  header-only changes. ALWAYS pass `-G Ninja` (2026-09-24: a gate without
  it silently reconfigured the operator's build dir to Makefiles and
  cost a full unnecessary rebuild); when everything is current the
  operator's `cmake --build build` must print `ninja: no work to do.`
- **Live-test before commit** (2026-09-18, was lost in a revert): build+ctest
  green does NOT verify visual/interaction behavior. For ANY change touching
  `src/main.cpp` UI composition, `third_party/nexus-tui/`, or tool-result
  rendering: run the app against the fake server (`scripts/loadtest/
  fake_sse_server.py`, MODE=think/tool) under `tmux`, drive the relevant
  interaction, capture the pane, and eyeball it BEFORE `git commit`.

## Data integrity (rule added 2026-09-20 after an operator incident)

- **Never delete or modify rows in `nexus-agent.db` without explicit operator
  instruction.** The DB is conversation history + live state — the usage KV
  (`agent_memory` `usage.*`) holds ACTUAL provider-reported token counts,
  not cache. Test harnesses MUST use their own `db_path`
  (`scripts/loadtest/config.loadtest.json` → `scripts/loadtest/loadtest.db`)
  and NEVER the production DB. Any "cleanup" of production data requires an
  explicit, specific request first — purging "fake" rows without confirming
  scope destroyed a real usage seed once.

## Security considerations

- **Never commit API keys.** Real keys go in the gitignored overlay config (`config.local.json`); `config.json` / `config.example.json` must stay key-free. `.gitignore` covers `config.local.json`, `*.db*`, `build/`, `.cache/`, `compile_commands.json`.
- Tools execute with the user's privileges and no sandbox; the `shell` tool's no-shell-string design (argv-only execvp) is a deliberate security boundary — do not regress it.
- `ContextManager::backupDatabase` must succeed before destructive operations; treat a failed backup as a veto.
- API keys are sensitive in logs/UI: `listApiKeys()`/`listProviders()` return full values and callers must mask before display.
