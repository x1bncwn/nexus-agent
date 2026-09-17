# Interface (TUI) Improvements Plan

**Status:** DRAFT
**Started:** 2026-09-03
**Scope:** `src/main.cpp` (TUI) + `src/agent.{h,cpp}` (AgentEvent surface) + `src/core/context_manager` (sessions) only. No transport/LLM changes.
**Builds on:** `plans/2026-08-31-streaming-reasoning-and-small-screen-design.md` — P1–P6 shipped; P7 (manual verify) and Phase 2 open items remain.

## Current interface (baseline)

- Single-screen TUI (cpptui): file-tree sidebar (auto-hidden <80 cols) | transcript (`ScrollableVertical`) | fixed prompt box (3 rows) | 4-section status bar (spinner · model · tokens · hints).
- Live turn rendering: thinking block (live dim text → collapsible one-line summary, F4/Ctrl+T global toggle), live reply paragraph (incremental JSON-envelope extraction), tool-activity lines (`· tool:`), 80ms flush coalescing, per-paragraph wrapped-height refit on resize.
- Keys: Enter send, Ctrl+S send-now, Esc/Ctrl+G interrupt, PgUp/PgDn scroll, F4/Ctrl+T thinking toggle. Mouse wheel forwarded to transcript.
- Slash commands (all inline `if (text == ...)` in the Enter handler): `/help`, `/quit` (`/q`), `/model <name>`, `/models` (picker dialog), `/init`, `/compact`, `/session <name>` (also `/session new`), `/sessions` (list + switch via `Agent::setSession`). `/help` is a manually maintained string that already lists these.
- `ask_user` questions reuse the input line via `pendingAsk` atomic; `remember` KV is session-scoped and re-injected at session start/switch via `Agent::setSession` → `refreshMemorySystemBlock()` (appends a `# Session memories` preamble to the system prompt).

## Goals

1. Finish Phase-2 leftovers (session UX, memory seeding) — they're interface work.
2. Slash-command discoverability and consistency.
3. Better busy/interrupt/tool feedback.
4. Transcript ergonomics (scrolling, search, copying).
5. Small-screen polish beyond the sidebar.

## Phases

### P1 — Command infrastructure
- [x] Extract slash-command dispatch out of `onEnter` into a table: `{name, aliases, usage, handler}` — shipped as `kSlashCommands` (main.cpp:1194); dispatch loop at 1403; `/help` renders from the table (1359-1361).
- [ ] Tab-completion for `/` commands in the input (cpptui Input has a completion hook; complete command names and `/model <name>` args).
- [x] Unknown-command feedback — shipped (main.cpp 972–978): leading-`/` text matching no command is rejected with `·error unknown command: <text> (try /help)` instead of silently going to the model as a prompt. Closest-match suggestion remains a nice-to-have.

### P2 — Sessions & memory (finish the one remaining gap)
- [x] `/sessions` list + switch — already shipped (main.cpp 780–802, plain listing → `agent.setSession(id)`).
- [x] `/session <name>` (and `/session new`) — already shipped (main.cpp 758–776).
- [x] Memory seeding — already shipped: `Agent::setSession` → `refreshMemorySystemBlock()` assembles a `# Session memories` preamble from `ctx_->listMemories()` and re-injects it into the system prompt (agent.cpp 123–135).
- [x] `/session delete <name>` — shipped (main.cpp 874–897); the active session is protected via `ContextManager`'s `protectedSessionId` param (passed `agent.sessionName()`), so live agent state is never orphaned. Listed in `/help`.
- [x] `/sessions` as a `PickerDialog` — shipped (main.cpp 898–944); keyboard Up/Down/Enter selection works via `dlg->rows`/`dlg->actions` shared pick action.
- [ ] Resume UX: when `--resume` is used, print which session was picked on startup.

### P3 — Turn feedback
- [x] **Status-bar token meter (P1 carryover)** — SUPERSEDED 2026-09-16: the gauge now reports *total prompt occupancy* (`lastInputTokens + lastCacheReadTokens`, main.cpp:548) over the model's catalog-resolved window — stable within a turn, no cache-hit oscillation — plus cumulative session `in <X> out <Y>` counters restored to the bar. A per-session usage snapshot persists in `agent_memory` KV and seeds the gauge on resume (no more `0 (0%)` on a continued session). `token_accounting.h` still honours both top-level and `prompt_tokens_details.cached_tokens`. Test: `tests/test_token_accounting.cpp`.
- [ ] Interrupt robustness: after Esc/Ctrl+G, distinguish "cancelled" from "error" in the transcript (dedicated `·cmd interrupted` line instead of an error envelope).
- [ ] Tool activity detail: `· tool: edit_file(path)` lines currently show the tool; add one-line result summary (ok/fail + duration) so long tool runs aren't silent.
- [ ] Ask-question affordance: when `pendingAsk` is set, change the prompt border title to ` answer ` and status-bar section to `awaiting answer` so the user knows the input is an answer, not a prompt.
- [ ] Spinner/elapsed time: status bar shows seconds elapsed while busy (data already available via `turnStart`).

### P4 — Transcript ergonomics
- [ ] Search: `/` (or Ctrl+F) opens a search line; highlights matches, n/N jumps; implemented as a filter pass over transcript children with style override, no new widget types.
- [ ] `Home`/`End` keys: jump to top / bottom (End re-engages `followTail`).
- [ ] Copy-friendly mode: `/plain` re-renders the last turn without box-drawing/dim styling for terminal-selection copy.
- [ ] Collapse long tool outputs: tool result blocks over N rows render collapsed to 3 lines with `(F4-style) expand` hint.

### P5 — Layout & small screens
- [ ] Status bar wraps: below 80 cols, drop hints section and token totals (keep spinner + model).
- [ ] Prompt box: multi-line input option (Enter sends, Alt+Enter inserts newline) — requires `fixed_height` growth and refit; gate behind a config flag, default off.
- [ ] Sidebar toggle key (Ctrl+B) to force show/hide regardless of width.

### P6 — Verification
- [ ] `cmake --build build` clean; `ctest --test-dir build` green (interface changes shouldn't touch core logic — if they do, extend the matching `tests/test_*.cpp`).
- [ ] Manual matrix: narrow terminal (<80 cols) · long session (scroll + search) · interrupt mid-stream · ask_user round-trip · session switch with memory seed.

## Risks / constraints

- cpptui event order (registered keys → focused widget → dialogs → root) — every new key binding must opt out when a dialog is open (`consume=false` + bail), per AGENTS.md.
- All widget mutation on the UI thread via `App::post`; worker-thread events must never touch widgets directly.
- `ScrollableVertical` never clamps `scroll_offset`; tail-follow must be re-derived on every flush (current pattern works — don't break it).
- Keep slash handlers mailbox-based (fire-and-forget into the worker
  mailbox — `nexus::PromptRequest` since the 2026-09-17 curl-multi M1
  refactor; the old `AgentInboxMsg` is deprecated); no new threads.
- Keep it stupidly simple: no new dependencies, no config-schema changes except the P5 multi-line flag.
