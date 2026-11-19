# Spec — the child lane renders like the main transcript

Date: 2026-11-15
Status: **the operator's ruling (2026-11-14) + the operator's amendment
(2026-11-15: full parity first, optimizations after)**

This is the SPEC — the contract. The implementation plan lives in
`plans/2026-11-14-child-lane-rendering-plan.md` and translates this into
steps.

## 1. The goal

A child lane must render **exactly like the main transcript**: the same
rows, the same widgets, the same behaviors, the same result rendering, the
same thinking headers, the same durations. There is no lane-specific
renderer.

The operator's words: "THE CHILD BODY SHOULD RENDER THE SAME AS THE MAIN
TRANSCRIPT" — "the child lanes should not need a mini renderer, they
should be rendered the same as the main lane" (2026-11-14), amended
2026-11-15: **full parity first, optimizations after**.

## 2. Why (the operator's evidence)

- The lane's thinking/tool blocks don't expand and don't look like the
  parent's (the lane's bespoke `childGutterRow` renderer).
- The lane's tool rows don't use the main's arg marquee.
- The lane's thinking header is a hardcoded "∴ Thinking" — never the
  settled "∴ ± Thought: <title> · <duration>" form.
- The lane's tool results are plain text — no click-to-expand, no diff
  coloring, no "(no output)"/"(error)" forms.
- The lane's settled payload records `dur = -1` ("the duration never rode
  the lane") — a hole in the record, not just the display.

One renderer = one set of behaviors: the expansion, the markdown, the
recording, the replay, the diff coloring, the marquee. Today the lane
diverges on all of them.

## 3. What is already true (do not rebuild it)

- **The buffer half is done.** `ChildLane` owns its own
  `nexus::TranscriptBuffer`; `TailScroll::setActiveLane(parts, offset)`
  swaps which buffer the SINGLE render path reads; each lane keeps its own
  scroll offset; the lane's rows record under the child's session.
- **The render path is one path.** `TailScroll::layout()` formats the
  active buffer (`formatAll` → `contentHeight` → `pinTail()`), `render()`
  reads the active buffer's styled window, `on_event` walks the active
  buffer's paint order for taps. There is no second renderer to delete —
  only second *producers*.
- **The lane's rows are recorded** under the child session id
  (`childRecord`), so the replay path already has the data.

## 4. The contract (the acceptance criteria)

### 4.1 One painter, many targets

The transcript's row-producing painters (`appendPara`,
`gapBeforeBlockRow`, `addGutterRow`, `addAgentRow`, `renderToolEvent`,
`collapseThinking`, the result toggle) read a **current paint target**
instead of closing over the main transcript's state. A target owns:

- the parts buffer + the widget→part map (the re-render signal),
- the live tool rows (the dots),
- the expandable results (the click-to-expand rows),
- the job-id → row index map,
- the recorder (which session the rows belong to),
- the live state (the thinking trio, the reply row, the collapsed blocks,
  the markdown amortization cache, the segment clock).

The main's target holds the main's current state. **After the target
plumbing lands, the main's rendering is byte-identical** — that is the
no-op-refactor pin.

### 4.2 The lane paints through the same painters

The child's tool events, assistant text and reasoning go through
`renderToolEvent` / `addAgentRow` / the thinking block — the main's code.
The lane's bespoke `childGutterRow` and its private
`thinkPara` / `replyPara` are gone.

Parity consequences (all required):

- the lane's tool result body is a `ClickableParagraph` that expands and
  collapses, with the main's collapsed fold, the diff coloring for
  `edit_file`, and the "(no output)"/"(error)" forms;
- the lane's tool call row uses `toolArgMarquee`;
- the lane's tool rows resolve FIFO by name; the dot turns green/red;
- the lane's job rows flip on settle;
- the lane's assistant text is markdown-rendered with the ● gutter.

### 4.3 The lane's thinking matches the main's

- the lane's live block is the main's three-paragraph trio (header /
  closed blocks / active tail) with the same amortization model;
- the lane's settled block is `buildThinkHeaderDone` → "∴ ± Thought:
  <title> · <duration>";
- **the lane's duration is real** — the child's first reasoning delta to
  its settle — and it rides the recorded payload (the legacy `dur = -1`
  goes away);
- `/thinking` toggles the lane's body the same way it toggles the main's.

### 4.4 The lane replays like the main

Replaying a child session paints into the lane's target through the same
painters. The main's replay path is unchanged.

### 4.5 What must not break

- The main's rendering is byte-identical after the target plumbing
  (4.1's pin).
- One render path: the lane reads through the same
  `TailScroll` / `styledWindowRows` — no second renderer appears.
- The steer pin lives in the MAIN buffer only (children never steer).
- Every widget mutation site fires its part's `markDirty` — each target
  owns its own parts.
- The lane's rows record under the child's session id.
- The lane's live rows never enter the main's widget→part map (and vice
  versa).

## 5. Explicitly out of scope (phase 5 — after parity)

Parity makes the lane render the FULL body live, which is the O(n²) the
lane's tail window was invented to kill (two subagents → 45%+ CPU and a
hung UI). The optimizations are a separate phase, in this order:

1. the shared amortized closed-block model (free — 4.3 gives the lane the
   same state);
2. the re-applied incremental wrap patch (env-gated,
   `NEXUS_INCREMENTAL_WRAP=1`) — paragraph-level, so the lane inherits it;
3. the app frame budget (33 ms);
4. only if needed: a bounded live WINDOW in the lane's rendering (a
   rendering window over the shared painter — never a second renderer).

The probe scopes `lane_think_render` / `lane_reply_render` stay, so that
phase can measure its own win.

## 6. How this is verified

- A new pure-logic test (`tests/test_lane_render_parity.cpp`) pins the
  parity contract without a terminal: the painters' pure pieces (the
  marquee, the result body, the header builders) move into `src/tui/`
  headers so the test can pin them.
- The clean gate (clean-first test build + main build + the full ctest
  suite) before every commit.
- The live battery (`scripts/loadtest/e2e_subagent_lane2.sh`, the arrow
  protocol) extended with the parity asserts: the lane's tool row
  expands; the lane's settled thinking header carries the duration.
- The operator's live agent is the final check (the rig is a proxy).
