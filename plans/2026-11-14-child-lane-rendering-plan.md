# Plan — the child lane renders like the main transcript

Date: 2026-11-15 (updated 2026-11-16)
Spec: `plans/2026-11-14-child-lane-rendering-spec.md` (the contract — read it
first; this plan translates it into steps)
Status: **ALL STEPS LANDED** (2026-11-16 — the operator's second agent
executed them after the live agent's turn died; the ledger:
`.superpowers/sdd/2026-11-14-child-lane-rendering-plan/progress.md`).

- steps 1-4 ✓ the target plumbing ✓, the shared painters ✓, the lane's
  live state ✓ (the real duration ✓), the subagent replay ✓ (both views ✓)
- the final review (a fresh-context reviewer ✓) reported C1 (a blocker: the
  shared painters' park read AND CLEARED the main's feed ✓ — a lane's park
  killed the main's live reasoning ✓) + I2-I4 + M5-M9 ✓ — ALL FIXED ✓
  (the C1 contract is unit-pinned ✓ by tests/test_paint_target.cpp ✓)
- step 5 ✓ the painters' pure pieces moved to src/tui/transcript_layout.h ✓
  + tests/test_transcript_layout.cpp ✓ pins the row shapes ✓
- step 6 ✓ the lane's live WINDOW ✓ (a render window over the shared
  painter ✓ — the segment text stays full ✓)

