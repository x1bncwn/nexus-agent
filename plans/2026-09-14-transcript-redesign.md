# Transcript render redesign (Claudex port)

Date: 2026-09-14. Status: implemented (build+tests green as of this pass).
Supersedes the tail-preview mechanisms in
`2026-09-13-async-loop-and-flush-fix-plan.md`.

Also folded in (same session): context-window elimination (the window IS the
model's context length from model_catalog.h; `context_window` knob removed,
engine constants kHistoryFetchRows/kKeepRecentVerbatim), inference.stream
gate, compaction UI feedback via LlamaClient::setInfoSink, and kimi-code
Ctrl+S steering (LlamaClient::steer → step-boundary user-message injection).

Remaining from the spec (explicitly deferred): blurred/blinking tool dots,
collapsed read/search groups, spinner verb-shimmer, markdown rendering of
assistant bodies, "ctrl+o" transcript-mode expansion of tool results.

## Why

User: "not properly interleaving or scrolling, output is all over the place
with no apparent structure, and there is no distinguishing collapsed
reasoning from tool output — we need to see how claudex does it."
Explicit approval for major changes, including editing the vendored cpptui
header (we vendor it — see below).

## Claudex render spec (from /home/x1bncwn/claude/Claudex)

Key files: `src/components/Messages.tsx` (pipeline), `Message.tsx`
(type dispatcher), `messages/AssistantThinkingMessage.tsx`,
`messages/AssistantToolUseMessage.tsx`,
`messages/UserToolResultMessage/*`, `MessageResponse.tsx`,
`ToolUseLoader.tsx`, `src/utils/theme.ts`.

- Pipeline: normalize → reorder (each tool_result placed directly under its
  tool_use) → grouping/collapse passes → row dispatch by block type.
- Thinking: hidden by default; last block of the turn shows as
  `∴ Thinking… (ctrl+o to expand)` dim+italic; expanded body dim italic,
  indent 2. Live thinking + elapsed/time/tokens live in the SPINNER row,
  not the transcript.
- Tool call row: 2-col gutter with `●` bullet — blinking dim while running,
  green on success, red on error — then bold tool name + `(args preview)`
  truncated (≤160 chars / 2 lines).
- Tool result row: dim gutter `"  ↳  "` + content; max 3 wrapped lines then
  dim `… +N lines (ctrl+o to expand)`. Errors colored `error`.
- User message: full-row background rgb(55,55,55), no glyph.
- Assistant text: `●` white/colored dot + markdown body.
- Colors (dark): text rgb(255,255,255), success rgb(78,186,101),
  error rgb(255,107,128), warning rgb(255,193,7), inactive rgb(153,153,153),
  userMessageBackground rgb(55,55,55). dim = ANSI faint attribute,
  not a gray color.

## Our port design

1. **Vendor cpptui.** Move `build/_deps/cpptui-src/cpptui.hpp` (pinned
   commit 9543ee3c) into `third_party/cpptui/` (with LICENSE), replace
   FetchContent with an INTERFACE target. We now own small fixes.

2. **cpptui fix: Paragraph span-map byte-vs-char bug.**
   `Paragraph::render` builds span boundaries by summing
   `span.text.length()` (BYTES) but compares against CHAR indices —
   multibyte glyphs before a span boundary shift every following boundary
   (~"741tus" class of artifact). Fix: accumulate
   `prepare_text_for_render(span.text).size()` (char count), matching
   `StyledText::ensure_cache()`.

3. **Structured tool events replace flat strings.**
   `ToolEventSink` becomes `std::function<void(const ToolEvent&)>` with
   `ToolEvent{start, name, argPreview, resultPreview, resultBytes, isError}`;
   `AgentEvent` gains `ToolCallStart`/`ToolCallEnd` types. UI renders rows.
   None of "[tool]"/"[done]" strings remain.

4. **Row composition: gutter Label + body Paragraph** (claudex Box split).
   A multibyte glyph lives in its own widget — never inside a styled span
   before a color boundary (belt & suspenders vs. the bug in (2)).
   - assistant text: `● ` (white) + normal body
   - tool call: `● ` (dim→green/red) + bold name + dim `(args)`
   - tool result: `  ↳  ` dim + up to 3 lines, then `… +N more`
   - thinking: single Paragraph, ALL spans uniformly dim (header has the
     glyph AND body in one paragraph; uniform color makes any residual
     boundary shift invisible). Body italic. Header-only when collapsed.
   - user: grey bg band, no label (drop "you: ").
   - error: `! ` red.

5. **Ordering**: typed rows still queue behind the live thinking block
   (pendingToolRows drain after thinking paints — replaces
   pendingToolLines). Tool call row created on Start, result row on End.

6. **Out of scope** (later): collapsed read/search grouping, per-tool
   formatters, blinking dots, markdown rendering, spinner verb shimmer.
