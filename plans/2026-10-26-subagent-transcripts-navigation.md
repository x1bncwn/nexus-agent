# Background Subagents + Per-Child Transcripts + Navigation — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Background subagents whose full transcripts (reasoning + tool calls + replies) stream into per-child buffers, navigable with an opencode-style ctrl+x picker — plus the memory-seed context bootstrap for spawns.

**Architecture:** The child becomes a first-class UI lane. The engine: a `ChildEvent` stream (reasoning/text/tool events tagged with the child session id — currently suppressed) + a worker-side `SubagentRegistry` (the JobRegistry pump pattern) so background children progress between parent requests and settle via the established next-user-message contract. The UI: per-child `TranscriptBuffer`s always receiving (the store-selects pattern — opencode `data.ts:960-964`), one FOCUS deciding which buffer renders; ctrl+x opens the tree picker, arrows navigate, Esc returns to the parent. The bootstrap: spawn with [checkpoint summary + distilled facts] instead of the raw history copy.

**Tech Stack:** C++17, the existing TranscriptBuffer/TailScroll/mbuf painters (parameterized), SQLite child sessions (already exist: `<parent>-sub-<seq>`), the JobRegistry pump contract.

**Spec:** Operator request 2026-10-26 ("background subagent, subagent transcript including tool calls and reasoning, navigate like opencode ctrl+x+down then navigation keys"). Reference contracts: the opencode subagent UX study 2026-10-26 (fresh child sessions with parentID, per-session event routing, the composer/picker, ctrl+x leader + down toggle + up return-to-parent, children never typed into, click-to-navigate affordances) + `plans/reference-notes/deepseek-harness.md`. Consumes: `plans/2026-10-26-memory-distill-port.md` (the facts tables) + the compactions checkpoint (landed).

## Global Constraints

- C++17, no new dependencies; the actor ruling: NO new threads — background children ride the worker's union pump (the JobRegistry pattern: pumped at processAsyncBatch top, never their own thread).
- Doxygen comments only; no banners. Clean gate before every commit; NO commits without operator approval.
- Child sessions ALREADY exist in SQLite (`<parent>-sub-<seq>` + conversation_history rows) — this plan ADDS the streaming/routing/UI, not the storage.
- The steer pin, thought two-event anchor, and replay machinery are per-buffer invariants — the child painters must not regress them.
- Every UI change live-tested (tmux + fake server) before commit; `MODE=subcall` extended, never broken (existing subagent tests pin it).

## Review Focus

1. A background child keeps streaming while the parent runs its OWN next turn — both event lanes interleave without cross-talk (Task 2's pump + Task 3's routing).
2. Navigation mid-stream: focusing a live child shows its reasoning/tools updating in place; Esc returns to the parent transcript EXACTLY as it was (scroll position + pin preserved) — Task 4's focus swap must not clear/re-layout the main buffer.
3. Settle ordering: the notice (next-user-message) arrives after the child's final row painted in ITS buffer; the parent's tool row flips state (Task 2).
4. Crash/restart: children die with the process (accepted — record the ruling); their transcripts persist via child-session rows and replay coarse; no zombie pump state.
5. The bootstrap changes ONLY the child's seeded context — the parent's history copy path stays for `subagent.seed: "history"`.
6. Depth gate unchanged: background children still lack the subagent tool (structural).

---

### Task 1: The child event lane (engine)

**Files:** `src/core/llama_client.h` (the sink shape), `src/tools/subagent.{h,cpp}` (wire the currently-suppressed sinks + tag the forwarder), `src/agent.{h,cpp}` (the forward type).

**Interfaces:**
- `struct ChildEvent { enum Kind { Reason, Text, ToolStart, ToolEnd, Settled }; Kind kind; std::string childSession; std::string text; /* tool fields as ToolEvent */ LlamaClient::ToolEvent tool; };`
- `SubagentRunner::setChildEventSink(std::function<void(const ChildEvent&)>)` — beside the existing toolEventForwarder (kept for the inline rows during the transition; both fire).
- The child LlamaClient's reason/text sinks (suppressed today, subagent.cpp `setStreamSink`-adjacent) become ChildEvent emitters; the child's tool events gain the childSession tag.
- `Agent::forwardChildEvent(const ChildEvent&)` — the UI-lane forward (the forwardToolEvent pattern, agent.cpp:132).

