# Layout

## Flex distribution

`distribute_flex` (inside every container layout): children with
`fixed_width > 0` / `fixed_height > 0` are honored first, the rest share the
remainder. `fixed_*` are REQUESTS; realized sizes land in `width`/`height`.

## Structural insets

One structural inset (a flex container with fixed side pads) gives EVERY
row uniform left/right padding. Per-row padding hacks are forbidden; add
row types, not insets.

## Gutter rows

`[gutter Label fixed_width=N][body Paragraph flex]` — the gutter width is
computed from the glyph's DISPLAY width (prepare_text_for_render), never
its byte size. Bodies fit against the container's width minus the gutter.

## Scrollbar

`ScrollableVertical` reserves its last column when scrolling — children
get `effective_width = width - 1`. Rows that need edge margins should rely
on the container-level inset (above), not on knowing about the scrollbar.
