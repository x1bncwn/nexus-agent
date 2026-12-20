# The live reasoning body that lost its paragraph breaks

**Status:** root-caused 2026-12-13 against the operator's live audit run.
The live body renders as one blob; the settled body keeps the blank lines.
FIXED 2026-12-15 in the 2026-12-13 workstream plan (the seam
`nexus::thinkBlockSeparator()` in `src/tui/think_block.h` + the painter
wiring in `src/main.cpp` ✓).

## The symptom

While a reasoning block streams, the body reads as one continuous wall of
text. When the block settles ("∴ ± Thought: …"), the same text renders
with the blank lines between its paragraphs. The operator sees the two
shapes of the SAME text disagree.

## The root cause (measured, not inferred)

The live body is rendered in two PARAGRAPHS — the closed blocks
(`live.thinkingPara`) and the active tail (`live.thinkTailPara`) — while
the settled body is ONE paragraph
(`nexus::buildThinkBlockText` → `renderMarkdown(body)`).

`nexus::renderMarkdown` (`src/tui/mini_highlight.h`) reads the markdown
line by line and joins the lines with `\n`. A blank line therefore
survives as an EMPTY line — but only BETWEEN lines:

- `renderMarkdown("A\n\n")` → the text `"A\n"` (the trailing blank line is
  the last line, and the join leaves one `\n`).
- `renderMarkdown("A\n\nB\n\n")` → `"A\n\nB\n"` (the internal blank line
  survives ✓).

The live path renders each closed block **separately** and concatenates the
results, so the separator that belonged BETWEEN two blocks is the
TRAILING `\n` of the earlier block — and a trailing `\n` is dropped by the
paragraph layout. The vendored `Paragraph` proves it (measured with
`line_count`):

| text      | rows |
|-----------|------|
| `A`       | 1    |
| `A\n`     | 1    | ← the trailing newline is dropped
| `A\n\n`   | 2    |
| `A\n\nB`  | 3    |

So `closed("A\n\n")` + `closed("B\n\n")` renders as `"A\nB\n"` → 2 rows:
the blank line between the blocks is GONE. The same loss happens at the
closed→tail boundary (the tail starts right after the closed paragraph's
last row).

The settled body renders the whole text in ONE `renderMarkdown` call, so
its internal `\n\n` separators survive → "spaced apart".

**The live shape is the defective one** — opencode renders the reasoning
body as markdown in both states
(`packages/session-ui/src/message/message-content.tsx` → `PacedMarkdown`),
so the blank lines are the reference shape.

## The fix (shape, not code)

The separator belongs BETWEEN the rendered pieces, not at the end of each:

1. When a newly closed block is appended to the amortization cache, the
   cache gets a `\n` separator span FIRST (the cache is non-empty) — the
   blank line is then part of the text, not a dropped trailing newline.
2. The active tail's rendered text starts with a `\n` when the closed body
   is non-empty — the tail's first row is the blank line that separates it
   from the closed blocks.

Both are O(1) per close/delta and keep the amortization contract
(closed blocks render exactly once).

## The transferable lesson

Splitting a markdown body across paragraphs is not the same as rendering
it in one paragraph: a blank line at the END of a chunk is a line
terminator, not a separator. Any split renderer must move the separator
to the JOIN.

## The outcome (2026-12-15)

- The seam: `src/tui/think_block.h::thinkBlockSeparator()` — the `\n`
  separator span, pure and header-only ✓.
- The wiring: `src/main.cpp`'s painter — the separator rides BEFORE each
  newly closed block in `reasonSpansCache` ✓ and before the active tail
  when the closed body is non-empty ✓. The amortization contract is
  unchanged ✓ (the closed blocks still render exactly once ✓; the
  separator is one span per close ✓).
- The pins: `tests/test_think_disclosure.cpp` (the separator's shape ✓)
  and `tests/test_compaction_summary.cpp` (the engine seam ✓) — RED
  (the missing symbol) → GREEN ✓.
- The live proof (the fake SSE server under tmux, an isolated `db_path`):
  the live body shows 7/7 paragraphs preceded by a blank line ✓ and the
  settled body 6/7 ✓ — the two shapes now AGREE ✓ (before: the live body
  was one blob ✓).
