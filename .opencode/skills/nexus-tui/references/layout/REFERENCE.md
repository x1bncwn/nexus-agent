# Layout

## Flex distribution

`distribute_flex` (inside every container layout): children with
`fixed_width > 0` / `fixed_height > 0` are honored first, the rest share the
remainder. `fixed_*` are REQUESTS; realized sizes land in `width`/`height`.

## The transcript inset

The transcript sits inside `Horizontal[left_pad(1), transcript(flex),
right_pad(1)]` — one structural inset gives EVERY row uniform left/right
padding. Per-row padding hacks are forbidden; add row types, not insets.

## Gutter rows

`[gutter Label fixed_width=N][body Paragraph flex]` — the gutter width is
computed from the glyph's DISPLAY width (prepare_text_for_render), never
its byte size. Bodies fit against `transcript->width - gutterWidth`.

## The bottom panel

root layout: `main_row (sidebar+main_area, flex)` → `prompt_box (1 row)` →
`status_row (1 row)`. Both bottom rows carry a 1-cell colored rail at the
far left (violet when the input is focused, hairline grey otherwise).

## Sidebar

`files_box` (fixed_width 28) hides below 80 cols via
`set_responsive(false, true, true)`.

## Scrollbar

`ScrollableVertical` reserves its last column when scrolling — children
get `effective_width = width - 1`. Rows that need edge margins should rely
on the container-level inset (above), not on knowing about the scrollbar.
