# opentui — reference notes (2026-10-24)

Upstream: ~/claude/opentui (anomalyco/opentui). Zig core + TS bindings;
flexbox layout; React/Solid renderers; keymap, qrcode, three, ssh packages.
OpenCode uses it in production. OUR FORK: third_party/nexus-tui (vendored,
renamed; upstream semantics are the contract — its fixes supersede ours).

## Already ported (the vendored fork, per third_party/nexus-tui/README)
- content_version_-keyed Paragraph wrap-layout cache (250ms-tick repaints
  of large live paragraphs cost zero wrap work).
- Input multiline word-wrap engine (pair-token wrap, exact char-range rows,
  cached model) — main.cpp input path.
- App::focus_on_click default true; chat apps set false (single keyboard
  consumer).
- ScrollableVertical::focusable-gated self-focus + scrollbar_visible_ (no
  column reserve when thumb hidden) — TailScroll.
- TAB expansion in prepare_text_for_render (never emit control chars).
- Misc-Symbols/Dingbats narrow (phone renders 1-cell).
- Focus-in DECSET re-arm (?1004 + ESC[I → key 1090 → rearmModes).
- Mouse DECSET 1000/1002/1003/1006 enable.
- ClickableParagraph stays app-side (src/tui/) — never upstreamed.

## Portable, unported (with paths)
- packages/keymap — key binding + command ROUTING library (terminal AND
  browser). Our key dispatch is app-register_key calls in main.cpp; keymap's
  declarative binding maps + command routing would shrink that and give
  user-rebindable keys (a standing ask). Files: packages/keymap/src.
- packages/ssh — SSH server integration for TUI apps. A headless/remote
  mode for nexus-agent over SSH is a future feature; this is the reference
  shape. Files: packages/ssh/src.
- @opentui/three — WebGPU 3D renderer. Niche; not for us now.
- TestRenderer (AGENTS.md verification section) — a headless renderer for
  AUTOMATED ui tests. Our tests are pure-logic only; a TestRenderer seam
  is the way to pin paint-level behavior (frame parity, callback ordering)
  without a terminal. This is the biggest one for our ctest story.
- terminal-control skill (AGENTS.md) — a skill that RUNS/DRIVES/INSPECTS
  the app interactively. Our nexus-tui skill documents; theirs operates.

## Design rules worth copying (from AGENTS.md + core)
- Never interchange byte lengths / code points / graphemes / display-cell
  widths. (We hit this class: the ❯ ambiguous-width glyph, the multibyte
  span-bleed bug. Vendored fork encodes the rule; keep it.)
- Native ownership explicit: clean up handles/callbacks/buffers/listeners
  on EVERY exit path; bound input-driven work; test lifecycle failures.
- Reuse existing seams; do not duplicate policy/ownership/state across
  layers (TS, Zig, framework). Mirrors our no-second-registry rules.
- Portable FFI discipline (node:ffi/bun:ffi intersection): explicit widths,
  bigint for 64-bit, buffer-over-ptr for transient views, ptr only for
  null-able/callback params; the ptr-after-buffer-access ordering rule.
  Relevant IF we ever add an FFI surface; harmless to know now.
- Verification ladder: narrowest relevant test first, then package suite;
  root build only after native/cross-package output changes. Matches our
  "match evidence to the surface" rule.
- Interactive debugging via TestRenderer + a terminal-control skill;
  ask for a user-run repro only when the terminal is unavailable. Our
  tmux+fake-server harnesses are the same instinct — the skill-wrapped
  terminal tool is the upgrade path.

## FTXUI / final-cut (the other TUI references, operator note)
- FTXUI (C++): component tree, flexible event model, the renderer we most
  resemble architecturally. Its flexbox-equivalent layout + Screen cell
  buffer informed our Buffer/MbPart design choices.
- final-cut (C++): widget-set breadth + the mouse/keyboard event pipeline;
  worth consulting for picker/dialog focus rings and text-viewport edges.
- Rule for the three: upstream/fork semantics win; port designs, not code
  style; every borrowed behavior lands with a pin test.

## Status
9/9 reference docs complete. This closes the reference-notes wave
(operator queue item 2). Next queue items: bottom-panel layout study,
memory-system gap analysis (see qt-irc-test.md), DeepSeek KV-cache
research (see DeepInfer.md + deepseek-recipe.md).