- [ ] **Step 1:** Failing test in `tests/test_subagent.cpp` (extend; the harness already covers the child path via `testApiUrl`): spawn a child against the fake server with `MODE=subcall`; assert the ChildEvent sink observed Reason → ToolStart/ToolEnd → Settled, each tagged with the child session id, in order. **Step 2:** run → FAIL (no such sink). **Step 3:** implement. **Step 4:** PASS. **Step 5:** commit line: `feat(subagent): the child event lane — per-child tagged Reason/Text/Tool streams`.

### Task 2: The background registry + settle contract (engine)

**Files:** `src/tools/subagent.{h,cpp}` (runBackground + the registry), `src/core/llama_client.cpp` (the pump hook at processAsyncBatch top, beside the job pump), `src/agent.cpp` (the tool result contract).

**Interfaces:**
- `std::string runBackground(std::vector<ChildRequest> children, std::string& error)` — registers children in the registry, returns IMMEDIATELY; the parent's tool result: "background: N subagent(s) launched (<session ids>) — you will be notified automatically when they finish; the notice carries the result tails. Do NOT poll."
- `SubagentRegistry::pumpOnce()` — one union-poll iteration over live background children (the existing runParallel pump extracted into a resumable step); wired at the async-batch top beside `JobRegistry::pump` (the idle wait extends to child fds while children live — the JobRegistry kPumpIdleWakeMs pattern).
- Settle: each finished child emits `ChildEvent::Settled` + the established next-user-message enqueue (the job-settle contract: one PromptRequest per settled child carrying the result tail).
- Cancel: the parent's interrupt kills registered children (the cancel atom the pump checks).

- [ ] **Step 1:** Failing test: background spawn → the parent's subagent tool returns immediately (child still registered); one pump cycle advances the child; settle enqueues the notice (assert via the fake server's subcall two-pass shape). **Step 2:** FAIL. **Step 3:** implement. **Step 4:** PASS. **Step 5:** commit: `feat(subagent): background registry — union pump + settle notices + cancel`.

### Task 3: Per-child transcript buffers + routing (UI)

**Files:** `src/main.cpp` (the painter-kit parameterization + the child buffer registry + the recording session override), `src/tui/transcript_buffer.h` (no change — instances, not the class).

**Interfaces:**
- The painter kit (appendLine/appendLineInner/addGutterRow/addAgentRow/collapseThinking/…) moves behind a `TranscriptCtx { TailScroll* scroll; std::string recordSession; }` — ONE kit instance for main, one per live child. The lambdas capture the ctx (the mechanical refactor: every painter body's `transcript->`/`recordTranscript` references go through ctx).
- `std::map<std::string, TranscriptCtx> childLanes;` — created on the child's first ChildEvent (lazily, opencode's draft-materialization), keyed by child session.
- Child events route to the child lane's painters — Reasoned text paints the thinking trio, tools paint the gutter rows — with `replayingTranscript`-style guards; the RECORD lane stamps the CHILD session id (the recorder writes child-session `transcript_events` — child transcripts become replayable via `--session <child>`).
- The main transcript keeps the existing inline affordance rows (`● subagent(desc)`) for FOREGROUND children; background children paint a `● ↳ subagent(desc) — running` row that stays until settle.

- [ ] **Step 1:** Failing live test (extend `scripts/loadtest/e2e_*` or a new `e2e_subagent_lane.sh`): background spawn → the child lane exists in the pane's child session DB rows (reasoning + tool events recorded under the child session). **Step 2:** FAIL (nothing records). **Step 3:** implement. **Step 4:** PASS + the steer-pin/thought-anchor suites still green. **Step 5:** commit: `feat(subagent): per-child transcript lanes — routing + child-session recording`.

### Task 4: Focus + navigation (the opencode contract)

**Files:** `src/main.cpp` (keymap + the picker + the focus state), `src/tui/theme.h` (the picker styling if needed).