Verification: the lane battery 7/7 ✓ (incl. the parity assert ✓) and the
clean gate 41/41 ✓. NOTHING COMMITTED (the operator's rule ✓) — the
operator's live agent is the final check ✓.

## The decisions (in the plan, not in my head)

- **The target is a pointer, not a parameter.** The painters keep their
  signatures; they read `curTarget` (a pointer to the active
  `PaintTarget`). The main's target holds the main's state, so the refactor
  is behavior-preserving by construction.
- **The target owns the widget→part map.** The main's map lives on
  `TailScroll` (`mbufWidgetToPart_`); the lane has no `TailScroll`. The map
  moves into the target so both targets resolve `markDirty` the same way.
  `TailScroll`'s own map becomes the MAIN target's map (the map's owner
  changes, not its content).
- **The target owns the live state.** The thinking trio, the reply row, the
  collapsed blocks, the markdown amortization cache and the segment clock
  move into the target. The main's target holds them; each lane gets its
  own copy. Without this the lane cannot use the main's thinking painter.
- **The fit width is the transcript's realized width for every target.**
  `fitPara`/`makeGutterRow` read `transcript->width` today; both lanes fit
  against it (the lane is the same viewport).
- **Parity before performance.** The lane's tail window stays until the
  parity lands; phase 5 removes it deliberately, with the probe scopes
  measuring the win.
- **THE TARGET OWNS THE ROWS — the widget tree's child list is GONE**
  (2026-11-16 — the operator's ruling: "a single source of truth and
  eliminating the child widget tree list, no duplication"). The transcript's
  layout/render/event-walk all read the PARTS (its `layout()` is fully
  overridden — the children's geometry was never assigned), so the child
  list was a DUPLICATION of the parts. The rows live in the target; the
  transcript widget POINTS at the main target's buffer (`setMainParts`).
- **The live paint takes its TEXT from the caller** (2026-11-16): the
  main's feed or a lane's own buffer; the paragraphs, the amortization and
  the clock stay in the CURRENT target's live state. The feed's dirty gate
  belongs to the MAIN's callers (a lane's paint must not consume it).
- **The park takes the segment text as an argument** (2026-11-16): the
  main's feed (cleared in place) or a lane's own buffer. The lane's
  settled header carries a REAL duration (the legacy `dur = -1` is gone).
- **The session replay paints into BOTH views** (2026-11-16 — the
  operator's ruling: "we need subagent replay also"): the main's view
  (byte-identical) and the child's lane — the lane IS that session's
  view. The lane also replays its session when it is created.

## Step 1 — the target plumbing (NO behavior change)

**Files:** `src/main.cpp` (the painters + the target struct).

**What to change**

1. Define `struct PaintTarget` (near the existing `ToolRowLive` /
   `ExpandableResult` structs): the parts buffer + its widget→part map +
   its `markDirty`, the live tool rows, the expandable results, the job-row
   map, the recorder, and the live state (the thinking trio, the reply row,
   the collapsed blocks, the amortization cache, the segment clock).
2. `curTarget` — a pointer to the active target; the main's target is
   created first and the painters read through it.
3. Route through the target: `appendPara`, `gapBeforeBlockRow`,
   `addGutterRow`, `addAgentRow`, `renderToolEvent` (the dot recolor, the
   expandables, the job map), `collapseThinking` (its `markDirty`), the
   result toggle (`toggleResult`), and the recorder calls.
4. The main's target owns today's state verbatim — the main's output must
   be byte-identical.

**How to verify**

- The build is clean (`cmake --build build`).
- The clean gate: `cmake --build build --clean-first --target tests &&
  cmake --build build && ctest --test-dir build` (all 38 green).
- The live battery: `scripts/loadtest/e2e_subagent_lane2.sh` (6/6) — the
  main's rendering must be unchanged.

**Commit:** `the transcript's painters read a target, not the main`

## Step 2 — the lane paints through the shared painters

**Files:** `src/main.cpp` (`childPaint`, `childGap`, `childGutterRow`,
`childRecord`).

**What to change**

1. Each `ChildLane` owns a `PaintTarget` (its own parts, its own map, its
   own live rows, its own expandables, its own job map, its own recorder →
   the child's session id).
2. `childPaint` swaps `curTarget` to the lane's for the duration of the
   event, then calls `renderToolEvent` / `addAgentRow` / the thinking
   painter.
3. Delete `childGutterRow` and the lane's private `thinkPara` /
   `replyPara`; the lane's rows come from the shared painters.

**How to verify**

- The clean gate (all green).
- The live battery: `e2e_subagent_lane2.sh` — the lane's tool rows now
  expand, and the lane's rows match the parent's shape.
- The operator's eye: the lane's rows look identical to the parent's.

**Commit:** `the child lane paints through the main's painters`

## Step 3 — the lane's live state is the main's live state

**Files:** `src/main.cpp` (`ChildLane`, the live painters).

**What to change**

1. The lane's live state (the thinking trio, the reply row, the collapsed
   blocks, the amortization cache, the segment clock) is the target's live
   state — each lane has its own.
2. The lane's reasoning paints through the main's live-thinking path (the
   trio + the amortization model).
3. The lane's settle parks the block with `buildThinkHeaderDone`; the
   lane's duration is real (first delta → settle) and rides the recorded
   payload (the legacy `dur = -1` goes away).
4. `/thinking` toggles the focused lane's body the way it toggles the
   main's.

**How to verify**

- The clean gate.
- The live battery: the lane's settled header carries the duration.
- The new unit test (below) pins the header/duration builders.

**Commit:** `the lane's thinking block is the main's thinking block`

## Step 4 — the lane replays like the main

**Files:** `src/main.cpp` (`replayTranscriptForSession`).

**What to change**

1. The replay paints into the target of the session it replays (the main's
   target for the main; a lane's target for a child session).
2. The main's replay path stays byte-identical.

**How to verify**

- The clean gate.
- `scripts/loadtest/e2e_resume.sh` (the main's replay) and the lane
  battery (the child's rows replay into the lane).

**Commit:** `the lane replays through the same painters`

## Step 5 — the parity test (the pin)

**Files:** `tests/test_lane_render_parity.cpp` (new), `tests/CMakeLists.txt`,
`src/tui/` (the painters' pure pieces move into headers).

**What to change**

1. Move the pure pieces (the arg marquee, the result body builder, the
   thinking header builders) into `src/tui/` headers so the test can pin
   them without a terminal.
2. The test pins the parity contract: the lane's target and the main's
   target produce the same row shapes for the same event sequence (the
   gutter glyph + body width, the marquee, the result body's
   collapsed/expanded text, the thinking header's settled form + duration).

**How to verify**

- The test fails before the moves (it cannot compile without the headers)
   and passes after.
- The clean gate.

**Commit:** `the lane's parity contract is pinned`

## Step 6 — the optimization phase (after parity)

**Files:** `src/main.cpp`, `third_party/nexus-tui/` (if the window needs a
library seam).

**What to change (in order)**

1. Verify the amortization model covers the lane (it should — step 3 gives
   the lane the same state).
2. Verify the incremental wrap patch covers the lane's paragraphs.
3. Measure with the probe scopes (`lane_think_render`, `lane_reply_render`).
4. Only if the CPU is still high: the bounded live window (a rendering
   window over the shared painter).

**How to verify**

- The probe numbers before/after (the operator's probe).
- The live battery with two children (the 45%-CPU report's repro).

**Commit:** one commit per measured win.

## The risks (named, with the mitigation)

- **The main's rendering drifts.** Mitigation: step 1's byte-identical
  pin (the battery + the operator's eye), and the main's target holding
  today's state verbatim.
- **The lane's rows leak into the main's map.** Mitigation: each target
  owns its own map (step 1); the lane's rows are registered in the lane's
  target only.
- **Parity costs CPU.** Mitigation: step 6 measures and optimizes; the
  probe scopes are already in place.
- **The uncommitted tree.** The parity work lands on top of the operator's
  in-flight changes (the context-window resolution, the config/schema
  changes, the re-applied incremental wrap). Every step's gate runs
  against that tree.

## The upstream delta (2026-11-16 — the operator's pointer)

`~/claude/cpp-tui` is four commits ahead of our vendored base (`d7a4d0b`):
`3ab1f31` (an Escape followed by a mouse report must not parse as
Alt+Escape; the parser emits a standalone Escape and flushes on the read
timeout), `3690d52` (the Windows VK_ESCAPE record), `1736a53` (the
SPDX header), and `4ab884e` (the input/event-loop overhaul: UTF-8
assembled into one key event, bracketed paste held across read gaps, CSI
parsed per ECMA-48 with SS3/Home/End/F-keys, the pending resize applied
without timers, the paste flushed after a second of silence, the UTF-8
validation, the clipboard hardening).

**This is a separate, deliberate change** — not mixed into the parity
work. Re-vendoring means re-basing our patch list
(`third_party/nexus-tui/README`) and re-evaluating every patch against the
upstream fixes, which supersede ours where they overlap (the incremental
wrap patch and the frame-budget patch touch the same header). The
mouse/key changes bear directly on our lane navigation (the arrow
protocol and the Escape-to-return), so the re-vendor lands after the
parity work and gets its own gate.
