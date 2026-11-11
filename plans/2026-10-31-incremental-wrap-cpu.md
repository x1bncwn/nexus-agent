# Plan — incremental wrap for the live reasoning body (CPU: 72% → target ≤5%)

> **STATUS 2026-11-01: REVERTED — DO NOT IMPLEMENT AS WRITTEN.**
> This plan was executed (incremental wrap + span binary search + frame budget +
> paint-post coalescing + a line-count cache) and **none of it produced a
> measurable benefit** — the operator's verdict: "none of your changes have
> yielded any measurable benefit… you are just making it worse and obfuscating
> the real cpu drain." All of it is OUT of the tree: the vendored TUI and
> `src/main.cpp` are back to HEAD.
> The only real win was the **span binary search** (71.8% → 60.9%) — it was
> reverted too, but it is the one edit worth re-testing in isolation.
> The measurements below are still valid and still the map of the problem.
> The lesson: **one change, one A/B, one number** — if the number does not
> move, revert immediately.

## The measurements (the honest single-path harness, 2026-10-31)

`scripts/loadtest/cpu_honest.py`, MODE=thinklong, the reasoning body
**visible** (the operator's mode, Ctrl+T):

| run | stream CPU | peak | verdict |
|---|---|---|---|
| body visible | **71.8% avg** | **93.6%** | VALID (render proof passed) |
| body collapsed | 9.2% avg | 12.0% | INVALID-by-proof (collapsed hides the payload) — used only to isolate the cost |

- The per-second trace RISES monotonically across the turn
  (`21 45 56 60 68 72 78 81 85 84 86 90 94 92 93`): the signature of
  **O(n²)** — the cost per paint grows with the body.
- The collapsed run isolates the attribution: **~62 CPU points are the
  visible body's re-wrap**; everything else (SSE fold, event sink,
  transport, the collapsed header) costs ~9%.

## The root cause (in the vendored TUI)

`Paragraph::render` (third_party/nexus-tui/nexus_tui.hpp:3614) rebuilds
the ENTIRE layout whenever `content_version_` changes:

1. `wrap_text_static(plain, width, …)` over the whole text (:3852),
2. `prepare_text_for_render` per wrapped line,
3. a full `prepare_text_for_render(plain)` decode of the whole body.

The live reasoning body grows on every delta → the version bumps → the
whole body is re-wrapped AND re-decoded on every paint. The existing
vendored patch (the `content_version_`-keyed wrap-layout cache) only
helps an UNCHANGED paragraph — precisely the case that never occurs
during a stream (the "250ms repaint costs zero wrap work" contract holds;
the streaming case was never covered).

The app-side paint coalescing (one post outstanding) and the 33ms frame
budget reduce the number of paints but not the per-paint cost, so they
cannot fix this — the measured 72% was WITH both.

## Option A — incremental (prefix-extension) wrap  ← RECOMMENDED

Make the wrap cache handle a GROWING body instead of only a static one.

- Keep the plain text the layout was built from (a copy) beside the
  cached lines.
- On a content change, if the new text **starts with** the cached text
  (the streaming case: the body only grows) and every layout input
  (width, indents, wrap flags) is unchanged → the cached layout is
  still valid except for its LAST line (a new word can re-flow it) →
  re-wrap **only from the last cached line's start** and append.
- The suffix's first line must use the HANGING indent (it is not the
  paragraph's first line) → the wrap helper needs a variant that
  continues with the hanging indent and the "not first line" width.
- Cost per delta: **O(delta)** instead of O(body) → the turn becomes
  O(stream size), and the CPU should land near the collapsed-mode level.
- Correctness oracle (the test): for every prefix-extension, the
  incremental layout must be **byte-identical** to the full re-wrap —
  a strong, cheap invariant.

Risks: the vendored file is upstream's contract → the patch must be
listed in `third_party/nexus-tui/README` with its reason ✓ and
live-verified ✓; a wrap bug would corrupt the reasoning display →
the equality oracle catches it before it ships ✓.

## Option B — app-side adaptive paint throttle (the cheap mitigation)

Scale the paint interval with the body size (e.g.
`max(33ms, bytes/100KB × 33ms)`), so the per-second re-wrap cost stays
bounded regardless of body length.

- Touches no vendored code ✓; tiny, low-risk ✓.
- DOES NOT fix the O(n²) (a longer turn still costs more per paint ✓)
  and it buys CPU with **lag**: the visible body falls behind the
  stream ✗ — the "significant rendering delay" the operator reported
  would grow, not shrink ✗.

## Option C — render only the body's tail

Ruled out by the operator ("no tail cap") ✗.

## Recommendation

**Option A** (the real fix; O(delta) per delta, no lag), with **B** as
the fallback only if A proves too invasive for the vendored file.

## Validation (before any commit)

1. `tests/test_wrap_spans.cpp` (the wrap-cache regression suite) +
   a new case: the incremental layout == the full re-wrap, for several
   prefix extensions (mid-word, mid-line, across a paragraph break).
2. The clean gate: `cmake --build build --clean-first --target tests &&
   cmake --build build && ctest --test-dir build` (the suite takes
   7-9 min; the subagent test is the long one).
3. `scripts/loadtest/cpu_honest.py` with the body VISIBLE → the stream
   CPU must drop from 71.8% to ≤5% (the same VALID harness, the same
   seed of the stream).
4. Live eyeball: the reasoning body must wrap exactly as before (the
   vendored patch is visible in the app).
5. The e2e lane battery (6/6) — unchanged by this patch, but it must
   stay green.
