# The bottom panel, the read-only lane, and the tool-block attribution — design (2026-11-22)

Status: **draft** — awaiting the operator's approval (the brainstorming hard
gate). The four design decisions the operator made on 2026-11-22 are recorded
below and are binding.

Location note: this repo keeps its design documents under `plans/` (the
established convention — `plans/2026-11-20-lane-view-design.md`,
`plans/2026-11-19-single-child-path-design.md`), so the doc lives there
instead of `docs/superpowers/specs/`.

## The operator's rulings (2026-11-22)

Verbatim, in the order they were given:

1. **"THE STATUS BAR SHOULD NOT BE COLORED"** → the status bar paints on the
   **terminal's own background** — no band.
2. **"FROM BOTTOM UP, PADDING - STATUS - PADDING - INPUT"** → the bottom
   panel is exactly four rows, bottom-up: one padding row, the status row,
   one padding row, the input row. **Exactly one** padding row under the
   status bar (not several).
3. **"should also disable input line in child lane since we cant directly
   prompt subagent"** → the input line is **read-only** while a child lane is
   focused.
4. **"also click to expand/collapse only working on settled reasoning blocks,
   not active ones"** → an **active** (streaming) reasoning block toggles too.
5. **"also subagent description not under its own tool call block"** → each
   subagent call's result hangs under **its own** `●` call row, with **its
   own** body.
