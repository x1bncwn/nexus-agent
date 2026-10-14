# CPU pass — content-space offscreen transcript (2026-10-13)

Status: DESIGN (operator-approved direction, handoff 2026-10-12/13). Phase 0
(baseline measurement) FIRST — no implementation until the before-numbers
exist. Same evidence-first discipline as the scroll plan.

## Problem (the evidence on file)

- Sustained reasoning streams burn firehose-class CPU. The thinklong
  harness measured 65-76% (revendor) vs 42-70% (fork) — parity across the
  vendor swap, proving the cost is the APP'S RENDER ARCHITECTURE, not the
  vendored header.
- A live 2-minute continuous GLM reasoning stream logged the same class
  (18:12:51→18:14:52 session log).
- The operator's live short-burst reading is ~1.1% — short bursts are fine;
  the SUSTAINED shape is the target.
- The 2026-10-10 live-trio fix amortized the markdown side (closed blocks
  render once; tail O(active block); header O(1)), but the App-level render
  still does buffer-clear + full layout + paint-ALL-rows + diff per frame.
  The vendored Paragraph wrap cache makes per-row wrap free on repaint, but
  the render WALKS every transcript row every frame regardless.
- Cost model: per-frame O(N_rows) paint-walk at frame rates that track
  delta arrival (App::post drains → one render per burst; a continuous
  flood = continuous frames). The transcript holds every row ever painted,
  so the walk also grows with SESSION length even when the live segment is
  small.

## Design (operator-approved: append-only content-space offscreen)

- Each transcript row paints ONCE, at a fixed content-y, into an offscreen
  buffer owned by the transcript widget. The transcript is append-only:
  rows never move once painted.
- THE LAYOUT WALK DIES TOO, not just the paint walk (review edit,
  2026-10-14): today every frame runs distribute_flex over ALL rows —
  O(N_rows) per delta even when nothing moved. Fixed content-y is assigned
  AT APPEND (y_prev + fixed_height, stored per row); the layout pass skips
  settled rows entirely and only walks the tail region. Without this the
  offscreen fixes paint while layout still burns O(N) per frame.
- render() becomes a viewport blit: copy the
  [scroll_offset, scroll_offset+height) window into the live buffer —
  memcpy-class, O(viewport) instead of O(content).
- Per delta: only the new/changed TAIL rows paint into the offscreen.
- Rows that CHANGE in place (live reply body, the thinking trio,
  click-to-expand toggles, parked-block merges) repaint their bounded
  offscreen regions — a known, enumerated set.
- Upstream stays gospel: the work lives app-side (TailScroll / a
  TranscriptBuffer composition); the upstream render loop is untouched.
- Scroll semantics unchanged: pinTail / tailOffset / the Phase-1 sticky
  hold operate on the same content_height and scroll_offset; the blit must
  reproduce the current paint exactly at every offset.

## Phases

- Phase 0 — BASELINE (no code changes): /proc-pinned CPU sampling of the
  app pid across a thinklong run (idle → stream start → sustained windows
  30s/60s/120s → settle). Fill the BEFORE table below. The operator's
  phone reading on a real NIM stream stays authoritative for the live
  claim; thinklong is the sanctioned synthetic stand-in.
- Phase 1 — skeleton behind an env flag (NEXUS_OFFSCREEN=1): offscreen
  alloc/growth, append-path paint-at-content-y + content-y assigned at
  append (the settled-row layout skip — see the design bullet), render()
  = blit, scroll correctness (offset/pin identical to the current path).
- Phase 2 — targeted-repaint correctness: live-trio in-place updates,
  parked-block merge, click-to-expand, resize (full offscreen repaint —
  re-wrap), theme switch (full re-tint repaint), visible-flag flips, and
  the COMPOUND GUTTER ROWS ([gutter][body] Horizontals — the review
  edit, 2026-10-14: their region repaint is the fiddliest case; the whole
  row's bounded region must repaint atomically when either child changes).
- Phase 3 — A/B (same thinklong run, flag off vs on) fills the AFTER
  table; gate 20/20 + harness matrix (longreply, ordermix, thinklong) +
  pty/live verify; then default-on (operator call: remove flag vs config
  knob).

## Constraints

- No vendored-header edits (app-side only); if an upstream seam becomes
  strictly necessary it goes through the README patch process with
  measurement.
- Rendering-contract suites stay green: wrap_spans, input_multiline,
  clickable_paragraph, mini_highlight.
- The Phase-1 scroll fix (sticky hold, unified clamp, explicit re-arms)
  must hold unchanged under the offscreen path.

## BEFORE (Phase 0 fills)

| window | CPU% (thinklong, fresh app) |
|---|---|
| idle, pre-submit | |
| stream 0-30s | |
| stream 30-60s | |
| stream 60-120s | |
| settle (post-turn idle) | |
