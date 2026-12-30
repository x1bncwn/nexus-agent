# AGENTS.md

Guidance for AI coding agents working in this repository.

## Mission (operator directive, 2026-10-23)

**Create the most high-performance, efficient, intelligent, accurate, and knowledgeable agent there ever was.** Do not be afraid to test the limits; use all available resources for reference. High performance and very low resource usage are first-class goals — every design decision is measured against them. At some point, this work merges back to `master`.

## Reference codebases (use all available resources)

Proven designs live locally — consult them BEFORE inventing anything. When a
reference solves a problem we face, study its implementation completely, then
port the design to our contracts. Portable improvements discovered in each
codebase are documented as **durable markdown** under `plans/reference-notes/`
(one doc per codebase, kept current — never one-shot chat summaries).

- `~/claude/opencode` — opencode TUI app (Solid-based TUI, session storage/resume, message/part model)
- `~/claude/opentui` — opencode's TUI framework (opencode's rendering layer)
- `~/claude/claude-code` — Claude Code CLI (resume rendering, JSONL transcript, message pipeline)
- `~/claude/kimi-code` — kimi-code (input semantics port source)
- `~/claude/Claudex` — Claudex
- `~/claude/deepseek-harness` — deepseek-harness (subagent + web-policy ports; **dsh lives here** — jobs/shell hardening)
- `~/claude/deepseek-recipe` — deepseek-recipe
- `~/claude/DeepInfer` — DeepInfer
- `~/claude/qt-irc-test` — qt-irc-test (ToolManager, skill manager, MessageBuffer, **memory seed/writer/distill-condense logic**)

## Project overview

**nexus-agent** is a single-binary, C++17 interactive LLM coding agent with a terminal UI (TUI). It talks to OpenAI-compatible chat-completions endpoints (the default config targets NVIDIA NIM), runs a tool-call loop (native OpenAI tools by default; manual-envelope for providers that need it), streams replies via SSE, and persists conversation history in SQLite.

There is no README or other top-level documentation. The authoritative documentation lives in **comments at the top of headers** (e.g. `src/agent.h`, `src/core/llama_client.h`, `src/core/provider.h`) — read those before changing anything.

## Technology stack

