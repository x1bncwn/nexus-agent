---
name: nexus-tui
description: nexus-tui skill — the vendored nexustui single-header TUI library this repo maintains (forked from cpp-tui). Widget tree, layout, key dispatch, update/threading model, width semantics, and the local patch list. Use for ANY change to third_party/nexus-tui/ or any code that composes its widgets.
---

# nexus-tui Library Skill

nexustui is THIS REPO'S vendored, maintained fork of cpp-tui
(github.com/jonoton/cpp-tui @ 9543ee3c):

- Single header: `third_party/nexus-tui/nexus_tui.hpp` (~18k lines)
- Namespace: `nexustui`
- CMake: INTERFACE target `nexustui::nexustui` (no FetchContent — local
  patches would be wiped on a clean build)
- Upstream docs: `third_party/nexus-tui/docs/` (core-concepts.md,
  api-reference.md, getting-started.md, troubleshooting.md)

## Critical Rules

1. **Widget mutation only on the loop thread.** Background threads use
   `App::post(callback)` — it marshals onto the loop thread AND triggers a
   redraw after the queue drains.
2. **No explicit `App::update()`** — registered-key dispatch, posted
   callbacks, and timer callbacks all set `needs_render` themselves inside
   `App::run`. An update() call from the loop thread is a no-op at best.
3. **Timers are for animation cadence only.** Content painting flows
   through posts; a content-polling timer is a bug (stale layout races).
4. **Never emit control characters into the cell grid**; measure ambiguous-
   width glyphs as 1 cell (both are local patches — see gotchas).
5. **Every patch lands in `third_party/nexus-tui/README`** with a reason.
   That file is the delta contract between us and upstream.

## Reference Map

| File | Purpose | When to Read |
|------|---------|--------------|
| `references/core/REFERENCE.md` | Update model, key dispatch order, threading, timers | **Always first** |
| `references/layout/REFERENCE.md` | Flex distribution, fixed sizing, responsive, scrollbar | Positioning |
| `references/gotchas/REFERENCE.md` | The local patch list + width/focus/height pitfalls | Before "fixing" rendering |
| `third_party/nexus-tui/docs/` | Full upstream API reference | Widget-level questions |

Application composition patterns (transcript rows, status bar, themes) live
in the application (`src/main.cpp`, `src/tui/`) — read the code there;
they change with the UI, the library contract does not.