**Interfaces:**
- `int focusedLane = -1;` (-1 = main) + the cycle set = [main] + this session's children (live first, settled after, the family tree with `├─/└─` prefixes, opencode `sessionFamily`).
- `ctrl+x` (the leader, 2s window) then `down`/`up`: cycles focus — the transcript area swaps the rendered buffer (TailScroll::render reads `mbufOf(focusedLane)`; the layout/pin/scroll state is PER-LANE, so the main view returns exactly as it was); a one-line transient header or status-bar segment shows the focused child (`· viewing sub-2: <desc> — Esc to return`).
- `Esc`: focus → main (opencode: in a child, esc → parent). While focused on a child, the INPUT routes to the parent as always (children are never typed into — opencode's contract; the picker only navigates/interrupts).
- `ctrl+d` on a running child in the picker: interrupt that child only (the registry cancel for one id).
- The status bar gains the `↓ N subagents` affordance (the count of running children; clickable/tbound to the picker later).

- [ ] **Step 1:** Failing live test: background spawn two children (MODE=subcall parallel) → ctrl+x down → the child's transcript shows its REASONING and TOOL rows mid-stream → up → back to main (the main view intact — assert a pre-navigation row + scroll position) → Esc/main behavior. **Step 2:** FAIL. **Step 3:** implement. **Step 4:** PASS. **Step 5:** commit: `feat(subagent): ctrl+x transcript navigation — per-lane focus, picker, interrupt`.

### Task 5: The memory-seed context bootstrap

**Files:** `src/tools/subagent.{h,cpp}` (the seed composition), `src/config.{h,cpp}` + `schemas/config.schema.json` + `config.example.json` (`subagent.seed`: `"bootstrap"` default | `"history"`).

**Behavior lock:** bootstrap = the child's system prompt gains, before the prompt: (1) the parent's LATEST compaction checkpoint (`latestCompaction(parent)`) as the `<conversation-checkpoint>` message; (2) the distilled-facts section (`listFacts(32)`) — the distill plan's Task 5 block, consumed here; (3) the spawn prompt. NO raw history INSERT...SELECT in bootstrap mode. Fallback: no checkpoint + no facts → history mode (recorded in the result). Parallel children share ONE composed seed (consistent context, computed once per wave).

- [ ] **Step 1:** Failing test: bootstrap spawn → the child's request (testApiUrl dump or the fake server's recorded body) contains the checkpoint message + facts, and the child session has ZERO copied history rows. **Step 2:** FAIL. **Step 3:** implement. **Step 4:** PASS. **Step 5:** commit: `feat(subagent): memory-seed bootstrap — checkpoint + distilled facts replace raw history inheritance`.

### Task 6: E2E + handoff

- [ ] `scripts/loadtest/e2e_subagent_nav.sh`: the full journey — two background children; the parent continues its own turn; ctrl+x/down into child-1 mid-stream (reasoning + tools visible + live-updating); up into child-2; Esc → main intact; both settles arrive as next-user messages with tails; restart `--resume` + `--session <child-1>` replays the child transcript coarse. Clean gate. Handoff update. Operator live-test → commits on approval.

---

## Design decisions (recorded)

1. Children are NEVER typed into (opencode's contract); navigation + interrupt only.
2. No new threads — the registry rides the worker's union pump (the JobRegistry pattern; the idle wait extends while children live).
3. Per-lane scroll/pin state (no shared layout) — the main transcript returns byte-identical.
4. Child events record under the CHILD session id (they replay via the existing machinery; the /sessions switcher gains children for free via the sessions table).
5. Foreground children keep today's inline rows (no regression to MODE=subcall pins); background children are the new lane.
6. Bootstrap shares ONE seed per parallel wave (consistency + one compaction read).
7. Children die with the process (no cross-restart resume of live children — the settle contract is lost; their DB state persists for replay). Ruling: acceptable v1; dsh-style restart re-arm is a follow-on.

## Decisions (operator + executor, 2026-10-26)

1. **Keybindings MATCH OPENCODE** (operator ruling): ctrl+x leader (2s window) → down/up cycles the picker; up-at-top or Esc → parent/main; ctrl+d on a running child → interrupt it. No alternative scheme.
2. **Status-bar affordance: YES** (executor decision): a `↓ N subagents` segment while background children run (count only; the `ctrl+x` hint beside it teaches navigation; clickable later). Invisible cost, and background children would otherwise be unnoticeable from the main transcript.
3. **Settled children STAY in the picker** for the parent session's lifetime (executor decision): reviewing a finished child before trusting its result is a primary use (the settle notice arrives → inspect); cleared on session switch. Live children first, settled after.

## Execution ordering note

Task 5 (the bootstrap) consumes `memory_facts` — the distill plan (`plans/2026-10-26-memory-distill-port.md`) builds that table and has NOT executed yet. The bootstrap therefore lands checkpoint-ONLY first (the compactions table exists), and gains the facts section when the distill plan executes — the fallback chain is structural, not a mode.
