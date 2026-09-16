# Streaming + Reasoning ("Thinking") + Native Tool Calls + Small-Screen — Living Spec/Plan

**Status:** IN PROGRESS. Living document — update this file as phases land.
**Started:** 2026-08-31
**Scope:** `LlamaClient` sync `generate()` path + `build_request_body` + `provider.h` + TUI (`main.cpp`) + tests. The async libcurl-multi path (`processAsyncBatch`) is untouched.
**Blueprint:** `qt-irc-test` design `docs/superpowers/specs/2026-07-22-llm-reasoning-vis-streaming-design.md` and plan `docs/superpowers/plans/2026-07-23-llm-reasoning-vis-streaming-implementation.md` (written for the bot, never shipped — we port the design here, adapted: IRC routing → TUI display).
**Standing constraints:**
- No distill/condense; the only extra LLM call is the context-compaction summarizer (uses `generateRaw`, main pool, plain prose).
- cpptui VENDORED in-tree at `third_party/cpptui/` (upstream pinned commit `9543ee3` + local patches, logged in `third_party/cpptui/README`; INTERFACE target, no FetchContent); widget mutation only on the UI thread via `App::post`.
- Live-verified NIM facts (pkimi-cli `Chat.pmod`): `stream:true`+`response_format` keeps the model schema-bound per-delta and reassembles into the strict envelope; `delta.reasoning_content` arrives when thinking is enabled.
- Operator directive: tool-call wire shape should mirror **OpenAI native** tool calls so providers with native support are seamless (`getToolsJson` already emits exact native shape: `[{type:"function", function:{name,description,parameters}}]`).

---

## 1. Problems

1. **"Stuck on thinking"** — reasoning-model turns take minutes (observed 3m23s for "hello") with zero UI feedback. SSE + `reasoning_content` exists but is discarded (`"stream":false` hard-coded, full-body parse only).
2. **Prompt/output invisible when the virtual keyboard displays** — terminal shrinks; fixed chrome doesn't adapt.
3. **Manual tool-call contract only** — tools taught via the system prompt, calls emitted inside the `{messages,tool_calls}` envelope. Providers with native function-calling can't use it; there's no config knob.
4. **Thin tests** — only `context_manager` + `tools` were ported from qt-irc-test; rotation/retry/body-shape/parse guards were left behind.

## 2. Design

### 2.1 SSE adapter layer (`src/core/sse_adapter.{h,cpp}`)
Port the qt-irc-test blueprint nearly verbatim:
- `SseEvent { kind: content_delta | reasoning_delta | tool_call_delta | done | error; content; toolName; errorMsg }`.
- `class SseAdapter { feed(bytes,n,out); finish(); accepts(status, contentType); }`.
- `makeAdapter(name)`: `"openai"` (baseline; content + `reasoning_content` + `reasoning`), `"nim"` (forwards to openai — drift isolation), `"anthropic"` (stub → accepts=false so caller falls back).
- Partial-frame buffering across `feed()` calls; CRLF normalization; `[DONE]` terminus; `finish()` flushes the tail.

### 2.2 Request side
- `Provider` gains: `bool sendStream = true;` (config `send_stream`), `bool sendNativeTools = false;` (config `send_native_tools`), `std::string sseAdapter = "openai";` (config `sse_adapter`).
- `buildRequestBody(p, messages, tools, responseFormat, toolChoice)`:
  - `"stream" = p.sendStream` (was hard-false).
  - If `p.sendNativeTools && tools non-empty` → emit `tools` + `tool_choice:"auto"|"none"`. The legacy text remains the default (`send_native_tools:false` → no native fields, manual envelope contract unchanged).

### 2.3 Transport (`performWithRotation`, sync path)
- Per-attempt: when `provider.sendStream`, `buildAndStartAttempt` swaps WriteCallback→`SseWriteCallback` on a per-attempt `SseState` (adapter + accumulated content/reasoning/tool_calls + usage).
- On completion: synthesize the non-streaming-shaped body `{"choices":[{"message":{"content":<acc>,"reasoning_content":<acc>,"tool_calls":[...]}}],"usage":{...}}` so the entire existing parse/validate/nudge/tool-loop code path is reused unchanged.
- Deltas reach `LlamaClient::StreamSink` (`setStreamSink(onReasoning, onContent)`); called on the agent worker thread; UI marshals via `App::post`.
- Fallback (spec §5d): HTTP 415 or `!adapter->accepts(...)` → retry once this attempt non-streaming (local provider copy, `sendStream=false`).

