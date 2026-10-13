# Scroll & live-segment stability — design (2026-10-13)

Author: the operator's live GLM agent (the unauthorized-fix author, now through
the front door — measured, planned, evidence-gated). Captured verbatim by the
revendor session. Execution order: Phase 0 → 1 → 2. No vendored-header edits.

## Issue 1 — drag-scroll snap-back on soft-KB hide

Mechanism (from the code): the pin target and the re-arm test use *different
geometry epochs*. `tailOffset() = content_height - height + 2` — when the KB
hides, height grows ~15 rows and the pin target shrinks by 15 instantly. But
the user's `scroll_offset` only gets re-based if they were following (layout
re-pins). Two disagreements then bite:

1. Stale-offset re-arm. The re-derivation at paint time
   (`followTail = scroll_offset >= tailOffset()-1`) judges the user's
   position against the *new, smaller* target. A user who was even 10–14 rows
   up pre-hide still reads as "at the bottom" → follow re-arms → `pinTail()`
   yanks them down. The height-change branch (keeps follow state) only guards
   the one paint where `height != seenHeight` — the next paint re-derives
   from the stale position. And `seenHeight` can be arbitrarily stale on
   idle turns because `paintLiveBlocks` is dirty-gated.
2. Two clamp formulas disagree. The drag handler clamps to
   `maxScroll = content_height - height`, but the pin sets
   `offset = maxScroll + 2` (the +2 blank rows). A following user's pinned
   offset is *beyond* the drag clamp — dragging down snaps 2 rows, and any
   offset in that window reads "following" to the re-derivation but
   "overscrolled" to the drag clamp.

Fix (Phase 1): the only position-based re-arm is the path that fires without
a user gesture — kill the whole class: a drag sets a sticky manual-scroll
hold (the shape of the preserved unauthorized `dragBrokeFollow` diff, now
through the front door): drag → `followTail=false` + `hold=true`; the
position re-derivation cannot re-arm while `hold` is set; `hold` clears on
explicit gestures only — End key, submit, dragging to the bottom and
releasing, turn start. Wheel/keys keep the existing tolerance behavior.
Plus: unify the drag clamp to `tailOffset()` so pin and clamp share the
single source of truth.

## Issue 2 — steer rows / output below an active thinking block bouncing

Mechanism: the live reasoning trio's height is not stable between paints.
The tail para toggles `visible = !tailSt.empty()` — when a block closes
(`\n\n` found) the tail momentarily renders empty → para hides →
`content_height` shrinks; next delta → tail visible again → content grows
back. `content_height` oscillates → the pin target oscillates → the viewport
shifts, and every row appended below the live segment (steer notices, tool
rows, next-round replies) rides those height deltas up and down. Steer rows
make it worst because they append *below* the active segment mid-stream,
exactly where the churn is.

Fix (Phase 2): height stability for the live segment, app-side only:
1. Tail-para floor — once the tail para becomes visible it keeps a 1-row
   minimum until the segment parks; no hide-on-empty toggles mid-stream.
2. Monotonic pin guard — between turn start and park events, the pin target
   never moves *up*: `pinTarget = max(pinTarget, tailOffset())`; shrinks are
   legal only at one-shot events (park/collapse), which are the transitions
   the operator already ruled on. Rows painted below the segment then hold
   their content-y.

## Execution order

- Phase 0 — instrument, no behavior change: env-gated trace
  (`NEXUS_TRACE_SCROLL`) at pinTail, the re-derive branch, drag clamp, tail
  visible-flips, park events, steer appends. Reproduce both on the harness
  (thinklong + mid-stream Ctrl+S steer; ordermix for interleave) and on the
  phone for the KB-hide drag. Evidence confirms/refutes each mechanism
  before any fix lands.
- Phase 1 → gate + phone-verify (drag holds after KB hide; bottom-drag/End
  re-arm).
- Phase 2 → gate + harness verify (rows hold position once painted; steer
  rows stable).
- No vendored-header edits — both fixes are main.cpp-side, upstream stays
  gospel.

## Session-note additions (revendor session, 2026-10-13)

- Phase 2's monotonic guard must treat the once-per-reply park
  (`replyParkArmed`) as a legal shrink event — it already is one per the
  plan's "park/collapse" carve-out.
- The +2 blank rows in `tailOffset()` are deliberate design ("permanent
  blank under the content") — the drag-clamp unification must allow the +2
  window (match the pin), not remove it.
- Priority slot: after permissions (the queue order is memory hole [DONE,
  71aaebf] → permissions → this plan → CPU pass).