- **Language:** C++17 (CMake `CMAKE_CXX_STANDARD 17`), plus C for SQLite.
- **Build system:** CMake >= 3.16 (root `CMakeLists.txt`; tests in `tests/CMakeLists.txt`).
- **Dependencies (system):** libcurl, OpenSSL, SQLite3 (`find_package` REQUIRED).
- **Optional dependency:** valijson — enables JSON-Schema validation of tool arguments and config via the `HAVE_VALIJSON` compile definition (the `valijson::adapters::RapidJsonAdapter` adapter). The build works without it.
- **Vendored dependency:** **RapidJSON is the ONLY JSON library** (2026-12-04 operator directive — no jsoncpp, no bridge, no dual-library state). Upstream `Tencent/rapidjson` @ `297637bc0a0f00dc504dbc1a47ebdaa577f8ae19` (2026-11-03, carries the `Writer::WriteString` integer-overflow fix) is vendored header-only at `third_party/rapidjson/include/rapidjson/`, unpatched, MIT (`LICENSE.txt`, `README` record the pin). CMake exposes the INTERFACE target `rapidjson` / `rapidjson::rapidjson` (include dir + `RAPIDJSON_HAS_STDSTRING=1`) — **every target that touches JSON links it**, plugins included, so the ABI's DOM layout is guaranteed by these exact headers and never by a system copy (`/usr/include/rapidjson` must never win). `src/core/json_util.h` is the single JSON primitives module: one parse policy (`kParseStopWhenDoneFlag | kParseIterativeFlag`), `parseJsonObject()` (the typed gate), compact/pretty serialization, type-checked `getString`/`getInt`/`getInt64`/`getDouble`/`getBool`, and `makeString`/`makeInt`/`makeInt64`/`makeDouble`/`makeBool`. `rapidjson::Document` is move-only; guard every member read (`HasMember`/`FindMember`) — `operator[]` asserts on a missing member.
- **Vendored dependency:** `cpp-tui` (single-header TUI) is **vendored in-tree at `third_party/nexus-tui/`** (our renamed fork; CMake builds it as an INTERFACE target `nexustui`, NO FetchContent — patches would be wiped otherwise). **Re-vendored 2026-10-11 from upstream `jonoton/cpp-tui` @ d7a4d0b** (upstream semantics are the contract — its fixes supersede ours on overlap). Local patches are logged in `third_party/nexus-tui/README`; keep that list current — every fork patch lands there with a reason. Surviving patches: a `content_version_`-keyed Paragraph wrap-layout cache (250ms-tick repaints of large live paragraphs cost zero wrap work), the Input multiline word-wrap engine (pair-token wrap, exact char-range rows, cached model), `App::focus_on_click` (default true; chat apps set false), `ScrollableVertical::focusable`-gated self-focus + `scrollbar_visible_` (no column reserve when the thumb is hidden), TAB expansion in `prepare_text_for_render` (never emit control chars into the grid), Misc-Symbols/Dingbats narrow (phone renders them 1-cell; upstream counts 2), the focus-in DECSET re-arm (?1004 + ESC[I→key 1090 → rearmModes), and mouse DECSET 1000/1002/1003/1006 enable. `ClickableParagraph` remains app-side (`src/tui/`).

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
- Runtime artifacts (`nexus-agent.db`, `*.db-wal`, `*.db-shm`, per-run `nexus-agent-*.log`) are gitignored.

## Code organization

```
src/
  main.cpp                    TUI entry point (cpp-tui); PickerDialog, key routing
  agent.{h,cpp}               Orchestration core (actor; see below)
  config.{h,cpp}              config.json loader (agent::Config -> nexus::LlamaConfig)
  mcp/
    mcp_server.{h,cpp}        Stage-1 outbound MCP server (--mcp-serve):
                              ndjson JSON-RPC over stdio exposing the SAME
                              dlopen plugin path as the TUI (initialize /
                              tools/list / tools/call, serial loop, JobRegistry
                              pumped at request boundaries). Curated 14-tool
                              surface; config mcp.expose REPLACES it. The serve
                              host opens the shared DB (db_path) and hands the
                              ContextManager to the plugins, so `remember`
                              reaches the live memory KV. No LLM client, no
                              keys on the serve path.
    mcp_client.{h,cpp}       Stage-2 inbound MCP client (config
                              mcp_servers): eager connectAll at Agent startup
                              (main thread, 5s/server cap), tools register as
                              mcp__<server>__<tool> VIRTUALS via
                              ToolManager::registerVirtualTool (host-side
                              dispatch; argv-only spawn, NEXUS_* env scrub,
                              SIGPIPE-ignored posture, staged kill teardown).
                              The engine's tool gate accepts both paths
                              (getTool OR isToolLoaded).
  core/
    llama_client.{h,cpp}      LLM HTTP client: request loop, tool-call loop, SSE,
                              async curl-multi batch processor, usage counters
    provider.h                Per-endpoint config struct + provider-compat knobs
    build_request_body.*      Request JSON construction
    sse_adapter.*             Server-sent-events parsing (openai/nim/anthropic)
    tool_call_parse.h         Header-only parse gate for tool_calls entries
                              (+ the unescaped-arguments repair, re-targeted
                              at the NESTED `function.arguments` form)
    assistant_reply.h         THE assistant-message shape: `ToolCall` +
                              `AssistantPart`/`AssistantPartKind` (the parts
                              union — Reasoning/Text/ToolCall) +
                              `AssistantReply` (parts are the sole storage),
                              the atomic entry/message parsers (both
                              carriers), the native writer, the §6.2 response
                              schema
    reply_parse.h             Header-only `classifyReply`: a carrier's raw
                              reply -> final prose / typed calls / malformed
    history_message.h         THE ONE history writer: the assistant turn
                              (role/content/reasoning_content?/tool_calls)
                              + the addressed
                              `role:"tool"` result; the live round and the
                              replay projection share it
    context_manager.*         SQLite persistence: conversation_history + sessions
                              + agent_memory (KV) tables
    context_compaction.h      Header-only compaction planner
    tool_validator.*          Optional valijson-backed arg validation
    api_key_rotator.*         Key/provider pool (qt-irc-test port). Per-prompt
                              round-robin: per-request rotators seed at the
                              global rotator's current index (seeding ctor),
                              terminal success calls advanceForNextRequest()
                              so the next prompt starts on the next key (free
                              load balancing when nothing is 429ing), and
                              429/transient faults call onRateLimited()
                              within the request, rotating until pool
                              exhaustion, then the honest error envelope.
    http_retry.*              429/5xx retry + backoff policy
    messagequeue.hpp             concurrency:: MessageQueue (spawn/send/receive actor kit)
    prompt_request.h          PromptRequest struct
    logger.hpp, tool_logger.hpp
    cpu_probe.hpp             Zero-cost-when-off render-path CPU probes
                              (NEXUS_CPU_PROBE=1): per-scope timings flushed
                              to the per-run log; disabled = no clock read,
                              no allocation, no record.
  tools/
    tool_abi.h                Tool plugin ABI (qt-irc-test port): EVERY tool is a
                              dlopen'd module exporting `tool_execute` (required)
                              plus optional setters resolved via dlsym
                              (tool_set_context_manager / tool_set_job_registry /
                              tool_set_skill_manager / tool_set_ask_handler).
                              C++ types cross the boundary (std::string,
                              rapidjson::Value, shared_ptr) — plugins and the
                              host link the SAME system libstdc++ and compile
                              the SAME vendored RapidJSON headers. The args
                              value is host-owned and valid for the call only.
                              There is NO compiled-in tool registry — the .so
                              path is the only path.
    tool_manager.{h,cpp}      Dynamic-loading-only ToolManager (qt-irc-test
                              bot::ToolManager port): tools/tools.json declares
                              name/description/parameters/handler per tool;
                              executeTool schema-validates args (valijson when
                              built with it) and injects `session` where the
                              schema declares it; reload() short-circuits on
                              mtime unless forced (in-flight reload after a .so
                              rebuild); a bad config leaves the previous set
                              intact. Worker-thread only; mutex_ keeps the
                              loaded-set swap atomic.
    plugins/                  One TU per tool (20), each building the .so the
                              ToolManager dlopens: shell (background:true ->
                              JobRegistry), read_file, write_file, edit_file,
                              patch (batch edits in ONE call — the seam
                              src/core/patch_ops.h: all-or-nothing simulation,
                              unified-diff bodies),
                              glob, grep (shared fs_walk.h walker), todo, think,
                              web_search (multi-query 1-5, serper, round-robin
                              merged, capped 8, untrusted-notice + cite
                              trailer), web_fetch (SSRF-guarded: resolve-once-
                              validate-pin via CURLOPT_RESOLVE, same-origin
                              redirects, byte/char caps, non-2xx IS a result),
                              skill, job_output/job_list/job_kill, subagent,
                              subagent_status (the main agent's window into
                              its children: state + a bounded progress tail),
                              ask_user, remember, self_prompt (queues the
                              next turn for the agentic self-improvement loop;
                              8-consecutive chain cap, operator prompt resets).
                              (`history` was REMOVED — the operator's 2026-12-07
                              ruling: it was never used, it was the crash
                              trigger, and the transcript is read through the
                              resume/replay path instead.)
    lib/                      The 19 plugin binaries (libtool_*.so) — UNTRACKED
                              build artifacts (2026-12-25 operator ruling):
                              CMake's POST_BUILD step copies the freshly built
                              ones in from the build tree, so they ALWAYS match
                              the sources just built. A fresh clone runs
                              `cmake --build build` before the first repo-root
                              run.
    schema_helpers.h          JSON-Schema builder helpers shared by the plugins
                              (the parameter schemas mirror tools.json); formerly
                              the private helpers in builtin_tools.cpp.
    fs_walk.h                 Shared recursive file walker (glob + grep plugins):
                              skips VCS metadata + build dirs, bounded depth 12.
    web_policy.{h,cpp}        Web fetch/search policy (deepseek-harness port):
                              URL validation (CURLU), public-IP/NAT64 gates,
                              resolver seam (injectable; system default),
                              same-origin redirect discipline, content-type/
                              charset decode (latin-1 widen; loud-fail else),
                              single-pass HTML→text, round-robin search merge.
    job_registry.*            Background job runtime (dsh packages/jobs port):
                              <kind>-N ids, bounded output ring (256KiB live /
                              16KiB settled, lossy reads name the spill
                              files), owner-session fence, staged TERM→KILL,
                              settle-notice delivery (steer into a live turn,
                              else the next prompt — src/core/settle_route.h).
                              WORKER-THREAD-
                              ONLY (actor rule); pumped at the top of every
                              processAsyncBatch iteration; the idle mailbox
                              wait parks on 150ms while jobs are live.
    skill_manager.*           Skill registry + SKILL.md parser (qt-irc-test port).
                              Discovery: ~/.config/nexus-agent/skills then
                              .nexus/skills (project last — wins collisions);
                              system prompt gets the name/description catalog
                              only, bodies load on demand via the `skill` tool
                              (deepseek two-phase; never bulk-inject bodies).
    subagent.{h,cpp}          Subagent (child agent) port of deepseek-harness
                              packages/subagent: inherits history to the last
                              complete turn, depth-gated (KV subagent.depth;
                              config subagent.max_depth, default 1), child
                              lacks the subagent/remember/ask_user tools.
                              P3 PARALLEL: same-round subagent calls group
                              into ONE SubagentRunner::runParallel (engine
                              hook setSubagentRunner; union pump over the
                              external-drive API — no threads, no mailbox
                              admission; waves of subagent.max_parallel,
                              default 8 (the operator's 2026-12-13 ruling);
                              per-child token budgets in the
                              result; [desc]-prefixed child tool events).
  tui/
    mb_part.h                 THE part model (widget-engine + 1:1 cell readback;
                              THE WIDGET IS THE SOURCE OF TRUTH)
    transcript_buffer.h       The part registry (styledWindowRows = viewport read)
    clickable_paragraph.h     Tap-to-expand result rows (widget-local anchor)
    mini_highlight.h          Syntax/diff/markdown span renderer
    child_lane_text.h         The child lane's settled-body rule: the DECODED
                              text wins over the raw streamed envelope
                              (header-only, pure).
    theme.h                   Theme registry (built-ins + customs)
- **ONE RENDERER, MANY TARGETS (the 2026-11-16 child-lane parity):** the
  transcript's painters read a CURRENT PAINT TARGET (`PaintTarget` in
  main.cpp) instead of closing over the main's state — the parts buffer,
  the widget→part map, the ROW ORDER, the live tool rows, the expandable
  results, the job-row map, the recorder and the live state (the thinking
  trio, the reply row, the collapsed blocks, the amortization cache, the
  segment clock). The main's target holds the main's state; each child
  lane owns its own target and paints through the SAME painters (the tool
  rows with the arg marquee + the click-to-expand body ✓, the thinking
  trio with the settled "∴ ± Thought: <title> · <duration>" header ✓, the
  "● " reply row ✓). The transcript widget POINTS at the main target's
  buffer — its widget-tree child list is GONE (the parts are the single
  source of truth ✓ — the child's geometry was never assigned ✓). The
  `curTarget` swap is SCOPED (the lane's event only ✓) and the session
  replay paints into BOTH views ✓ (the main's + the child's lane ✓).
  Plan: `plans/2026-11-14-child-lane-rendering-plan.md` ✓ — ledger:
  `.superpowers/sdd/2026-11-14-child-lane-rendering-plan/progress.md` ✓.
tests/                        89 unit-test binaries (no TUI, no outbound
                              network — the few that need an HTTP peer bind
                              127.0.0.1 only; 90 CTest entries — the
                              cpu_probe suite runs twice, off and on)
prompts/                      system.md (system prompt), native-output-format.md
                              (the native contract), init.md (/init), compact.md
schemas/                      config.schema.json, default.json
tools/                        tools.json (host tool declarations: name/description/
                              parameters/handler per tool — the single source of
                              truth the ToolManager loads) + child-tools.json
                              (the reduced set the subagent child gets)
plans/                        Design/plan documents
```

## Architecture conventions (important)

- **Actor model; threads only where they earn their keep (guidance change 2026-10-23 — the old "no new threads" absolute is retired).** The Agent worker is spawned via `concurrency::spawn` (`src/core/messagequeue.hpp`) and ALL work flows through **one ordered mailbox of `nexus::PromptRequest`** (Kind::{Prompt,Control} — `/init`/`/compact`/model fetches ride as Control verbs handled inline). The worker loop IS the curl-multi dispatch loop (`Agent::run()` → `processAsyncBatch`): a single `curl_multi_wait` multiplexes the mailbox eventfd + curl sockets + job pipes — event-driven, NO `receiveTimeout(0)` polling anywhere. Threads are now PERMITTED, used **very carefully where applicable**: the mailbox remains the default; any new thread must be a deliberate, measured decision with a documented lifetime + join contract, justified by the performance/resource goals — never an ad-hoc spawn.
- **UI backflow.** The worker emits `AgentEvent`s (`ReplyChunk`, `TextChunk`, `ReasonChunk`, `BusyChanged`, `Info`, `Error`, `ModelsFetched`, `AskQuestion`, `ToolCallStart`, `ToolCallEnd`) through the `EventSink` callback. The sink is invoked **on the worker thread** — recipients must marshal onto the UI thread (`cpptui::App::post`). Tool events are STRUCTURED (no "[tool]…" strings): `LlamaClient::ToolEvent{start,name,argPreview,resultPreview,…}` → UI paints gutter rows (`● name(args)` + `↳ result`).
- **Interactive tools**: `ask_user` and `remember` are the two that leave the worker thread. `ask_user` blocks it (worker waits for the next UI keystroke) — the handler reaches the `tool_ask_user` plugin via the ABI setter `tool_set_ask_handler`; just be careful with `pendingAsk_`. `remember` writes into the `agent_memory` table (SQLite KV) and is session-scoped.
- **The memory system lifecycle (2026-12-26 — the G1-G10 gaps plan):** the CAPTURE thread (the memory actor ✓ — no new threads) distills finished turns into the RECORD STORE (content-addressed ✓, revision chain ✓, banded LSH index ✓) on its trigger (≥5K tokens growth AND ≥3 tool calls since the watermark ✓ — `memory_capture_min_tokens`/`memory_capture_min_tool_calls`; `/distill` forces one pass ✓). The CONDENSE pass (scheduled: 24h + ≥16 new records + the `memory_condense` kill switch ✓) is LLM-executed consolidation under deterministic guards (unknown-id drop, >50%-destructive WHOLE-pass reject, the `backupDatabase` veto ✓ — the 2026-10-26 design's guards survive as the safety net; deterministic code NEVER deletes memory content itself ✓ — the claude-code grounding, NOT the bot's condense design). RECALL injects age-stamped records ("(saved N days ago)" ✓ + the verify-before-trust header ✓) under the token budget with the combined ranking `sim × (0.6 + 0.4·confidence)` ✓ and the SQL-side internal-key filter ✓ (the cap counts REAL facts ✓). The `remember` tool dual-writes (KV + record ✓) and `clear` reconciles BOTH channels ✓ (fail-open ✓). Every capture outcome reports through the capture's InfoSink ✓ (failure rows episode-limited ✓); a missing distill role is LOUD + honest ✓ (`memory_capture_role_fallback` = the operator's opt-in escape hatch ✓). Children have NO remember — the PARENT relays a child's durable discoveries ✓ (system.md teaches it ✓). Contracts: plans/2026-12-25-memory-system-gaps-plan.md + plans/2026-12-25-memory-system-audit.md.
- **Namespaces:** `agent::` for top-level app glue (Agent, Config), `nexus::` for the core library, `concurrency::` for the message-queue kit.
- **Tool calling has ONE shape and TWO carriers** (operator ruling 2026-12-04: "THERE SHOULD BE NO DIFFERENCE"). THE shape is the OpenAI-native assistant message — `{"role":"assistant","content":"<prose>","tool_calls":[{"id","type":"function","function":{"name","arguments"}}]}` — and the history is the native assistant turn plus one `{"role":"tool","tool_call_id","content"}` result per call. `tool_call_mode` (`native`|`schema`, rotation-wide + per-provider; the legacy `send_native_tools` still maps true→native/false→schema) selects the **WRITER**, never the shape: `native` = the SERVER structures the call (`tools`+`tool_choice` ship, NO `response_format` — the server's `delta.tool_calls` deltas); `schema` = the MODEL writes the same message as TEXT inside `response_format` (the schema IS the native message schema — `src/core/response_schema.h`). `send_tools` (default true) gates the catalog in BOTH modes — the schema carrier MUST ship the tools array or the model cannot name a tool at all. Both prompts teach the same entry: `prompts/system.md` (the schema-mode contract: the native assistant message) and `prompts/native-output-format.md` (the native carrier's prose contract, swapped in per transport mode by `Agent::refreshMemorySystemBlock`). Everything after the parse is identical: `src/core/assistant_reply.h` (the typed reply + the atomic parse), `src/core/reply_parse.h` (`classifyReply`), `src/core/history_message.h` (the ONE history writer — the live round and the replay projection share it, so a resumed session ships exactly the history the live session did). **THE CHANNEL RULE** (on both prompt surfaces): the reply to the user goes in the reply channel (`content` / prose); tool arguments are MACHINE PARAMETERS — never put conversation inside a tool call's arguments.
- **Typed-parse contract (2026-10-17):** every structured payload (envelopes, chat-completion responses, tool results, model lists) parses through `parseJsonObject()` — the one parse policy (`kParseStopWhenDoneFlag`) accepts digit-leading prose as a NUMBER with the tail silently ignored (`"21 of 22 passed"` → 21), and member access on that non-object root is undefined (RapidJSON asserts). A JSON OBJECT is part of these payloads' definitions; a scalar/array parse is a FAILURE, never a value that reaches member access.
- **The assistant turn is a PARTS UNION — the internal model is NOT the wire model (2026-12-26 reasoning mirror):** `AssistantReply` is an ORDERED `parts` vector of `AssistantPart {Reasoning | Text | ToolCall}` (`src/core/assistant_reply.h`); the part factories (`makeReasoningPart`/`makeTextPart`/`makeToolCallPart`) are the SOLE builders, the channels are derived views (`text()`/`reasoning()`/`hasToolCalls()`/`toolCallViews()`) and the writers are `setText()`/`dropToolCalls()`. Parts are the SOLE storage (no dual storage to drift). The OpenAI wire stays the serialization target — `{role, content, reasoning_content?, tool_calls}` — so a future Anthropic/Gemini adapter is a SERIALIZER over the parts (no revisit, no migration). **THE REASONING LIFECYCLE** (mirrors opencode/claude-code/kimi-code, all verified): `reasoning_content` deltas → the fold accumulates → `synthesizeNonStreamingBody` emits the member → the parse assembles the Reasoning part (NATIVE: `parseNativeMessage` reads `message.reasoning_content`; SCHEMA: `classifyReply` LIFTS it — the one-shape ruling holds, NO DIFFERENCE between carriers) → the typed log's `assistant/message` event carries it as a top-level `reasoning` member (turn-atomic; the clipped/nudge writers omit it — they write constructed text) → the projection lifts it onto `ProjectedMessage.reasoning` → the history writers emit `reasoning_content` (member order `{role, content, reasoning_content, tool_calls}` pinned by the parity test) → `buildRequestBody` carries it UNCONDITIONALLY — **UNIVERSAL carriage, NO per-provider knob** (the operator's ruling 2026-12-26: `reasoning_content` is part of the reply the provider emitted, so threading it back is accepted or harmlessly ignored — a provider does not reject its own emitted shape; "it should not matter what the provider"). **THE ORPHAN RULE:** a reasoning-only turn (no Text, no ToolCall) carries NO wire message on BOTH writers (claude-code's `filterOrphanedThinkingOnly` parity) — a WRITER-LEVEL guard; the ENGINE never produces that shape today (Esc-cut reasoning is display-only — the cancel path replaces the reply before any log write; a completed reasoning-only turn fails `acceptFinal`), so it is defense-in-depth, not a live "log keeps / wire drops" path. **THE DISTILLER READS IT:** `captureEventText` renders the reasoning member (`[thinking] <r>\n<content>`); compaction's `messageText` counts it (the summarizer sees the thinking). The TUI is UNCHANGED (live reasoning via the sink, replay via `transcript_events` thought_*). The live pin is `scripts/loadtest/e2e_reasoning_mirror.sh` (reasoning rides the wire end-to-end); the wire pins are `test_build_request_body` + `test_request_shape`.
- **RapidJSON is STRICT about raw control bytes in strings (2026-12-11; the jsoncpp-migration regression):** a raw `\n`/`\t`/C0 byte INSIDE a JSON string value is a PARSE FAILURE (`Invalid encoding in string.`) — jsoncpp was lenient and accepted them, so the migration silently tightened the wire. The live consequence: a tool-call argument value may legitimately contain a newline (a multi-line file body), the model emits it ESCAPED inside `function.arguments` — but `function.arguments` is ITSELF a JSON string, so the outer layer DECODES the `\n` into a RAW newline and the INNER re-parse rejects it → the tool call is DROPPED → the engine nudges → the same shape repeats → the turn ABORTS after the nudge budget. THE FIX: `escapeControlBytesInStrings()` (`src/core/json_repair.h`) re-escapes the raw control bytes inside string values before the inner parse — applied at BOTH argument-parse sites (`assistant_reply.h`'s native gate ✓ and `tool_call_parse.h`'s flat gate ✓). SCOPED to the arguments string on purpose: loosening the READER would accept corrupt emissions everywhere (including the corrupted-entry echo the `nameOrIdIsCorrupted` gate exists to catch ✓). A GENUINELY malformed payload is STILL rejected ✓ — the repair only touches bytes illegal inside a string VALUE ✓. The pin is `tests/test_json_repair.cpp` (the pure seam ✓ + both carriers end-to-end ✓ + the negatives ✓).
- **Binary detection (2026-10-18, content-decided — NO name/extension lists):** a NUL byte in a file's leading chunk means not-text. `grep` never dumps binary content (one `Binary file X matches` line max); `read_file` refuses binary with the honest error.
- **The transcript is a single render path** (the MessageBuffer — operator ruling 2026-10-15, deletion completed 2026-10-17): `TailScroll` has ONE layout (parts → `content_height` → `pinTail()`, which precedes render so the pin never sees a stale height) and ONE render (window read + blit, scroll clamped by `tailOffset()`, the same formula as the pin). Parts own their format-engine widgets (`MbPart::widget` — THE WIDGET IS THE SOURCE OF TRUTH; `spans` feed only the fallback engine for null-widget parts); every widget mutation site fires `mbufMarkDirty()`. The offscreen machinery and the legacy widget-tree walk are DELETED. Transcript rows ride the TERMINAL's own bg (default cell bgs stay default; only explicit bands paint — you-line, tool rows, errors). The tail window is `+1` (content's last row sits one row above the input line).
- **Picker dialogs (sessions/models/theme) are keyboard-complete via `g_activePicker`:** the app's own registered keys (Enter/Esc/arrows) check the global first and route to the open picker; the picker NEVER registers or unregisters keys (the collision-erase class: re-registering + unregistering permanently killed the submit handler).
- **Drag events never forward to part widgets** — only PRESS + RELEASE reach them (the tap-to-expand state machine); drags are SCROLL intent and the container owns them (forwarding a drag lets any part that returns true eat the event — the drag branch never runs; the pin snaps back). Steer-output rows are pure appends — nothing removes transcript rows, so the pin holds above them with no bounce.
- **Provider compatibility is data-driven**, not code-branchy: per-provider booleans in `Provider` gate `top_k`, `seed`, `response_format`, streaming, etc.; `maxTokensParam` selects the max-tokens field name. Add new provider quirks as config knobs, not `#if`.
- **Sampling knobs are `double`, never `float`** — float widening made the wire writer emit values like `0.949999988079071` which real providers reject with HTTP 400 (see the comment in `provider.h`). RapidJSON's `Writer` emits the shortest round-trip form (`0.95`); the pin is `tests/test_build_request_body.cpp` (`"temperature":0.95`).
- **SQLite timestamps are epoch milliseconds**; `getHistory` selects `ORDER BY id DESC LIMIT ?` then reverses in C++ — do not change this to `ORDER BY timestamp ASC` (see the comment in `context_manager.h`).
- **Context budget is the MODEL's context length in tokens** — there is NO message-count knob (the legacy `context_window` was removed; the config key is ignored with a warning). No hardcoded catalog table either (NIM's roster churns): `model_catalog.{h,cpp}` caches `https://models.dev/api.json` to `<dbPath>.models.json`, refreshes on miss/stale(7d) and on `/models`. **Precedence: the PROVIDER POOL's floor (a provider block's `max_context_tokens`; the smallest declared window wins — a rotation-wide request must fit the worst endpoint) → explicit `inference.max_context_tokens` → catalog → 0 (unresolved, loud UI warning; never a guessed default).** Token-estimate (chars/4) planning lives in `context_compaction.h`; overflow is summarized by an LLM call into a cached summary prefix (`compactedHistorySummary`). `/compact` forces one pass. Engine emits Info rows when compaction fires (`LlamaClient::setInfoSink`).
- **Input semantics (kimi-code port):** Enter submits a new prompt; while a turn is busy the text parks in a UI-side FIFO (`queuedPrompts` in main.cpp), which turn-end auto-dispatches (BusyChanged "0" → pop head → submit). Ctrl+S while a turn runs **steers**: queue contents + current input combine into one user message to `LlamaClient::steer()`, which the tool loop appends at the next step boundary AND at turn-close (a steer arriving mid-final-request keeps the turn open — kimi's drain). **A turn never ends with unconsumed steers** (2026-10-19): the interrupt path drains pending steers before closing — steers pending at Esc keep the turn OPEN (drain + re-arm; the model answers the steer next round); no pending steers closes as before; a second Esc still kills the turn. Esc cancels only the running turn; the UI-side queue is untouched (Ctrl+G is NOT an interrupt — it is opencode's `session.first`, 2026-11-22 ruling).
- **Sessions: NO shared default** (operator ruling 2026-10-17): every no-flag boot creates a fresh `s-YYYYMMDD-HHMMSS` session (`Agent::newSessionId`). `--session NAME` opens a named session; `--resume/-c/--continue` picks the most recent. The active `session_id` drives `Agent::setSession`/`Agent::sessionName`, and the `remember` tool's scope. **cpptui key ordering:** REORDER pipeline events every time: `registered keys` fire FIRST, then the focused widget, then dialogs, then root. If you silently swallow input, the Input's `on_event` returning true for everything is almost always the cause. `Fixed_height`/`fixed_width` are REQUESTS; `width/height` are realized.
- **Output-surfacing contracts (2026-10-08):** the bg-LAUNCH tool result scripts the notification promise ("you will be notified automatically — do NOT poll — end your turn"); the SETTLE notice carries the output tail inline (last 2048 bytes of the ring, spill path in-band when overflowed, registry-formatted); job_output is the optional full-log tool, not a mandatory second read. Subagent results: decoded message text only, bounded 64KiB head+tail with in-band spill, `(subagent returned no output)` guard (the engine's "(no response)" backfill maps to it). **REA executable recovery (2026-12-27):** every truncated/lossy surface ALSO carries the EXACT paging call — the model never invents paging arguments. The shapes: a `delivery.next` FIELD on the shell envelope (stdout's spill takes the field, else stderr's; the sequence shape takes the first spill); a compact JSON `delivery` LINE on lossy job_output reads (between body and status line) and subagent 64KiB-bound spills (after the marker); the settle notice keeps registry prose and appends the in-band line `→ page the full log: read_file <args>`. ONE source for the shape: `deliveryNextForSpill` / `lossyDeliveryLine` / `deliveryPageArgsJson` (src/core/tool_output.h); the page constants ARE read_file's defaults (offset_line 1, limit 1000 — a copied call works). FAIL-OPEN: no spill → no field/line (absence is the contract); caps, spill files and in-band notices are UNCHANGED (additive only).
- **Background jobs (dsh packages/jobs port):** JobRegistry is worker-thread-ONLY — pumped from the top of processAsyncBatch (LlamaClient::setJobPump hook); tools run on the worker; the settle sink delivers the notice to the model — a **STEER into the live turn** when a turn is running (2026-11-11: the model sees the result at the next step boundary, before any prompt queued behind it — a queued turn may depend on it), else a synthetic PromptRequest so an un-awaited settle surfaces as the next user turn (the routing rule: `src/core/settle_route.h`, tested by `tests/test_settle_route.cpp`). The notice's FINAL type is a `developer/message` event in the typed log (the environment speaking, not the operator); until that port lands it rides as a user-role message. The idle mailbox receive parks on JobRegistry::kPumpIdleWakeMs (150ms) while jobs are live — zero-CPU idle preserved when none are. Shutdown kills jobs via the "shutdown" control verb ON THE WORKER (Agent::stop enqueues it before concurrency::stop). Ids are predictable (`shell-N`); the owner session fences access, not secrecy.
- **Streaming transport hardening (2026-09-26/27, stall budget configurable 2026-10-15):** three stacked guards. (1) **Zombie-SSE guard** — LB idle-kills leave sockets half-open mid-stream where `CURLOPT_TIMEOUT` never fires; streaming handles get `CURLOPT_LOW_SPEED_LIMIT 1` + `CURLOPT_LOW_SPEED_TIME` = `Provider::stallTimeoutS` (config `stall_timeout_s`, inference-level default, per-provider override; NIM reasoning TTFB is minute-scale zero-byte silence — the hardcoded 60s rotated away live generations). Intercept at stepInflightHttp: 200 + `CURLE_OPERATION_TIMEDOUT` + streamRequest + sseState + `!gotDone` → rotate once via inline re-arm (`buildAndStartAttempt` → phase=InflightHTTP → return true; `return false` with phase=BuildingBody parks the request FOREVER on a wake that never comes — do not regress this). (2) **Appdata watchdog** — provider keepalives defeat the low-speed guard (the 08:20 kimi-k3 stall): a `stallTimeoutS` deadline clock arms on streaming start and is touched by `SseWriteCallback` on ANY byte off the wire — keepalives INCLUDED; `foldSseEvent` does NOT touch it, so visible deltas are NOT what resets the window (the clock is WIRE-level aliveness, not content-level — a reasoning model legitimately streams silent-thinking stretches, so delta-only touching would rotate away live generations); expiry runs the same rotate-once chain; the deadline folds into the single curl_multi_wait. (3) **Transient-transport rotate/retry** — `isTransientCurlResult()` (connect/recv/send/SSL/timeout/resolve) rotates through the key pool, bounded at 2 retries; honest error envelope only after budget spent.
- **Context gauge is OPENCODE PARITY (2026-12-03):** the status bar shows the LAST response's full occupancy — opencode's `contextUsage()` = input + output + reasoning + cache read + cache write of the most recent assistant message, which for OpenAI-shaped usage is `prompt_tokens + completion_tokens` (reasoning is added only when the provider counts it beside completion, detected via `total_tokens`). `UsageTotals.lastContextTokens` holds it; `noteUsage_` REPLACES it on every response — no monotonic max (the old `peakWindowTokens = max(uncached + cacheRead)` froze the live run at 68% while later prompts reached 238K and could not fall after a compaction). The focused child lane reads its own `lastContextTokens`. Shape changes CLEAR it (`resetContextGauge` on session/model switch; the session path then reseeds from `usage.context_tokens` in `agent_memory`, with legacy `usage.prompt_tokens` as the fallback). A compaction does NOT rewrite the gauge: the last response measured the pre-compaction shape, and the first post-compaction response reports the smaller prompt and the gauge drops to it.
- **The compaction is opencode-shaped (2026-11-11)**: the gate runs BEFORE EVERY request that ships a prompt (the turn's first request, every tool round, every length-continue — `LlamaClient::compactIfNeeded`), the ceiling is `window - max(15% of the window, 16000)` (85%; the old `budget - reserved - 65536` shape fired at 68.75%), and the verbatim tail is a TOKEN budget (opencode's `keep.tokens` = 15000, CAPPED by the window's free space — `compactionKeepTokens` — or the tail swallows every message and the compaction can never fire) that starts at a user message — not a row count. The operator knob is `inference.compaction_buffer_tokens` (0 = the 15% share).
- **Reasoning display (opencode format):** live header `∴ Thinking[: title] · N tok` (braille spinner icon in theme.primary + dim label, animated on the 250ms uiTick), settled header `∴ ± Thought: <title> · <duration>` (the ∴ marker flips to the settled 3-byte form). `/thinking` toggles. The body is FULL live markdown (no tail cap) — carried by the vendored `content_version_` wrap cache; the dirty-flag contract (MessageBuffer-style, qt-irc-test port) gates re-render so streaming reasoning costs O(new bytes), not O(turn²). NO timer-driven TUI rendering beyond the spinner.
- **Per-run logs:** `nexus-agent-<epoch>.log` per process (the old shared append log interleaved concurrent runs and made E2E debugging ambiguous).
- **`shell` tool threat model:** fork+execvp with argv arrays only — never `system()`/`sh -c`. Keep it that way. Hardening (2026-09-24, dsh shell port): staged process-group kill (SIGTERM at the 60s timeout, SIGKILL after 2s grace — a TERM-trapping child cannot hang the tool); per-stream tail-retention (stdout 256KiB / stderr 64KiB in memory) with a complete-stream spill file kept when truncated and its path surfaced in-band (`[output truncated; full output: P]`) plus envelope fields; independent first-cause fields in the JSON envelope (`timed_out`, `timed_out_ms`, `signal`, `markers[]` — a run that trapped TERM and exited 0 still reports the interruption); `NEXUS_*` env entries scrubbed from children before exec (child-side unsetenv loop). Tests use the `NEXUS_TEST_SHELL_TIMEOUT_S` seam for kill-path coverage without 60s waits.
- **A re-arm needs a WAKE SOURCE (2026-12-10):** the dispatch loop's single blocking wait (`processAsyncBatch`) wakes on the mailbox eventfd, the curl sockets, the live job/subagent pipes and real deadlines — a request parked at `phase=BuildingBody` has NO curl handle in the multi, so it contributes NONE. Every re-arm site (the steer-at-turn-close drain, the operator-cancel drain, the context-overflow salvage, the abort path) sets `phase=BuildingBody` and returns, so it MUST cap the wait: the wait budget is forced to **0** whenever a request is parked at `BuildingBody` (the next `pumpCore` kicks it in block 3). Before this guard, a steer that landed during the FINAL request parked the agent for the 1-hour safety net: the UI stuck busy and the operator's next prompt stuck in the queue. The analysis + the live before/after: `plans/reference-notes/steer-at-turn-close-rearm-stall.md`; the test: `tests/test_steer_rearm.cpp` (ctest `steer_rearm`). **A new "kick me again" path needs no new wake — the guard covers it — but it must never park OUTSIDE `BuildingBody`.**
- **Plugin globals are published/consumed ATOMICALLY (2026-12-08; the TYPE hardened 2026-12-11):** a plugin's injected collaborator lives in a file-local `nexus::PluginOwner<T>` (`src/tools/tool_abi.h`); the host re-publishes it on the UI thread (`ToolManager::pushStateToPlugins` — NO `mutex_` — while `executeTool` HOLDS `mutex_` across the whole plugin execution) while the worker may be reading it. The trap: `g_ctx->method()` on a **non-const lvalue** `shared_ptr` makes NO temporary copy → no refcount protection → the object can be freed under the reader (a use-after-free — the `history` tool's segfault). **`PluginOwner<T>` has NO `operator->`** — so the trap is a COMPILE ERROR (the compiler is the oracle; a grep guard can be defeated by a COMMENT and violated the operator's no-string-matching rule). Publish with `g.publish(v)`, consume with `g.acquire()` (the atomic load returns a COPY that holds a reference) — NEVER call a method through the injected owner itself. The ABI setter signature is unchanged (`void(*)(std::shared_ptr<T>)` ✓ — the host's `dlsym` contract ✓). All EIGHT holders are converted (the 2026-12-11 audit's D2 finding: `tool_job_list`/`tool_job_kill`/`tool_job_output`/`tool_shell`/`tool_skill` had survived the first fix untouched ✓). The race analysis is `plans/reference-notes/plugin-abi-shared-ptr-race.md`; the pin is `tests/test_tool_abi_atomic.cpp` (the compile-time `static_assert` guard ✓ — reintroducing `operator->` BREAKS THE BUILD ✓).
- **The subagent status surface (2026-12-08):** `subagent_status` is a DEDICATED tool (not an `action` on `subagent` — the engine groups ≥2 same-round `subagent` calls into one parallel wave). It reads `SubagentRunner::statusSnapshot()` — the runner's IN-MEMORY registry, on the WORKER thread (same thread as the tool call → no lock). The answer is O(children), NEVER O(history): no DB read, no transcript fold. The registry is registered at `prepChildSession` — the ONE place a child session id is minted — so it covers the sequential, parallel-wave AND background paths. Bounded by construction: the progress tail keeps the LAST 4 KiB per child (`kStatusProgressCap`), the settled ring keeps the newest 16 terminal rows (`kStatusSettledRingCap`), and the live rows mirror the live children. State vocabulary: `queued` / `running` / `settled` / `failed` / `cancelled` (honest to THIS codebase — "settled" means the child's engine finished, not that the answer was good). NOT on the MCP serve surface (that host never seeds a runner).
- **A status row is NEVER left non-terminal (2026-12-11):** the child's terminal transition is an explicit call, but a child's drive can UNWIND (an exception from the engine, a sink callback, an allocation failure) before reaching it — and the engine dies with the stack, so the row would say "running" FOREVER. `SubagentRunner::StatusGuard` (RAII) closes that hole: it marks the row `failed` during unwinding unless a terminal state was committed explicitly. It covers the queued interval (`prepChildSession`), the promotion (`pumpBackground`), the parallel wave (`runParallel`) and the per-child pump. A new dispatch path that drives a child MUST hold a guard (or commit a terminal state) — the test is `test_status_guard_exception_safety` (ctest `subagent`).
- **The plugin binaries are UNTRACKED build artifacts (2026-12-25 operator ruling).** `tools/lib/libtool_*.so` (19) are gitignored; CMake's POST_BUILD step copies the freshly built ones in on EVERY build, so they always match the sources just built and the staleness class is gone (a committed .so lagging its sources bit three times: the skill/think refresh, the think-tool rebuild, and `libtool_shell.so` lagging the background-sequence work). Do NOT re-add them to git and do not hand-edit them. The cost: a fresh clone needs `cmake --build build` before the first repo-root run (the gate discipline already implies building before running).

## Code style

- **Documentation comments are Doxygen-style (`///` or `/** */`) ONLY** (operator
  decision, 2026-10-02). New/edited doc comments use `///` for members and
  `/** */` for file/method banners; free-form `//` remains fine for inline
  rationale but NOT for interface documentation. Existing comments convert
  opportunistically when their file is touched for other reasons — no
  bulk-rewrite commits.
- **Comments carry CONTRACTS ONLY — no commentary** (operator rule,
  2026-12-29; precedent `8a1d184` "retire the incident narration, keep the
  contracts"). FORBIDDEN in code comments: claims about another project's
  behavior ("X does/doesn't do Y"), operator/ruling/paste references,
  incident narration, history, justification. **Rulings, decisions and
  history go in their own files** — plans/ docs, memory, this file — never
  inline in code. A comment MAY carry the invariant as the code stands
  (thread-safety, ownership, units, lifetime, the non-obvious WHY). Test:
  if the comment narrates WHO decided or WHAT changed — cut it.
- Follow the existing style: 2-space indent, `#ifndef` include guards (`NEXUS_*_H` / `AGENT_*_H`), Google-ish naming (classes `CamelCase`, methods `camelCase`, members `trailing_underscore_`).
- Heavy header comments are the norm — every non-trivial file and most public methods carry a contract comment (thread-safety, ownership, units). When you change behavior, update the comment; when you add a method, document its thread-safety and lifetime contract.
- Concurrency rules are documented inline (mutex guards, snapshot-at-entry patterns). Preserve them: e.g. curl/network calls must not be made while holding `LlamaClient::mutex_`.

## Testing

- Tests live in `tests/`, use no framework — plain `main()` with asserts — and are registered with CTest via `add_test`. They are **offline by contract**: no TUI, no outbound network, no third-party endpoints. The few that need an HTTP peer (the async dispatch-loop regressions) start a **loopback** fake server on 127.0.0.1 and tear it down with the test — never a real provider, never a shared port.
- Test binaries are `EXCLUDE_FROM_ALL`; build them with `cmake --build build --target tests`.
- Each test compiles only the translation units it needs (header-only components like `tool_call_parse.h` and `context_compaction.h` are tested standalone).
- When adding/changing core logic, add or extend the matching `tests/test_*.cpp` and wire it into `tests/CMakeLists.txt`.
- **Clean build + ALL tests green before EVERY commit** (2026-09-22, hard
  rule after a red commit slipped through; `rm -rf` retired 2026-10-18 —
  `--clean-first` is the equivalent): `cmake --build build --clean-first
  --target tests && cmake --build build && ctest --test-dir build`
  — all pass or the commit does not happen. Partial builds hide
  header-only changes. ALWAYS pass `-G Ninja` on fresh configures (2026-09-24: a gate without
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
- `--mcp-serve` exposes those same user-privilege tools to whatever process spawned us (stdio trust boundary = the parent client; it is operator-installed, same posture as the TUI). The serve host opens the SAME SQLite store the TUI writes and hands the shared ContextManager to the plugins, so `remember` (KV read/write) reaches the live memory — an external client CAN write the agent's durable memory. SQLite is the concurrency boundary (2 writers; WAL + busy_timeout). `mcp.expose` exists so an operator can ship a read-only surface if they choose.
- Inbound `mcp_servers` (Stage 2) spawn operator-configured processes with the user's privileges — argv-only execvp, never a shell string; child env = parent minus NEXUS_* plus configured entries. `allow` gates which external tools reach the model; `enabled:false` skips a server wholesale. No keys, no DB writes on this path.
- External MCP tool descriptions/schemas are UNVETTED text from the configured server: they land in the model-facing catalog verbatim (prompt-injection surface — servers are inside the operator trust boundary, same as `tools.json`) and their schemas are validated with regex `pattern` keywords STRIPPED (hostile patterns are a worker-stall/ReDoS surface; type/required/properties checks still apply).
- Tool-path invariant: dlopen is the ONLY path for compiled tools (.so via tools.json); `ToolManager::registerVirtualTool` is the ONLY host-side path (MCP externals). No third path may appear.
- `ContextManager::backupDatabase` must succeed before destructive operations; treat a failed backup as a veto.
