# The child lane must render like the main transcript

Date: 2026-11-14 (revised 2026-11-15)
Status: **the operator's ruling — the lane is a second buffer, not a second
renderer — FULL PARITY, optimizations after**

## The ruling

"THE CHILD BODY SHOULD RENDER THE SAME AS THE MAIN TRANSCRIPT" and "the
child lanes should not need a mini renderer, they should be rendered the
same as the main lane" (2026-11-14).

The operator's 2026-11-15 amendment: **full parity first** — the lane gets
the main's behavior in every respect (the live body, the expandable tool
results, the marquee, the settled thinking header, the durations). The CPU
work that parity costs is a SEPARATE phase, after parity lands.

The original MessageBuffer port (qt-irc-test: "the widget-engine + 1:1
cell readback; THE WIDGET IS THE SOURCE OF TRUTH") already implies this: a
transcript IS a parts buffer + widgets. A lane is the SAME code path with
a DIFFERENT buffer. The lane's bespoke renderer (`childPaint` →
`childGutterRow` → plain `Paragraph`s) is the drift — it is why the lane's
thinking/tool blocks don't expand and don't look like the parent's.

## What already holds (the buffer half — done)

- `ChildLane` owns its own `nexus::TranscriptBuffer` (src/main.cpp, the
  `ChildLane` struct) ✓.
- `TailScroll::setActiveLane(parts, offsetStore)` swaps which buffer the
  SINGLE render path reads ✓; each lane keeps its own scroll offset ✓.
- The lane's rows record under the CHILD session (`childRecord`) ✓.

So the rendering path is already one path — the *producers* are not.

## The measured divergences (the code, 2026-11-15)

The lane's `childPaint` paints through `childGutterRow` (a hand-built
`Label` + `Paragraph` + `Horizontal`), while the main paints through
`makeGutterRow` / `addGutterRow` / `addAgentRow` / `renderToolEvent` /
`collapseThinking`. The divergences that follow:

1. **Tool results do not expand.** The main's result body is a
   `ClickableParagraph` with an `on_activate` toggle and `buildResultBody`
   (the collapsed 3-line fold + "… +N (click to expand)", the diff
   coloring for `edit_file`, the "(no output)" / "(error)" forms). The
   lane's result row is plain `StyledText` of the FIRST LINE — no click
   target, no expansion, no diff highlighting.
2. **The lane's tool rows do not use the arg marquee.** The main runs
   `toolArgMarquee(toolName, toolArg)`; the lane truncates the raw arg at
   60 bytes and concatenates it ("name(arg…)").
3. **The thinking blocks differ.** The main's live block is the
   three-paragraph trio (header / closed blocks / active tail) with the
   amortized closed-block model, and settles into
   `buildThinkHeaderDone` → "∴ ± Thought: <title> · <duration>". The
   lane's is ONE paragraph with a hardcoded "∴ Thinking" header, no
   title, no duration, no settled header form.
4. **The lane has no `ExpandableResult` entries and no job-row map** — so
   the job-settle flip and the toggle's re-anchor logic have no lane
   counterpart.
5. **The lane's live body is tail-bounded** (`laneLiveTail`, 60 lines /
   16 KiB) — the O(n²) guard the operator's 45%-CPU report demanded. Full
   parity means the lane renders the FULL body live; the tail becomes an
   OPTIMIZATION-phase concern (phase 5 below), not a renderer difference.
6. **The lane's settle records a legacy payload** (`dur = -1`, "the
   duration never rode the lane") — parity means the lane carries a real
   duration (the child's first delta → its settle).

## The shape (four green steps + the optimization phase)

### Step 1 — one painter, two targets (NO behavior change)

A small struct the painters read through a current-target pointer (no
signature churn):

```cpp
struct PaintTarget {
  nexus::TranscriptBuffer* parts;                 // the render truth
  std::vector<ToolRowLive>* liveRows;             // the tool rows' dots
  std::vector<ExpandableResult>* expandables;     // the click-to-expand rows
  std::map<std::string, size_t>* jobRows;          // the job id → row index
  std::function<void(const std::string&, const Json::Value&)> record;  // the recorder
  std::function<void(std::shared_ptr<Widget>)> markDirty;  // the part's re-render
};
```

The painters that read the target instead of the main's state:
`appendPara` (6 call sites), `gapBeforeBlockRow` (5), `addGutterRow` (9),
`addAgentRow` (3), `renderToolEvent` (3), `collapseThinking` (1), and the
result body's `toggleResult` (1).

The main's target holds the main's current state — **the main's behavior
is unchanged** (step 1 is a no-op refactor ✓). The target is a POINTER
that the lane swaps for the duration of its event (the same
current-target-pointer pattern the original plan named).

The parts' geometry helpers (`fitPara`, `makeGutterRow`) take the width
from the target's lane (the lane's `parts` has no `width` of its own —
the transcript's realized width is the fit width for both).

### Step 2 — the lane paints through the SAME painters

Each `ChildLane` owns a target (its own `parts`, its own live rows, its
own expandables, its own job map, its own recorder → the child's session
id ✓). `childPaint` sets the current target to the lane's for the
duration of the event and calls the MAIN's painters:

- the child's tool events → `renderToolEvent` ✓ (the same ● / ↳ rows ✓,
  the same marquee ✓, click-to-expand INCLUDED ✓);
