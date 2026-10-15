# mbuf fidelity + merge — the ONE-path implementation plan (2026-10-15)

Spec: the operator's FINAL ARCHITECTURAL RULING (progress.md 2026-10-15) +
the honest live CPU table (measured 2026-10-15, NIM glm-5.3, showThinking=ON):

| path            | stream avg | peak  | idle at rest |
|-----------------|-----------|-------|--------------|
| stock walk       | 15.6%     | 62.9% | 13.0%        |
| NEXUS_OFFSCREEN  |  5.7%     | 41.9% | 22.6%        |
| NEXUS_MBUF       |  4.3%     | 37.0% |  3.0%        |

Fresh-session idle 0.0% everywhere. Target after merge: stream avg <10%,
idle <=1%. ALL paths still show 30-60% BURST clusters = per-delta O(block)
moments — this plan kills the class at the root.

## The design (ruling-faithful)

**Parts own their WIDGET; the widget IS the format engine; the paint is a
blit of cached rendered rows.** No parallel wrap implementation survives.

- `MbPart` gains `std::shared_ptr<nexustui::Widget> widget_` (Paragraph for
  bodies; the Horizontal [gutter Label][body] for gutter rows; gap rows keep
  the trivial blank). `wrapAt(width)`: assign geometry (x=0, y=0, width),
  `layout()` compound rows (the offscreen pass already proved this), render
  into an owned per-part `nexustui::Buffer`, READ BACK the cells into the
  cached `rows()` (content/fg/bg/bold, 1 cell = 1 buffer cell — wide-char
  skip cells read back verbatim → paint 1:1 → **fidelity by construction**).
  DELETE `buildFlat`/`wrapCells` (the parallel reimplementation = every
  fidelity bug). `hangIndent` machinery dies with it (the compound widget
  renders the gutter layout itself).
- Colors: the widget render RESOLVES is_default against its base (the
  Paragraph contract) → the buffer holds resolved colors → the mbuf paint's
  resolve-against-widget-base fallback DELETES.
- **The bounded contract survives via paragraph-granular segmentation** (the
  key insight): rendering a widget per delta re-wraps its WHOLE text, so the
  LIVE tails (reasoning body / reply body) must not be one monolithic part.
  The tail feeders split at TOP-LEVEL blank lines, FENCE-AWARE (never split
  inside ``` fences — track fence state across appends, incremental scan of
  new text only):
    - each CLOSED segment -> its OWN part: mini_highlight spans built ONCE,
      widget set_styled ONCE, rendered ONCE, never touched again;
    - only the OPEN trailing segment re-renders per delta (O(one paragraph),
      not O(block)) — the 30-60% burst class dies here;
    - block close (reasoning settle / reply Done) closes the open segment.
- `TranscriptBuffer` unchanged in role: registry + fixed content-y stacking +
  `windowRows` viewport read; hide/show = part.visible + widget->visible.
- Mouse: hit-test content-y -> part -> forward the event to the OWNED widget
  (ClickableParagraph's press/release machine) -> re-render that part ->
  **tap-to-expand closes by construction** (today: no event routing at all).

## Steps (each: implement, unit/verify, commit after clean gate)

1. **MbPart widget-per-part + readback** (mb_part.h): widget member,
   wrapAt->render-into-Buffer+readback, delete buildFlat/wrapCells/hangIndent
   paths, keep visible/dirty/contentHeight/rows API. Tests: test_mb_part
   rewritten — golden rows == direct Paragraph render into a Buffer at the
   same width (fidelity-by-construction pin); bounded pin becomes "closed
   part re-wrap = zero work" (clean widget render = the content_version_
   cache contract).
2. **Creators switch** (main.cpp): appendPara/gap/gutter hand the widget to
   the part (registry already maps them); gutter rows become compound-widget
   parts; gap = trivial blank part. fitPara stays (it feeds fixed_height).
3. **Live-tail segmentation** (main.cpp ~2080-2188): the reasoning-tail +
   reply-tail appenders become segment feeders (fence-aware splitter, closed
   segment -> new part via mini_highlight once; open segment re-renders per
   delta). Park/collapse maps to part.visible + widget visible (the parked
   think blocks). Session restore builds parts from history through the SAME
   creators.
4. **Mouse routing**: the TranscriptBuffer render widget forwards mouse
   events by content-y hit-test to owned widgets; re-render dirty part.
   Battery: tap-to-expand on tool rows (fake server toolloop mode).
5. **Gates OFF + deletion**: remove NEXUS_MBUF/NEXUS_OFFSCREEN branches,
   the widget-tree walk (ScrollableVertical::render path), the offscreen
   dirty-pump + trio/park/dirty machinery — parts are THE transcript. Keep
   the diff-based App::render output (unchanged contract).
6. **Honest A/B re-profile** (cpu_live.py, same protocol): target stream
   <10% avg, idle <=1%; investigate any residual (the mbuf 3.0% idle and the
   burst clusters must both be explained or fixed — audit items: per-delta
   persistence, uiTick shape, post-burst render coalescing).
7. **Live battery + phone pass**: thinklong/toolloop/ordermix + colors,
   gutter, reasoning states, you-row band, collapse/expand, tap-to-expand.

## Risks / open questions
- Paragraph height measurement post-fit (fixed_height) drives part height —
  same lesson as offscreenFullRepaint's stale-h fix (re-read current height).
- The queued-prompt/steer rows and info/error rows route through the same
  creators (no special cases left behind).
- The 250ms tick during busy: spinner is header-side; verify no per-tick
  part re-render sneaks in (the burst audit).
- Never regress: argv-only shell, DB integrity, no new threads.
