# nexus-tui re-vendor audit — fork.diff classified against upstream main (2026-10-11)

Base of comparison: upstream `jonoton/cpp-tui` main (18,253 lines, includes the
bebac selection/clipboard/UTF-8 merge) vs our vendored header @ 680e0c3
(18,465 lines). Raw diff: ~600 added / ~394 removed lines across ~40 hunks.
Much of the raw diff is upstream's own evolution since our old vendoring base —
those hunks are ADOPTED by taking upstream wholesale. Only the hunks where OUR
change has no upstream equivalent need a verdict. Re-apply source of record:
commit 680e0c3's header state.

## Verdicts

| # | Patch (README) | Upstream status | Verdict | Reason / evidence |
|---|---|---|---|---|
| 1 | Span boundaries count chars not bytes | SUPERSEDED | DROP | Upstream `SpanPos` map advances by `prepare_text_for_render(span.text).size()` = CHAR count; upstream added `count_codepoints`/`utf8_substr` for the same bug class. Pin with the regression test (em-dash span boundary). |
| 2 | StyledText::colored_italic | ABSENT upstream | DROP | `grep -rn colored_italic src/` = zero usages. Dead API. |
| 3 | Span-native wrap/paint core | SUPERSEDED (mostly) | DROP the core | Upstream render is char-based, has the wide-char-adjacency fix (cells after width-2 glyphs render), colors via the char-indexed span_map. The fork's stream core solved problems upstream has since fixed natively. Keep its BEHAVIOR pinned by the regression suite; keep its CPU goal via #4. |
| 4 | content_version_ wrap cache | ABSENT upstream | RE-APPLY | Upstream re-wraps + rebuilds span_map EVERY paint — the 25%-CPU burn on live streams (operator-verified pre-#4). Port the cache over upstream's render: key = content_version_ (set_text/set_styled) + width + first_line_indent + hanging_indent + word_wrap; cache = wrapped lines + span_map. |
| 5 | App::focus_on_click (default true) | ABSENT upstream | RE-APPLY | Chat app must set false (taps can't steal Input focus). |
| 6 | ClickableParagraph | N/A — app-side header | KEEP as-is | Lives in src/tui/clickable_paragraph.h, not the vendored file. Verify its widget-API deps compile post-swap. |
| 7 | Mouse DECSET 1000/1002/1003/1006 enable | SUPERSEDED | DROP | Upstream enables `1003` (all-motion — covers press+drag) + `1006` (SGR) + `2004` (bracketed paste, a bonus). |
| 8 | Ambiguous-width glyphs count 2 | DEAD | DROP | Reverted pre-re-vendor (measured: diff-renderer cursor-belief contract). Upstream narrow = gospel. |
| 9 | ScrollableVertical scrollbar_visible_ (reserve only when painted) | ABSENT upstream | RE-APPLY | App sets `transcript->scrollbar_visible_ = false`; upstream reserves unconditionally. |
| 10 | Terminal::width_safety_ + set_width_safety | ABSENT upstream | RE-APPLY | Phone terminals reporting more columns than they render (measured: 67 reported, edge chars lost). App applies from config `ui.width_safety`. |
| — | TAB expansion to 4 spaces in prepare_text_for_render | ABSENT upstream | RE-APPLY | Upstream emits raw `\t` as a width-0 cell; the diff renderer then emits the control byte and the TERMINAL jumps to its own tab stop, shifting every following cell on the line. Never emit control characters into the grid. |
| — | Misc Symbols (2600-26FF) + Dingbats (2700-27BF) narrow | ABSENT upstream — upstream STILL counts them wide | RE-APPLY | Phone-measured: ✻ ❯ ✿ ✂ render 1 cell; counted-2 desyncs the diff renderer per glyph (the "❯w"/"Kp4" corruption). Upstream's 3-glyph override (✓✗⚠) does not cover this class. Remove both ranges from upstream's wide list. |

## Watchlist (compile-time + live-time risks the swap must verify)

- Event API names the app uses: `mouse_left/mouse_motion/mouse_drag/mouse_release`,
  key codes 1001/1002 (PgUp/PgDn), 1003/1004 (Home/End), 1065/1066 (wheel), and
  **1090 (focus-in)** — 1090 is a fork-synthetic code; upstream may emit a
  different focus event (1004 is bracketed paste upstream!). main.cpp's
  focus-in wake may need re-pointing.
- `App::post` thread-safety (the whole actor backflow depends on it) and the
  5-arg `register_key(..., consume)` overload.
- `Buffer::set` clip semantics and the Terminal diff renderer's cursor-belief
  loop (`cur_x = x + utf8_display_width(content)`) — must match upstream's
  stock; our regression suite pins alignment.
- `ScrollableVertical` members the app touches: `content_height`,
  `scroll_offset`, `get_children()`, `tailOffset`-era behavior lives in
  main.cpp's TailScroll (app-side, safe).
- `StyledText` API: `add/colored/colored_bold/spans/plain_text/empty`.
- Paragraph public API the app uses: `set_styled`, `text`, indents,
  `preserve_whitespace`, `fixed_height`, `visible`.
- The 250ms uiTick + `App::post` cadence — unchanged app-side.

## KEEP list (the only patches over fresh upstream)

1. Wrap cache (#4, CPU-critical — Task 3).
2. `focus_on_click` (#5 — Task 4).
3. `scrollbar_visible_` (#9 — Task 4).
4. `width_safety` seam (#10 — Task 4).
5. TAB expansion (Task 4).
6. Misc Symbols/Dingbats narrow (Task 4).
