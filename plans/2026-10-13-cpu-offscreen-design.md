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

## PHASE-1 INTERIM A/B (2026-10-14, skeleton only — honest result)

Same harness, same window discipline (thinklong 15s window, fresh app,
/proc-pinned):

| path | stream CPU% | idle | settle |
|---|---|---|---|
| offscreen OFF (BEFORE) | 24.4% (user 20.2) | 1.6% | 0.0% |
| offscreen ON (Phase-1 skeleton) | 27.9% (user 24.2) | 1.8% | 0.0% |

Verdict: NO WIN YET — slightly worse, within run-to-run variance. The
skeleton is functionally correct (pty-verified: scroll, drag-release
re-arm, parks, renders all intact; the terminal write surface DID shrink —
RAW_BYTES 20K to 7K on the same driver script, so the diff emission
improved), but the CPU win requires killing the LAYOUT WALK, exactly as
the review edit predicted: upstream layout() still runs distribute_flex
over ALL rows every frame, AND the Phase-1 layout-sync loop adds its own
O(N_rows) pass per layout. The paint-walk saving is currently offset by
the sync pass + blit overhead. Phase 2 (settled-row layout skip —
content-y assigned at append, layout walks only the tail region) is where
the win must come from. Do not default-on; keep NEXUS_OFFSCREEN gated.

## PHASE-2 A/B (2026-10-14 — the settled-row layout skip)

Same harness, same window discipline; three runs (run-to-run variance
controlled by an OFF control re-run):

| path | stream CPU% (turn 1, sustained) | idle | settle |
|---|---|---|---|
| offscreen OFF (original BEFORE) | 24.4% (user 20.2) | 1.6% | 0.0% |
| offscreen ON, Phase-1 skeleton | 27.9% (user 24.2) | 1.8% | 0.0% |
| offscreen OFF (control re-run) | 18.3% (user 14.3) | 1.6% | 0.0% |
| offscreen ON, Phase-2 layout skip | **15.5%** (user 12.6) | 1.6% | 0.0% |

Verdict: THE SKIP DELIVERS. Phase-2 ON (15.5%) beats BOTH OFF runs
(24.4%, 18.3%) and the Phase-1 skeleton (27.9%). Against the same-day
OFF control: 18.3 → 15.5 = ~15% relative, and the user-side (the
render-walk cost) dropped 14.3 → 12.6. The full win is bounded by what
remains: App::render's whole-buffer diff + the dirty-pump + blit still
touch every frame, and upstream still walks ALL rows for the PAINT side
when a full repaint fires — but the steady-state streaming frame no longer
runs distribute_flex over the settled transcript. Functional: pty-verified
identical behavior (drag-release re-arm, parks, submits, renders; the
Phase-1 scroll contract holds). Still env-gated (NEXUS_OFFSCREEN=1),
NOT default-on — Phase-3 (A/B with the full matrix + phone pass) gates
that decision.

### LIVE datapoint (operator, 2026-10-14)

The operator's live NIM session on the current binary never exceeded 5.7%
across the whole run — the authoritative live number (standing rule: live
beats synthetic). Consistent with the known harness gap: thinklong is a
30ms/chunk firehose while NIM's real delta pace is far gentler, so the
synthetic 24.4/18.3/15.5% figures measure per-frame cost UNDER STRESS,
not live typical. What live short bursts do NOT expose is the O(N_rows)
growth question — whether per-frame cost climbs with session length. That
is exactly what Phase 3's contiguous windows answer (one app, growing
transcript, fresh server per turn).

## BEFORE (Phase 0 fills — measured 2026-10-14, current tree)

| window | CPU% (thinklong, fresh app) |
|---|---|
| idle, pre-submit | 1.6% (user 0.6 sys 1.0) |
| stream 0-30s | 24.4% sustained (user 20.2 sys 4.2; 15s thinklong window) |
| stream 30-60s | not measured — see notes |
| stream 60-120s | not measured — see notes |
| settle (post-turn idle) | 0.0% |

Phase-0 measurement notes (scripts/loadtest/cpu_baseline.py, /proc-pinned
utime+stime, pty-spawned app, thinklong server on 8077):

- The 24.4% IS the sustained-stream number on the CURRENT tree — which
  already carries the 2026-10-10 live-trio amortization (closed-block cache
  + dirty gate). The 65-76% in the problem statement predates the trio
  fix; the offscreen pass now targets the REMAINING per-frame walk cost
  (buffer-clear + layout-all + paint-all + diff).
- thinklong is once-per-server-process (`_thinklong_sent`): turns 2-3 of
  the run hit the gate (1.9% / 0.2% — those windows measured post-stream
  short-reply + idle, NOT sustained streaming). Contiguous 30/60/120s
  windows need a fresh server per window; deferred to the Phase-3 A/B
  where BOTH sides share the same window discipline, keeping the
  before/after comparison honest.
- User-dominated (20.2 of the 24.4) — consistent with the render-walk
  cost model, not syscall/IO overhead.
- Post-stream idle 0-2% and settle 0.0%: the idle-loop fixes hold; the
  offscreen pass does NOT need to address idle.