6. **"we need to look at opencode ui design, it has tab completion with
   up/down _and_ down arrow for subagent/shell picker and up to return to
   parent (our original design)"** + **"up arrow goes to parent from child
   in opencode"** + **"WE SHOULD BE ABLE TO USE ARROW KEYS FOR BOTH INPUT
   LINE HISTORY NAVIGATION AND PICKER, JUST LIKE OPENCODE"** → the **key
   map** follows opencode's session keys: `↑` = the parent session, `↓` =
   the subagent picker, `←`/`→` = the sibling lanes — and the **input line's**
   `↑`/`↓` navigate the **prompt history** while the **picker** uses the
   same arrows. **No tab completion in this bundle** ("we dont need to
   implement tab completion at this time, only the keybindings").

Two more answers, given in the design conversation:

- **The picker stays the lane list** (the operator's answer) — opencode's
  composer picker has a Shell tab too; ours does not (the background shell
  jobs keep their own tools, `job_list`/`job_output`).
- **The prompt history is in-memory, seeded on resume** (the operator's
  answer) — no new files, no schema change (opencode persists a JSONL; we
  do not).

Plus the three decisions taken in the design conversation:

- **D1 — Tool-row position:** *paint-order adjacency* (the operator's pick).
- **D2 — Active-block toggle:** *collapse the body under the live header*
  (the operator's pick).
- **D3 — The status rail:** *keep the rail* (the operator's pick) — only the
  bar's **background** becomes terminal-colored.

## Intent

The bottom of the screen and the child lane are the two places where the
agent talks to the operator, and both are currently lying about what they
can do. The status bar paints a band it was never asked to paint; the input
line accepts text in a lane that cannot receive it; a streaming reasoning
block ignores the click that works on the settled one; and two subagent
calls in the same round paint one result body under the wrong call row.

Why now: the 2026-11-20 lane-view bundle made the child lane a first-class
**view**. This bundle makes it a first-class **place**: the operator can see
what the agent sees, and the chrome around it tells the truth.

The status-bar band is not a regression of the lane-view bundle: the vendored
`StatusBar::render` fills every cell with
`bg_color.resolve(Theme::current().panel_bg)`
(`third_party/nexus-tui/nexus_tui.hpp:13560-13571`) and that line is
byte-identical before the bundle (`8f29603`), after it (`8e44214`), and in
upstream's original. What the bundle changed *near* the bar was the gauge
text, the hint ladder and the bottom pad. The operator's ruling stands
regardless: the bar paints on the terminal's own background.

## Goals

- **G1 — The bottom panel is exactly four rows.** Bottom-up: `PADDING ·
  STATUS · PADDING · INPUT`. The status row paints on the terminal's own
  background; the 2-cell rail stays.
- **G2 — The input line is read-only in a child lane.** It cannot take
  focus, cannot be typed into, and Enter/Ctrl+S in a lane say so instead of
  doing nothing. The parent's draft is preserved across the focus change.
- **G3 — An active reasoning block toggles.** Clicking the streaming body
  collapses it under its live header; clicking again restores it. The
  settled row inherits the live block's state, and `/thinking` re-syncs it.
- **G4 — Each subagent call owns its result.** The `↳` body hangs under its
  own `●` call row and carries **that child's** description and session.
- **G5 — The lane's decisions are unit-pinned.** The four audit gaps (the
  two-block disclosure independence, the seam routing, the usage channel,
  the wheel→lane wiring) move out of `main.cpp`'s lambdas into pure
  helpers with tests; the 16 KiB byte dimension of the live-body seam gets
  its own case.
- **G6 — The library owns the library behavior.** The transparent status
  bar is a **fork capability** (`third_party/nexus-tui/`) with a README
  entry and an upstream mirror commit — never an app-side workaround.
- **G7 — The key map is opencode's.** `↑` = the parent session (from a
  child lane), `↓` = the subagent picker, `←`/`→` = the sibling lanes; the
  input line's `↑`/`↓` navigate the prompt history and the picker uses the
  same arrows — **one owner, one move**, decided by context (opencode's
  "the command returns false → the key falls through" rule). The **Alt
  arrow family is removed** (the operator's 2026-11-22 ruling: opencode's
  keys, not Alt+keys).

## Non-goals

- A split-pane layout (the lane beside the main) — rejected in the
  2026-11-20 bundle and untouched here.
- A per-lane composer. We **cannot** prompt a subagent directly; the lane
  is read-only by construction (ruling 3).
- Persisting the live block's disclosure state across sessions (UI state,
  never persisted — same contract as the parked blocks).
- Changing the transcript's part registry's append-only rule (the registry
  stays chronological; only the **paint order** gains a relation).
- The input's prompt history / vertical caret — ~~the operator deferred it to
  a later bundle~~ **CORRECTED 2026-11-22 (builder check): this bullet was
  STALE.** The operator's own ruling #6 asks for the history navigation
  verbatim ("WE SHOULD BE ABLE TO USE ARROW KEYS FOR BOTH INPUT LINE HISTORY
  NAVIGATION AND PICKER, JUST LIKE OPENCODE"), and G7 + D6 carry it. The
  history + the vertical-caret API are IN this bundle.
- The tab-completion / autocomplete menu — the operator deferred it ("only the
  keybindings").

## Anti-goals

- **No app-side background hack.** The status bar's band is removed by a
  library capability, not by a `Label` overlay or a post-paint repaint.
- **No string matching** for attribution or usage (the call id, the session
  id and the usage snapshot are structured channels).
- **No second renderer.** The lane keeps using the main's painters; the
  read-only input is a state change, not a second widget tree.
- **No upstream behavior change by default.** The fork's new capability is
  opt-in, so the upstream mirror commit is additive for every other user.

## Constraints

- **C1 — Library behavior lands in the vendored fork.** The transparent
  `StatusBar` background is a fork patch (`third_party/nexus-tui/`) with a
  `README` entry; the upstream mirror lives in `~/claude/cpp-tui`
  (branch `feature/meta-alt-keys`, currently `55bc3a4`), **staged, not
  pushed** (no push rights).
- **C2 — The paint order is the single source.** The transcript's window
  read *and* the mouse walk read the same order
  (`src/tui/transcript_buffer.h:91-114`); a relation that moves a row must
  move it in both.
- **C3 — One renderer, many targets.** The lane paints through the main's
  painters; `curTarget` is the only thing that differs.
- **C4 — The canonical gate.** `cmake --build build --clean-first --target
  tests && cmake --build build && ctest --test-dir build` (Ninja) before
  every commit; a live tmux proof before the commit that touches
  `src/main.cpp` or the vendored TUI.
- **C5 — The production DB is never touched.** The rig uses its own
  `db_path`.
- **C6 — House style.** Doxygen `///` comments, 2-space indent, no new
  threads, no network in the tests.

## Approaches

### A1 — The transparent status bar

| Approach | What it does | Trade-off |
|---|---|---|
| **A1-a (picked) — fork capability: `StatusBar::transparent_background`** | The vendored `StatusBar` grows an opt-in flag; when set, the fill writes cells whose `bg_color` is the **default** color → the renderer emits SGR 49 (`nexus_tui.hpp:2427-2439`) → the terminal's own background. Upstream's default is unchanged (the flag defaults to false), so the mirror commit is additive. | A library patch + a README entry + a mirror commit — the cost the operator accepted ("library behavior lands in the vendored fork, never an app-side workaround"). |
| A1-b — reinterpret `Color::is_default` in `StatusBar` | `is_default` means "terminal default" instead of "resolve to `panel_bg`". | **Rejected:** it silently changes every upstream `StatusBar` user's rendering — a breaking change in a library we only fork to add capabilities. |
| A1-c — app-side overlay (a `Label` above the bar, or a post-paint repaint) | Paint the terminal bg over the band from the app. | **Rejected by the operator's rule** (C1/G6): an app-side workaround around a library behavior. |

### A2 — The read-only input in a lane

| Approach | What it does | Trade-off |
|---|---|---|
| **A2-a (picked) — focus + placeholder + submit guard** | `input->focusable = false` and the focus dropped while a lane is focused; the placeholder swaps to a read-only notice; `submitInput` refuses and paints an info row in the lane. | The input widget stays the parent's composer; the lane's row reads as a notice. Three small, local changes. |
| A2-b — a second, lane-owned input widget | A separate read-only `Input` for the lane, swapped with the parent's. | **Rejected:** a second composer is a second renderer — it would need its own focus, history and placeholder state, and the parent's draft would have to be moved between two widgets. |
| A2-c — keep the input editable but ignore the submission | Only guard `submitInput`. | **Rejected:** the operator sees an editable line that silently refuses — the lie the ruling is meant to remove. |

### A3 — The active-block toggle

| Approach | What it does | Trade-off |
|---|---|---|
| **A3-a (picked, D2) — the live body collapses under the live header** | The live block owns a disclosure state; the body hides under the header; clicking the header restores it; the park inherits the state; `/thinking` re-syncs it. | The live header becomes a click target too (it must be, or a collapsed body could not be restored). |
| A3-b — only the header's marker toggles | The click flips the `∴` marker; the body stays until the block settles. | **Rejected by the operator:** the body is the part that costs screen space. |

### A4 — The subagent result attribution

| Approach | What it does | Trade-off |
|---|---|---|
| **A4-a (picked, D1) — paint-order adjacency** | The paint order gains a "the result follows its call row" relation; the registry stays append-only; the order remains the single source for the window read and the mouse walk. | The relation is one extra map in `TranscriptBuffer` + a rebuild rule in `paintOrder()`; the precedent is the pinned-steer hoist, which already reorders the paint without touching the registry. |
| A4-b — one part per call (opencode's tool-part shape) | One part holds the call row **and** its result. | **Rejected:** it touches the expandables vector, the job-row map, the gutter geometry, the click anchor and the replay path — a rewrite of the tool row for a positioning problem. |

### A5 — The coverage gaps

| Approach | What it does | Trade-off |
|---|---|---|
| **A5-a (picked) — extract the decisions into pure `src/tui/*` helpers** | The four decisions move out of `main.cpp`'s lambdas into header-only helpers with unit tests; the plumbing around them stays covered at the live boundary. | Four small headers (or additions to existing ones); the app's lambdas become thin callers. |
| A5-b — test the app's lambdas directly | Extract the lambdas into a testable translation unit. | **Rejected:** it drags the TUI, the agent and the whole app into the unit-test binary — the tests are pure-logic only (house rule). |

### A6 — The key map

opencode's session keys (the V2 keybind reference — `session.child.first`
= `down`, `session.child.next` = `right`, `session.child.previous` = `left`,
`session.parent` = `up`; `prompt.history.previous` = `up`,
`prompt.history.next` = `down`; `prompt.autocomplete.prev/next` =
`up,ctrl+p` / `down,ctrl+n`) and the **fall-through** rule that makes them
coexist: a command that cannot act **returns false**, and the key falls
through to the next binding for that key.

| Approach | What it does | Trade-off |
|---|---|---|
| **A6-a (picked) — opencode's keys + the fall-through** | The plain arrows are the session keys; the input still owns them when it can act (the caret, then the history); the picker owns them when it is open. Exactly opencode's model, ported to our app's key dispatch. | The app's key handler owns the decision (one owner, one move); the vendored `Input` needs a public vertical-caret API (a fork capability). |
| A6-b — keep the 2026-11-20 split (the plain arrows are the input's, Alt owns the lanes) | The current map: Alt+←/→ walk the siblings, Alt+↑/↓ scroll, Alt+Right opens the picker. | **Rejected by the operator:** opencode's plain `↑`/`↓`/`←`/`→` are the session keys, and "our original design" was `↑` = the parent. |
| A6-c — plain arrows for the sessions, the input keeps them unconditionally | `↑`/`↓` always the session keys; the input's history moves to another binding. | **Rejected:** the operator wants the arrows for **both** the history navigation and the picker — the context decides, as in opencode. |

## The design

### D1 — The bottom panel (G1)

**The shape (bottom-up): `PADDING · STATUS · PADDING · INPUT`.**

The root `Vertical`'s children today (`src/main.cpp`):

```
root->add(main_row);      // the transcript (flexible)
root->add(prompt_box);    // the INPUT row  (rail[2] + input + pad[2])
root->add(status_row);    // the STATUS row (rail[2] + PinnedStatusBar)
root->add(bottom_pad);    // one transparent pad row
```

Bottom-up that is `PADDING · STATUS · INPUT` — one pad row. The target is
`PADDING · STATUS · PADDING · INPUT`, so **exactly one row is added**: a
transparent pad row between the input row and the status row. Both pads are
one-row `Label`s with the default background (the terminal's own).

**The composer stays multiline** (builder-check finding 3): `Input::multiline`
is on and `prompt_box` grows to `wrapped_line_count()`
(`src/main.cpp:1542-1571`) — the 2026-10-11 wrap engine is shipped and the
operator never asked to remove it. So the contract is the **ORDER** plus the
**exactly one** pad row between the status and the input; **four rows is the
one-line baseline**, and a wrapped draft grows the INPUT block only — the
status row and the two pads never move.

**The bar's background.** The vendored `StatusBar::render` fills every cell
with `bg_color.resolve(Theme::current().panel_bg)`
(`third_party/nexus-tui/nexus_tui.hpp:13560-13571`); `Color::resolve`
(`:926-928`) returns the fallback for a default color, so the app cannot ask
for "terminal default" through today's API — a default `bg_color` *means*
`panel_bg` on this widget.

The fork capability (**A1-a**):

- `StatusBar` grows `bool transparent_background = false;` — opt-in, so
  upstream's rendering is unchanged for every other user.
- In `render()`, when the flag is set, the background fill writes
  `c.bg_color = Color();` (the default color) instead of the resolved
  `panel_bg`. The renderer emits SGR 49 for a default background cell
  (`:2427-2439`) → **the terminal's own background**. The foreground,
  the separators and the section layout are untouched.
- The app sets `status->transparent_background = true;` on the
  `PinnedStatusBar` (`src/main.cpp:1607-1610`).

The **2-cell rail stays** (D3): `status_rail` keeps its border /
`border_focus` color — it is the panel's spine, shared with the input row,
and it marks the focused column. Only the **bar's** background changes.

**The fork ledger.** `third_party/nexus-tui/README` gets **entry 13**:
"opt-in transparent background on `StatusBar` (`transparent_background`) —
the app's bottom panel paints the status row on the terminal's own
background; default behavior unchanged".

**The upstream mirror.** The same patch lands in `~/claude/cpp-tui` on
`feature/meta-alt-keys` as a new commit on top of `55bc3a4`, **staged, not
pushed**, with the same README entry.

### D2 — The read-only input in a lane (G2)

`applyFocus()` (`src/main.cpp:1136-1153`) is the single focus-change point
(the picker, Esc→parent, the sibling walk). The lane's read-only state is
applied there:

- **Entering a lane** (`focusedSession` becomes non-empty):
  - stash the parent's draft: `parentDraft = input->get_value();` then
    `input->set_value("");` — the lane's input row reads as the lane's own
    (the parent's draft is not lost; it comes back on return);
  - `input->focusable = false;` and `input->set_focus(false);` — the input
    cannot take focus, so no keystroke can reach it;
  - `input->placeholder = " child lane is read-only — Esc to return ";`
- **Returning to the parent**: restore the draft, `input->focusable = true;`,
  restore the placeholder `" Message the agent…"`, and take the focus back
  **only if no dialog is open** (the picker may be closing).

**The guards** (each one a place that currently re-focuses the input):

- the picker's `on_close` (`src/main.cpp:4473-4477`) — `input->set_focus(true)`
  becomes conditional on `focusedSession.empty()`;
- the terminal focus-in key (`1090`, `:4368`) — same condition;
- `submitInput` (`:4185`) — **first**: if a lane is focused, paint an info
  row **in the lane** ("the child lane is read-only — Esc returns to the
  parent") and return; the text is never submitted and never queued.

The info row paints into the **lane's** target (the view the operator is
looking at), using the existing scoped `curTarget` swap.

**One focus policy** (builder-check finding 2): the guard inventory above
missed the app's other focus requests — `toggleResult`'s re-focus
(`src/main.cpp:2168`) and the model/session/theme picker closes (`:3523`,
`:4105`, `:4151`) — each of them would hand a lane's input the focus and
make it typable again. So **every** input-focus request routes through ONE
app policy (`requestInputFocus()`): it focuses the input only when no lane is
focused and no dialog owns the keyboard.

**The library capability** (builder-check finding 1): `input->focusable =
false` is **not** enough. `Input::on_event` calls `set_focus(true)` on a
mouse press (`third_party/nexus-tui/nexus_tui.hpp:5305-5317`) and
`Widget::set_focus` ignores `focusable` (`:3106-3117`) — so a click in the
lane's composer re-enables typing. The vendored `Input` therefore grows an
opt-in `bool read_only = false;`: while set, `on_event` refuses the key
mutations and the mouse-press focus (the **fork capability** — README entry
15 + an upstream mirror commit, per C1/G6). The app sets `read_only` +
`focusable = false` + `set_focus(false)` while a lane is focused.

### D3 — The active-block toggle (G3)

**Today:** the live body paragraph is born clickable
(`src/main.cpp:2904`), but the toggle handler is attached at the **park**
(`:2083`) — so a click during streaming has no block to toggle and does
nothing.

**The state.** The live block owns its disclosure, per target (the main's
and every lane's): `PaintLiveState` grows a `bool liveExpanded` — the live
body's own state, initialized to the master mode at the block's birth.

**The rule.** The live body paints iff `liveExpanded` (not `showThinking`):
the master `/thinking` seeds it at birth and re-syncs it; a click flips it;
after that the live block may diverge from the master (the same contract as
the parked blocks).

**The clicks.**

- The toggle handler is attached at **birth**, not at the park — to the
  **body** paragraph (`thinkingPara`) and to the **header** paragraph
  (`thinkHeaderPara`, born clickable for this). The body click collapses;
  the header click restores (the body is gone when collapsed, so the header
  must be the way back).
- The handler resolves its **owner target** (the lane's target address is
  stable — the lane map is node-based and lanes are never erased) and flips
  that target's `liveExpanded`.
- The live header carries the affordance: when the body is collapsed, the
  header appends ` (click to expand)` (the house convention — the collapsed
  result fold says the same).

**The body is BOTH paragraphs** (builder-check finding 4): the live body is
split between `thinkingPara` (the closed blocks) and `thinkTailPara` (the
active tail) (`src/main.cpp:2898-2905`), and only the former is clickable
today. Both are the body: both toggle, and the body block is gated by
`liveExpanded` — **not** by `showThinking` — with the body source `rt`
following `liveExpanded` too, so a restore repaints the body from the
target's own reasoning text (the main's feed / the lane's buffer). The
restore sets `reasonClosedDirty` so the closed-block cache re-sets its styled
text (the cache stays warm — the restore costs no re-render of the whole
body).

**The park.** `blk.expanded = liveExpanded` — the settled row starts
collapsed **iff** the live body was collapsed (D2, the operator's pick).

**The master.** `/thinking` (Ctrl+T, `toggleThinking`, `:3620`) re-syncs
every parked block in every target (today) **and** every target's live
block (`liveExpanded = showThinking`).

**The viewport** (builder-check finding 5): a live collapse shrinks the
content while the offset still points into the pre-shrink tail — the
"scrolled to empty bottom" failure the `/thinking` path already guards
(`:3643-3669`). So the live toggle runs the **same** clamp (the fresh row
sum + `nexus::clampOffset`) against the affected target's own offset store.

### D4 — The subagent result attribution (G4)

Two distinct defects, both visible in the operator's capture:

```
● subagent(Execute child lane E2E battery under tmux)

● subagent(Audit lane unit tests vs lane view design)
  ↳  background: 2 subagent(s) launched — Execute child lane E2E battery … (sub-9), Audit lane unit tests … (sub-10). You will be notified a…
  ↳  background: 2 subagent(s) launched — Execute child lane E2E battery … (sub-9), Audit lane unit tests … (sub-10). You will be notified a…
```

- **Position:** the `↳` row is appended at the transcript tail, so with two
  same-round calls (the engine emits **both** `●` rows before either result —
  `src/core/llama_client.cpp:4753-4756`) the first result paints under the
  **second** `●` row.
- **Content:** `runBackground` returns **one** combined body for the group
  and the engine assigns it to **every** background call
  (`src/core/llama_client.cpp:4780-4789`) → the same text under both rows.

**Position (A4-a — paint-order adjacency).** `TranscriptBuffer` gains the
relation "this result follows that call row":

- a new map `resultAfterCall_` (result part id → call part id) plus
  `void anchorResultAfter(int callId, int resultId);`
- `paintOrder()` emits, for each call part, its anchored result **immediately
  after** it, and skips the result at its registry position. The registry
  stays append-only; the pinned-steer hoist stays the only other reordering
  rule; the cache invalidation follows the existing mutation rules.
- `deliverPendingSteers()` **rebases the anchor's keys AND values** through
  the same old→new remap it returns (builder-check finding 7) — otherwise a
  steer delivery strands the relation.
- `renderToolEvent` (`src/main.cpp:2175`): the `ToolCallStart` branch
  remembers the call row's part id; the `ToolCallEnd` branch creates the
  result row and anchors it to that call's part id.
- The result row is created with `blockGap=false` (today's behavior), so the
  adjacency reads `[gap][● call][↳ result]` — the body hangs directly under
  its own call.
- **C2 holds:** the paint order is the single source for the window read
  (`styledWindowRows`) and for the mouse walk; the anchored result moves in
  both. The live proof clicks the **first** result and checks that the
  **first** body expands.

**The anchor's geometry** (builder-check finding 8): `toggleResult` computes
the toggled row's top from the target's `rows` — the **append** order. Once
the paint order moves a result next to its call, that anchor lands on the
wrong row. So the anchor reads the **paint-ordered** row list: a
`PaintTarget::paintOrderedRows()` helper rebuilds the row vector from
`widgetToPart` + `parts.paintOrder()` (the same order the window read and
the mouse walk use).

**The call-id channel** (builder-check finding 6): there is **no** tool-call
id today — `LlamaClient::ToolEvent` and `agent::AgentEvent` carry none, and
the UI pairs a start with its end by **name** (`src/main.cpp:2230-2251`),
which the Anti-goals forbid ("No string matching for attribution"). So the
native id rides the structured channel:

- `LlamaClient::ToolEvent::callId` — from `ParsedToolCall::id` (the engine
  already has it: the native projection writes `call["id"] = e.call.id`);
- `agent::AgentEvent::toolCallId` — the agent forwards it verbatim;
- the UI keys the call rows by that id (FIFO per id, so a repeated id still
  pairs in order);
- the replay payloads (`tool_start` / `tool_end`) carry the id, so a resumed
  session re-pairs its rows;
- **the fallback:** a malformed call may carry no id — the id-less
  FIFO-by-name pairing (today's behavior) stays as the fallback.

**Content (per-child bodies).**

- `SubagentRunner::runBackground` (`src/tools/subagent.cpp:746-790`) stops
  returning one combined string. It returns **per-child** results: for each
  child, its call id, its session id, its description and **its own** body.
- Each body keeps the notification promise of the launch contract (AGENTS.md:
  "you will be notified automatically — do NOT poll — end your turn") but
  names **that** child: e.g. `background: launched — <description>
  (<session>)` + the promise line.
- The engine (`src/core/llama_client.cpp:4780-4789`) assigns each call its
  own body (`byId[callId] = perChild[callId]`), so each `ToolCallEnd` event
  carries its own body — and the UI's `↳` row renders that body.
- The **foreground** grouped path (`runParallel`, `:4775-4779`) already
  returns per-call bodies (`waveResults[].callId` + `.body`) — it stays
  per-call, and it gains the **session** too (builder-check finding 9):
  `ChildResult` gains `childSession` and the completion body reads
  "Subagent '<description>' (<session>) completed. …", so G4 holds uniformly
  for the foreground and the background paths.

### D5 — The lane's decisions, unit-pinned (G5)

**Builder-check finding 10 narrows this section: three of the four audit
gaps are ALREADY closed** by the shipped 2026-11-20 lane-view bundle — the
seam is the pure `nexus::laneLiveBody` (`src/tui/transcript_layout.h:349`),
the usage channel is the pure `nexus::formatFocusedGauge`
(`src/tui/context_gauge.h:85`) over the ONE `UsageTotals` struct (the bundle
deliberately refused a second `UsageSnapshot`), and the wheel is the pure
`nexus::wheelOffset` over the active view's own offset store
(`src/tui/viewport_geometry.h:40`) — each unit-pinned by an existing suite
and live-proven by the bundle's ledger (cap-16/17: "the wheel moves the LANE,
not the hidden main"). **No duplicate helper is introduced** — a second
`liveBodyFor`, a second `UsageSnapshot` or a second `selectScrollTarget`
would be a second truth, which this project forbids.

So **two** gaps are open, and both are closed here:

| Gap | The decision | The helper | The pinned contract |
|---|---|---|---|
| **G-a** two-block disclosure independence | which parked block a click flips | `nexus::toggleThinkBlock(std::vector<ThinkBlock>&, const std::shared_ptr<Paragraph>&)` → the toggled index (or -1) — a NEW pure helper (the decision is a `main.cpp` lambda today) | toggling block A leaves block B's `expanded` untouched; the click resolves by paragraph identity, not by position; an unknown paragraph returns -1 and changes nothing |
| **G-e** the live-body seam's byte dimension | the body passes through UNTOUCHED | the EXISTING `nexus::laneLiveBody` (the helper stays; its TEST grows) | a body **larger than 16 KiB** (e.g. 64 KiB) passes through byte-identical — no cut, no `…[earlier text hidden]` marker (the existing case's ~2.8 KiB body is under the old cut, so a regression that re-introduced the cut would pass it) |

The **16 KiB byte dimension** (the hole on the live-body seam): the existing
test's body is ~2.8 KiB — well under the old 16 KiB cut, so a regression
that re-introduced the cut would pass. The new case builds a body **larger
than 16 KiB** (e.g. 64 KiB) and asserts it passes through **untouched** (no
cut, no `…[earlier text hidden]` marker, byte-identical).

The new tests live in the existing suites where they belong
(`tests/test_think_disclosure.cpp`, `tests/test_transcript_layout.cpp`,
`tests/test_child_usage.cpp`, `tests/test_viewport_geometry.cpp`) and are
wired into `tests/CMakeLists.txt`. Every one of them is **RED before** the
extraction (the helper does not exist → compile error) and **GREEN after**.

### D6 — The key map and the input's history (G7)

**The model (opencode's):** one owner, one move; a command that cannot act
lets the key fall through.

```
THE MAIN VIEW (the input is live):

  ↑    the input's caret, one wrapped row up; at the top of the buffer:
       the PROMPT HISTORY (the previous submitted prompt) — opencode's
       guard: a pending draft is never overwritten, so the recall needs
       an empty input
  ↓    OPEN THE SUBAGENT PICKER  (opencode's session.child.first) —
       ALWAYS, except when the input is showing a RECALLED history entry:
       then ↓ steps the history forward first (opencode's exact rule)
  ←/→  the input's caret (Ctrl+B / Ctrl+F move by word)
  Ctrl+A / Ctrl+E  the line's home / end

THE CHILD LANE (the input is read-only → the session keys own the arrows):

  ↑    THE PARENT SESSION        (opencode's session.parent)
  ↓    OPEN THE SUBAGENT PICKER  (opencode's session.child.first)
  ←    the previous sibling lane  (opencode's session.child.previous)
  →    the next sibling lane      (opencode's session.child.next)

THE PICKER (modal):

  ↑/↓  the selection;  Enter picks;  Esc closes
```

The `↓`-opens-the-picker rule is opencode's own: from the draft slot the
history's forward move is **always** refused (opencode's `next > 0` guard —
`packages/tui/src/prompt/history.tsx:116`), so `↓` falls through to
`session.child.first` in every ordinary case — the input empty **or**
holding a draft. Only after an `↑` recall does `↓` step the history
forward (opencode's `history.move(1, …)` from a recalled slot).

**The key map — opencode's, verbatim** (the source of truth:
`~/claude/opencode/packages/tui/src/config/keybind.ts` — the V2 defaults;
the docs' keybind reference agrees).

| opencode's command | opencode's key(s) | ours — before | ours — after |
|---|---|---|---|
| `session.parent` | `up` | — | **new**: `↑` → the parent session (from a lane) |
| `session.child.first` | `down` | the picker only while it is open | **new**: `↓` → toggle the subagent picker |
| `session.child.previous` | `left` | — | **new**: `←` → the previous sibling lane (in a lane) |
| `session.child.next` | `right` | — | **new**: `→` → the next sibling lane (in a lane) |
| `session.page.up` | `pageup,ctrl+alt+b` | `pageup` | `pageup` + **new** `ctrl+alt+b` |
| `session.page.down` | `pagedown,ctrl+alt+f` | `pagedown` | `pagedown` + **new** `ctrl+alt+f` |
| `session.line.up` | `ctrl+alt+y` | — | **new** |
| `session.line.down` | `ctrl+alt+e` | — | **new** |
| `session.half.page.up` | `ctrl+alt+u` | — | **new** |
| `session.half.page.down` | `ctrl+alt+d` | — | **new** |
| `session.first` | `ctrl+g,home,alt+home` | `home` | `home` + **new** `alt+home`, `ctrl+g` |
| `session.last` | `ctrl+alt+g,end` | `end` | `end` + **new** `ctrl+alt+g` |
| `session.interrupt` | `escape` | `escape` **and** `ctrl+g` | `escape` (opencode binds `ctrl+g` to `session.first`) |
| `input.move.left` | `left,ctrl+b` | the caret (`left`) | the same |
| `input.move.right` | `right,ctrl+f` | the caret (`right`) | the same |
| `input.move.up` | `up` | — | **new**: the caret's vertical movement (the fork's API) |
| `input.move.down` | `down` | — | **new**: the caret's vertical movement (the fork's API) |
| `input.line.home` | `ctrl+a` | — | **new** |
| `input.line.end` | `ctrl+e` | — | **new** |
| `prompt.history.previous` | `up` | — | **new**: the prompt history |
| `prompt.history.next` | `down` | — | **new**: the prompt history |
| `composer.subagent.up` / `.down` / `.select` | `up` / `down` / `return` | the picker's `↑`/`↓`/`Enter` | the same |
| `composer.subagent.interrupt` | `ctrl+d` | `Ctrl+D` | the same |

**REMOVED — our 2026-11-20 Alt family** (the operator's 2026-11-22 ruling:
*"WE SAID OPENCODE KEYS NOT ALT+KEYS"*): `Alt+←`, `Alt+→` (the siblings),
`Alt+↑`, `Alt+↓` (the line scroll), `Alt+PgUp`, `Alt+PgDn` (the page
scroll), `Alt+→` (the picker). The plain arrows are opencode's session
keys now, and the input keeps them only while it can act — the same "one
owner, one move" discipline.

**The one change to an older binding:** `Ctrl+G` stops being the interrupt
(opencode binds `ctrl+g` to `session.first`); `Esc` remains the interrupt
(opencode's `session.interrupt`).


**The caret's vertical movement** is a **library capability**: the vendored
`Input` has **no** `↑`/`↓` handling at all today (its `on_event` handles
only `is_nav_left/right/home/end` — `third_party/nexus-tui/nexus_tui.hpp`
:5464-5505; `Event::is_nav_up/is_nav_down` exist at :859-860 but the Input
ignores them). The fork grows a **public vertical-caret API**:

- `bool move_cursor_up();` / `bool move_cursor_down();` — move the caret to
  the same column on the previous/next **wrapped** row (the wrap model's
  row projection — the same model the render paints); return whether the
  caret moved;
- `bool can_move_cursor_up() const;` / `can_move_cursor_down() const;` —
  the same question without the move.

The **app** owns the policy (which of the four contexts applies), the
**library** owns the cursor model. The app registers `↑`/`↓` with
**consume = true** and drives the whole decision itself — one owner, one
move; the widget never sees the key, so nothing can double-handle it.

**The prompt history** is the app's, in a pure header (`src/tui/`):
`PromptHistory` mirrors opencode's semantics
(`packages/tui/src/prompt/history.tsx:110-120`):

- `append(text)` — on submit; a duplicate of the last entry resets the
  index instead of appending twice;
- `move(direction, currentText)` → the new text or "refused":
  `-1` = older (`↑`), `+1` = newer (`↓`); index `0` is the **draft slot**
  (the empty text), negative indices are the entries (newest first);
  **the guard:** if the current text differs from the current slot's text
  and the text is non-empty → **refuse** (the operator's edit is
  protected — a pending draft is never overwritten by the history);
- the cap: **50** entries (opencode's `MAX_HISTORY_ENTRIES`);
- **seeded on resume** from the session's own submitted prompts (the
  operator's answer) — the rows the transcript already replays.

**The pure seam** (unit-pinned, `src/tui/lane_keys.h`):

- `mapPlainArrow(key, pickerOpen, laneFocused, inputCanAct)` → the action
  of context 1/3 (`PickerUp`, `PickerDown`, `InputCaret`,
  `HistoryPrevious`, `HistoryNext`, `None`);
- `mapSessionArrow(key, laneFocused)` → the action of context 2/4
  (`ParentSession`, `TogglePicker`, `PrevLane`, `NextLane`, `None`).

The app: `mapPlainArrow` first; a history action tries the history, and a
**refusal** falls through to `mapSessionArrow`.

**The teaching surfaces** follow the key map: the help dialog
(`src/tui/help_text.h`) and the status bar's hint must list the new
bindings (`↑` parent, `↓` picker, `←`/`→` siblings, `PageUp`/`PageDown`,
`Ctrl+Alt+Y/E` a line) — and the **Alt-arrow entries are removed** from
the help (they are gone).

**Out of scope** (the operator): tab completion / the autocomplete menu.

### D7 — The live proof (C4)

The tmux rig (`/tmp/opencode/lane-view/`, its own `db_path`) proves, on the
real app:

1. **The bottom panel** — a capture with escapes shows the four rows
   bottom-up (`PADDING · STATUS · PADDING · INPUT`), the status row's cells
   carry the **default** background (SGR 49 / no `48;2;…`), and the 2-cell
   rail keeps its color.
2. **The read-only lane** — focus a child lane: the input row shows the
   read-only notice, a typed character does not appear, Enter prints the
   read-only info row **in the lane**, and Esc returns to the parent with
   the parent's draft intact.
3. **The active toggle** — with `/thinking` on, click the streaming body:
   it collapses under the live header; click the header: it comes back; at
   the park the settled row starts collapsed; `/thinking` re-syncs it.
4. **The attribution** — a same-round two-subagent call: each `●` row has
   **its own** `↳` body directly under it, with its own description and
   session.
5. **The gauge** — focus a lane: the gauge shows the lane's occupancy, not
   the parent's.
6. **The key map** — in the main: `↑`/`↓` walk the prompt history (a draft
   is protected), `↓` past the history opens the picker, the picker's
   `↑`/`↓` move its selection; in a lane: `↑` returns to the parent, `↓`
   opens the picker, `←`/`→` walk the siblings; the **Alt arrows do
   nothing** (the family is gone).

The rig cleans up after itself (the fake server + the tmux socket) — the
leaked server once broke `tests/test_subagent.cpp` (port 8091).

## What the builder still has to settle (my calls, marked)

These are the calls the conversation did not make; they are recorded here so
the operator can correct them while reading:

- **C-1 — The draft stash.** The parent's draft is stashed when a lane takes
  focus and restored on return. (The alternative — leaving the draft visible
  but uneditable — reads as "this text is going to the child".)
- **C-2 — The read-only notice's text.** `" child lane is read-only — Esc to
  return "` in the placeholder, and `"the child lane is read-only — Esc
  returns to the parent"` as the info row.
- **C-3 — The live header's affordance.** ` (click to expand)` appended to
  the live header when the body is collapsed; the live header becomes a
  click target.
- **C-4 — The per-child background body.** `background: launched —
  <description> (<session>)` + the existing notification-promise line,
  one child per body.
- **C-5 — The anchor's name.** `TranscriptBuffer::anchorResultAfter(callId,
  resultId)`; the paint-order rule emits the anchored result right after its
  call.
- **C-6 — The usage helper's home.** A new `src/tui/usage_channel.h` with a
  two-field `UsageSnapshot` POD (the app converts `UsageTotals` at the
  boundary — the TUI helpers stay dependency-free).

## The builder check

*(filled in after the check runs — see the section below.)*

## The builder check — the findings (2026-11-22)

A builder check ran over this document before execution; each finding was
**verified against the code**, and each ruling is recorded in the execution
ledger (`.superpowers/sdd/2026-11-22-bottom-panel-lane-polish-execution/
progress.md`). The operator's rulings above are unchanged — the findings
corrected the document's **internal** claims, not the operator's words.

| # | The finding | The ruling |
|---|---|---|
| 1 | `input->focusable = false` does not prevent focus — `Input::on_event` calls `set_focus(true)` on a mouse press and `Widget::set_focus` ignores `focusable` | **D2 amended:** the vendored `Input` grows an opt-in `read_only` flag (fork capability, README entry 15 + an upstream mirror commit) |
| 2 | The guard inventory missed `toggleResult` and the picker closes | **D2 amended:** every input-focus request goes through one app policy (`requestInputFocus()`) |
| 3 | "Exactly four rows" conflicts with the multiline composer | **D1 amended:** four rows is the **one-line baseline**; the ORDER and the single pad row are the contract; the composer stays multiline |
| 4 | The live body is two paragraphs (`thinkingPara` + `thinkTailPara`) and the body construction is gated by `showThinking` | **D3 amended:** both paragraphs are the body; the gate is `liveExpanded`; the source follows it |
| 5 | A live collapse does not clamp the viewport | **D3 amended:** the live toggle reuses `/thinking`'s clamp |
| 6 | No tool-call id exists in `ToolEvent`/`AgentEvent` — the UI pairs by name | **D4 amended:** the native call id rides the structured channel (engine → agent → UI + the replay payloads); the id-less pairing stays as the fallback |
| 7 | The anchor map is not remapped by `deliverPendingSteers()` | **D4 amended:** the remap rebases the anchor's keys AND values |
| 8 | `toggleResult`'s anchor reads the append order, not the paint order | **D4 amended:** the anchor reads the paint-ordered rows |
| 9 | The foreground subagent body names no session | **D4 amended:** `ChildResult` gains `childSession`; the foreground body names it too |
| 10 | Three of D5's four "gaps" are already pure + unit-pinned (the seam, the gauge, the wheel) and the second `UsageSnapshot` would duplicate the deliberate one `UsageTotals` struct | **D5 amended:** D5 keeps the two OPEN gaps (the per-block toggle, the >16 KiB case) and introduces no duplicate helpers |
| 11 | D6's table lists `input.line.home`/`input.line.end` as `ctrl+a`/`ctrl+e`, but the fork's `Input` binds `ctrl+a` to SELECT ALL (upstream's contract) and the app binds `Home`/`End` to the session's first/last message (opencode's `session.first`/`session.last`) | **D6 amended:** `ctrl+a`/`ctrl+e` are NOT implemented and NOT advertised — the help advertises exactly what the app binds (advertising an unowned binding is the exact defect the help-text suite exists to catch). The fork keeps `ctrl+a` = select all; opencode's own select-all lives on `super+a`, which our terminal stack cannot deliver reliably. The status bar's focused-lane segment teaches the NEW key (`↑ to return`) |
| 12 | D6's scroll family (`ctrl+alt+y/e/u/d/b/f/g`) was advertised and registered, but the fork's VTParser took the ESC state's byte LITERALLY — a terminal sends alt+ctrl+<key> as ESC + the CONTROL byte, so the event carried the RAW byte with `alt=true, ctrl=false` and the app's `{ctrl,alt}` registrations never matched | **D6 amended:** the fork's Escape state decodes a control byte to its letter and KEEPS the alt bit (the same mapping the Start state already uses) — README entry 17 + the upstream mirror commit `52b0eb8` + the pin in `tests/test_vt_parser_alt.cpp`. The advertised family is now REAL |
| 13 | D5's row-top anchor sets the view's offset and breaks its follow, but the follow RE-DERIVATION (the live-paint path) compares that offset against a STALE tail (the layout has not run since the expansion) — it reads "at the bottom", re-arms the follow, and the pin yanks the expanded row out of sight | **D5 amended:** the deliberate anchor sets the MAIN's sticky `manualHold`, and the re-derivation is a pure VETO (`nexus::deriveFollow` → `std::optional<bool>` — no decision while the hold is set). The hold is cleared only by the explicit gestures (the drag-release re-arm, the submit, the turn start) |
| 14 | The picker's own `ScrollableVertical` opts into the fork's App focus walk, so opening a picker BLURRED the selected row — the picker opened with no highlighted row | **Amended:** the picker's list is PASSIVE (`list->focusable = false` — one place, every picker), so the focus walk lands on the first ROW and the selection is visible from the first frame |

The **C-6** call ("a new `src/tui/usage_channel.h` with a two-field
`UsageSnapshot`") is **withdrawn** by finding 10 — the lane-view bundle
deliberately chose one `UsageTotals` struct, and the gauge's lane-vs-parent
selection is already the pure, unit-pinned `formatFocusedGauge`.

