# The compaction banner (opencode's TUI shape, not the session-ui divider)

**Status:** implemented 2026-12-15 in the 2026-12-13 workstream plan
(`src/tui/compaction_banner.h` ✓ + the painter wiring in `src/main.cpp` ✓
+ opencode's structured summary template in `buildCompactionPrompt` ✓).

## What the operator asked for

The live audit reported the compaction summary as "formatted bolded text",
not as opencode's compaction row. The reference is opencode's **TUI**
shape — `~/claude/opencode/packages/tui/src/routes/session/index.tsx` →
`CompactionMessage`:

- a hairline rule on each side of the label
  `Compaction · 183.3K in · 3.2K out` ✓ (the row is faint ✓),
- a blank line ✓,
- the summary as **COLORED MARKDOWN**, indented three columns ✓
  (`paddingTop={1}` `paddingLeft={3}` ✓).

The session-ui's `QuietCompaction` (a click-to-expand divider labelled
"Compacted") is a DIFFERENT surface ✓ — it is not the reference ✓.

## The half that was missing: the CONTENT must be markdown

nexus's summarizer prompt demanded "plain prose … no markdown headers"
✓, so the summary carried NOTHING to color ✓ — the operator's report
("it just looks like formatted bolded text") was the prompt's fault, not
the renderer's ✓.

The fix moves the prompt to opencode's template
(`~/claude/opencode/packages/core/src/session/compaction.ts` ✓):
`## Objective`, `## Requirements`, `## Decisions`, `## Work State`,
`## Next Move`, `## Relevant Files`, `## Important Context` ✓.

## The trap: the vendored `Paragraph` counts BYTES, not cells

The first banner was built as ONE paragraph string
(`─── Compaction · 1.2K in · 43 out ───`) and the vendored
`Paragraph::wrap_text_static` wraps on BYTE length ✓ — the em-dashes and
the `·` are multi-byte ✓, so the rule wrapped onto THREE rows ✓ (the live
capture proved it ✓).

The banner is therefore THREE `Label` children in a `Horizontal` row ✓ —
cell-accurate, never wrapped ✓. A banner is chrome, not prose: a `Label`
per segment is the shape that cannot wrap ✓.

## The counts are ESTIMATES

opencode reports the summarizer request's REAL provider usage ✓. nexus's
raw compaction call (`doRawGenerate`) does not surface its usage block ✓,
and threading it would touch the memory distiller's shared path ✓. So the
banner's "in" = the shadowed span's tokens (chars/4 ✓) and "out" = the
summary's tokens (chars/4 ✓) — the SEMANTICS ("N summarized into M") are
the same ✓, the precision is not ✓.

## The pins

- `tests/test_compaction_banner.cpp` — the banner's shape: the rule, the
  label, the token formatter ✓.
- `tests/test_context_compaction.cpp` — the prompt asks for the structured
  markdown summary ✓ (RED: 8 assertions — the prompt still banned the
  headers ✓ → GREEN ✓).
- `tests/test_compaction_summary.cpp` — the engine seam: the counts ride
  the compaction sink and the `AgentEvent` ✓ (RED: the count pins failed
  against a `cs(summary, 0, 0)` probe ✓ → GREEN ✓).

The live proof (the fake SSE server under tmux, an isolated `db_path`):
the banner renders as ONE row ✓ —
`────────────────────── Compaction · 1.2K in · 43 out ───────────────────────`
✓ — with the label in `153;153;153` (faint ✓) and the
`## Compaction harness summary` heading in `157;124;216` ✓ (the colored
markdown ✓).

## The transferable lesson

A banner that must never wrap is not a paragraph ✓. Build it from
cell-counted labels in a horizontal row ✓ — and check the vendored
wrapper's unit (bytes vs cells ✓) before trusting a string to lay out
✓.
