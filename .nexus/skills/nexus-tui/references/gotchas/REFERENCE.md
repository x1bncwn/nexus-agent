# Gotchas

Every one of these produced real bugs in this repo. All are fixed in the
vendored header — read them before "optimizing" anything back.

## Ambiguous-width glyphs

U+2600–26FF (Misc Symbols) and U+2700–27BF (Dingbats: ✻ ❯ ✂ …) are
East-Asian-AMBIGUOUS. Upstream measured them 2 cells while Western
terminals render 1 — the cell grid desynced from the physical screen and
every diff-update after such a glyph corrupted neighboring text
("❯w", "Kp4 provider(s)" interleave). Patch: both ranges measure 1.
Genuine wide emoji (1F300+) stay 2. If a glyph looks off, check
`char_display_width` FIRST.

## Raw control characters in the cell grid

Tabs measured width 0 and the raw `\t` byte hit the terminal — which jumps
to ITS tab stops, shifting everything after. Patch:
`prepare_text_for_render` expands TABs to 4 spaces. Never let control
chars into Cell::content.

## Span boundaries: bytes vs chars

`Paragraph::render`/`TextList` originally accumulated span boundaries as
BYTE lengths but compared against CHAR indices — any multibyte glyph
before a color boundary shifted it, bleeding the label color into body
text (the original "purple bleeding into 'numerous'" bug). Patch:
boundaries count chars via `prepare_text_for_render(span.text).size()`.

## Timer-painted content (the rejected architecture)

The first redesign used an 80ms flush timer that mutated widgets and
forced repaints — stale-height wraps, artifacts, and "text running to the
right edge" all traced to timer paints racing layout (callbacks run BEFORE
relayout, so fitted heights used stale widths; a timer masked it by
re-pinning forever). Replaced by event-driven posts. If you're adding a
timer for CONTENT, you're regressing.

## Scroll pinning

`ScrollableVertical` never clamps `scroll_offset`. Pinning inside posted
callbacks sees stale `content_height` — that's what `TailScroll` (pin at
layout time) exists for. followTail must be re-derived from the scroll
offset on every paint (wheel scrolling sets the offset directly).

## Focus

A focusable Label added BEFORE the Input becomes focusables[0] and steals
initial focus every render (idle repaint churn). Gutter/rail/pad Labels
must set `focusable = false`. The Input's placeholder keeps a LEADING
SPACE: cpptui paints the solid cursor block at x+0 when the value is empty.

## Paragraph heights

A Paragraph has no auto-height; every transcript row's `fixed_height` must
be pinned by `fitParagraph` with the paragraph's real settings, and
re-pinned on width change (`refitOnResize` walks children; gutter rows
refit body against `width - gutter` and mirror the row height).

## The THREE focus registries (2026-09-22 tap-to-type incident)

cpptui has App-level focus (`App::focused_widget_`, shared_ptr, key
dispatch), Widget-level focus (the STATIC `Widget::focused_widget_` raw
pointer that `set_focus(true)` swaps), and the per-widget `focused_` flag.
A tap can steal typing through any of them:

1. App's Global Click-to-Focus (moves/clears focus on every tap) — gated
   by `App::focus_on_click = false` in this app.
2. `Paragraph::on_event` mouse-press `set_focus(true)` whenever
   `selectable` — transcript rows here set `selectable = false`.
3. `ScrollableVertical::on_event` empty-space/scrollbar self-focus,
   previously unconditional — now gated on `focusable` (patch #7).

Any future "taps break typing" regression: check all three. The Input is
the ONLY keyboard consumer; it keeps focus because nothing can take it.