### 2.4 Native tool calls (seamless mirroring)
- `generate()` passes `toolManager_->getToolsJson(true)` + `toolChoice` to `performWithRotation` (they're no longer ignored).
- The existing native-`tool_calls` branch (llama_client.cpp final-branch around the `message["tool_calls"]` reshape) already adapts them.
- When the parsed batch came from native `message.tool_calls`: the assistant echo uses `role:"assistant"` with the original `tool_calls`, and results go back as one `role:"tool"` message per call with `tool_call_id`. Envelope-mode batches keep today's `content` echo + user-role "Tool results:" message. (Per-batch flag, since rotation can switch providers between attempts.)

### 2.5 Reasoning display (TUI)
- First reasoning chunk of a turn: insert dim italic `thinking…` paragraph; subsequent chunks update it (coalesced ~60ms).
- When content starts or the turn completes: collapse to one dim line `thought for <sec>s — <chars> chars`.
### 2.6 Live reply extraction
- As `content` (envelope JSON) accumulates, incrementally extract `messages[0].message` (JSON-escape-aware) into a live `◆ agent` paragraph; the final parsed envelope replaces it (today's ReplyChunk path, unchanged).

### 2.7 Small-screen adaptation
- File-tree sidebar auto-hidden when the terminal is narrow (cpptui `set_responsive`/Small), prompt (fixed 3) + status (fixed 1) always survive.

### 2.8 Tests (port from qt-irc-test + new)
| Binary | Source | Notes |
|---|---|---|
| `test_build_request_body` | ported + updated: `stream`/`native_tools`/`sse_adapter` cases | replaces `test_stream_always_false` |
| `test_tool_call_parse` | ported | envelope + native entries |
| `test_context_compaction` | ported | unchanged logic |
| `test_api_key_rotator` | ported | pure logic |
| `test_http_retry` | ported | mock transport |
| `test_sse_adapter` | NEW | partial frames, CRLF, `[DONE]`, reasoning both shapes, usage |

## 3. Implementation checklist

- [x] **P1 tests ported**: `test_tool_call_parse` (15), `test_context_compaction` (7), `test_api_key_rotator`, `test_http_retry`, `test_build_request_body` (extended: stream gate, native-tools emission)
- [x] **P2 SSE adapter**: `sse_adapter.{h,cpp}` + `test_sse_adapter` (15 cases)
- [x] **P3 transport**: `Provider.sendStream/sendNativeTools/sseAdapter` + config/schema parse, `buildRequestBody(stream)` param, sync `performWithRotation` SSE branch (`SseState`, sink fan-out, synth body, one-shot non-streaming fallback on unusable/415)
- [x] **P4 agent/UI**: `ReasonChunk`/`TextChunk` events, thinking panel (live dim block → collapses to a one-line "thought for Ns — M chars" when the turn ends), live reply paragraph (incremental JSON-string extraction), tool-activity lines (`· tool:`), 80ms flush coalescing, per-paragraph wrapped-height `fixed_height` (fixes ScrollableVertical flex clipping)
- [x] **P5 native tool calls**: `getToolsJson` native array ships when `send_native_tools:true`; native batches echo with assistant `tool_calls` + one `role:"tool"` message per call keyed by `tool_call_id`
- [x] **P6 small screen**: sidebar moved into a `Horizontal` container with `set_responsive(false,true,true)` — auto-hides below 80 cols
- [ ] **P7 full build + ctest + manual verify** (build + 10/10 ctest green as of 2026-09-16; the interactive manual matrix — streaming live, thinking collapse, narrow-terminal sidebar, native-tools toggle — is still outstanding)

## 6. Phase 2 (added 2026-09-02): model picker, tools, sessions, memory

### What landed

- **cpptui discovery tour** of `build/_deps/cpptui-src/cpptui.hpp` (all our model-picker bugs):
  - `Dialog::open()` is self-registering (needs `App*` in ctor).
  - cpptui layouts DO NOT map `fixed_width/fixed_height` onto width/height — plain `Dialog` renders 0×0 unless we set both manually (my bug).
  - App event pipeline: `registered keys` (fire FIRST) → focused widget → dialogs → root.
  - Because of the register-first order, a keyboard-driven model picker must NOT funnel the focused `Input` through the global pipeline; `Input::on_event` eats every keystroke when focused (`return true` even for arrows).
  - Scrollable containers need `fixed_height` (else unfixed widgets divide by flex = 1 row each).
- **Model picker (`/models`)**: `PickerDialog` (in `src/main.cpp`) wraps Dialog+ScrollableVertical+Buttons with per-row callback; remembers selection state (selected index + `layout()` scroll-to-fit on each arrow press); Esc closes; terminal-sized cap (`min(n+2, sz.y-6)`).
- **Tools added** (`src/tools/builtin_tools.cpp` + `src/tools/agent_tools.h`):
  - `shell, read_file, write_file, edit_file, glob, grep, web_search, todo` — all were already there
  - `think {thought}` — reasoning scratchpad
  - `ask_user {question}` — blocks the agent worker on a promise; the UI answers → mailbox `AnswerAsk` → agent's promise fulfilled → turn resumes
  - `remember {action,set?|get?|list|clear, key?, value?}` — session-scoped key/value persistence in `agent_memory` table; values survive restarts/compaction
- **Sessions** (`src/core/context_manager.cpp`, `src/agent.{h,cpp}`, `src/main.cpp`):
  - `sessions` table: primary key, `last_used` timestamp
  - `--session NAME` / `--session=NAME` CLI flag: use (and create) the named session
  - `--resume` / `--continue` / `-c`: pick the most recent session from the table
  - `Agent::setSession(name)`: update `llama_->setSessionId` + rebind remember-tool scope
  - `/sessions` slash command (only session *listing* is wired; switching via the TUI comes later)
- **TUI fixes (in this same pass)**:
  - Registered key handlers: `consume=false` when we can't be the event consumer (Kimi dialogs own Enter/Esc); bail out explicitly when a dialog is open.
  - Unfocus manager-side when the picker opens → dialog gets keys; track `on_close` to restore.
  - Interrupt: added `LlamaClient::cancelCurrent()` + `CURLOPT_XFERINFOFUNCTION` progress callback for ESC/Ctrl+G mid-generation.
  - Send-now: Ctrl+S posts the current input without clearing the line.
- **Memory system surface** (separate from the session table): `remember` tool writes into `agent_memory` (key+value+updated_at). `session start re-injection` not yet wired — the "automatic memory restore at turn start" step is what's planned next.

### What's still open (next session)

1. ~~Memory reload~~ **DONE**: `Agent::refreshMemorySystemBlock()` pulls `agent_memory` rows into the system-prompt preamble; called at construction (default session) and on every `setSession()`/`startWithSession()`.
2. ~~Session UI~~ **DONE**: `/session <name>` (or `/session new` for a fresh timestamped session) direct switch + `/sessions` picker (PickerDialog over `ContextManager::listSessions()`).
3. **Session continuation on the wire**: `--resume`/`--session` pick the history correctly; the cached compaction summary prefix for a resumed session still needs re-written on first turn (low priority — only matters for very-long resumed sessions).
4. **The Qt harness is the distant goal**: everything in this phase was adapted from `qt-irc-test` — the eventual "`--gui`" binary that merges `qt-irc-test`'s GUI with nexus-agent's conversation handling is on the whiteboard.

### CPU idle-spin fix (Phase 2.5)

cpptui's event loop does `needs_render = true` after **any** timer callback fires, so a permanently-armed `add_timer(80, flushFeed)` forced a full-screen repaint 12.5×/sec even when idle (the ~10% CPU Termux complaint). Fix: the flush timer is now armed only while a turn runs (`BusyChanged(1)` → `startFlush()`; `BusyChanged(0)` → `stopFlush()`). Idle CPU measures 0.0%. Streaming token counters / spinner still update because the timer exists exactly for the duration of the turn.

### cpptui key rules (please don't grep-rewrite this again)

- `App` event pipeline: `registered keys` → `focused widget` → `dialogs` → `root`. Key events ONLY.
- `Dialog` ctor takes `App*` (registers itself); `Dialog::show()`/`hide()`/`layout()`/`render()` drive visibility.
- Layouts: `width/height` live on the widget itself, NOT in the container. `fixed_width/fixed_height` are requests.
- `ScrollableVertical` scrolls when focused, never clamps its scroll_offset on shrink; follow tail = `scroll_offset = max(0, content_height - height)`.
- `Input` handles ALL key events when focused (returns true) — if a dialog is open, blur the input field (or park focus elsewhere) or keystrokes vanish.
- Toolbar/status: fixed_height=1. Files pane: `Horizontal` + `set_responsive(false,true,true)` paths it out under 80 cols.

## 4. Risks
- A provider rejecting `response_format`+`stream:true` → set `send_stream:false` per-provider.
- A native-tools provider ignoring envelope `tool_calls` for interim text — interim messages persist; final reply parses either way (both branches handled).
## 5. Verification
`ninja -C build` clean, `ctest --test-dir build` green, manual TUI run: reasoning streams live, reply grows live, thinking collapses, sidebar hides on narrow terminals, native tools toggle works against a native-capable provider.