- the child's assistant text → `addAgentRow` ✓ (the same markdown + ●
  gutter ✓);
- the child's thinking → the same thinking block ✓ (the header ✓, the
  body ✓, the settled form ✓).

The lane's mini renderer (`childGutterRow`, the lane's private
`thinkPara` / `replyPara`) is deleted ✓.

### Step 3 — the lane's live state is the main's live state

The main's live machinery is per-turn: `TurnFeed` (the reasoning/content
buffers), the live trio (`thinkHeaderPara` / `thinkingPara` /
`thinkTailPara`), `liveReplyPara` / `liveReplyRow`, `collapsedThink`, the
`reasonSpansCache` / `reasonRenderedUpTo` amortization state, and the
segment clock.

Each `ChildLane` gets its OWN copy of that state (the lane's own feed,
its own trio, its own reply row, its own collapsed blocks, its own
amortization cache, its own segment clock) — so the lane's live paint is
the main's `paintLiveBlocks` path, applied to the lane's target.

Parity consequences (all in scope):
- the lane's thinking block settles to "∴ ± Thought: title · duration" ✓;
- the lane's duration is REAL (the child's first reasoning delta → its
  settle) ✓ — the legacy `dur = -1` payload goes away ✓;
- the lane's tool rows resolve FIFO by name like the main's ✓;
- the lane's job rows flip on settle (the lane's own job map) ✓.

### Step 4 — the lane's replay

The lane's rows are recorded under the child's session, so the child's
replay must go through the same target-switching: `replayTranscriptForSession`
gains a lane mode — it paints into the lane's target (the same painters ✓)
instead of the main's. The main's replay path stays byte-identical ✓.

### Step 5 — OPTIMIZATION (after parity — the operator's order)

Parity makes the lane render the FULL body live (the tail window goes
away in step 2/3). That is the O(n²) the tail was invented to kill
(two subagents → 45%+ CPU and a hung UI). The optimization phase, in
order:

1. **the shared amortized closed-block model** (the main's
   `reasonSpansCache` / `reasonRenderedUpTo`) applies to the lane ✓
   (step 3 gives the lane the same state — so this is free);
2. **the re-applied incremental wrap patch** (env-gated,
   `NEXUS_INCREMENTAL_WRAP=1`) applies to the lane's paragraphs ✓ (they
   are `Paragraph`s — the patch is paragraph-level ✓);
3. **the app frame budget** (the 33 ms render wait) covers the lane ✓;
4. only if the above is not enough: a bounded live WINDOW in the lane's
   rendering (a tail VIEW over the shared painter — a rendering window,
   not a second renderer) ✓.

The probe scopes (`lane_think_render`, `lane_reply_render`) stay — they
are how the optimization phase measures its own win ✓.

## The invariants that must not break

- The main's rendering is byte-identical after step 1 (the no-op refactor
  pin) ✓.
- One render path: the lane reads through the SAME `TailScroll` /
  `styledWindowRows` ✓ — no second renderer appears ✓.
- The steer pin lives in the MAIN buffer only ✓ (children never steer) ✓.
- Every widget mutation site fires its part's `markDirty` ✓ — the lane's
  target owns its own parts ✓.
- The lane's rows record under the child's session id ✓ — the lane's
  recorder is the child's ✓.

## The tests (the pins)

- `tests/test_lane_nav.cpp` — unchanged (the order/cycle rules) ✓.
- NEW `tests/test_lane_render_parity.cpp` — the PARITY contract, pure
  logic (no TUI): the lane's target produces the same row SHAPES as the
  main's target for the same event sequence (the gutter glyph + body
  width, the marquee, the result body's collapsed/expanded text, the
  thinking header's settled form + duration). The painters' pure pieces
  (the marquee, the result body, the header builders) move into
  `src/tui/` headers so the test can pin them without a terminal ✓.
- The live battery: `scripts/loadtest/e2e_subagent_lane2.sh` (the arrow
  protocol) — extended with the parity asserts (the lane's tool row
  expands; the lane's settled header carries the duration) ✓.
- The clean gate before every commit ✓.

## The live check

The operator's live agent is the check ✓ (the e2e rig is a proxy ✓). The
lane's rows must look identical to the parent's ✓ and the tool rows must
expand ✓.
