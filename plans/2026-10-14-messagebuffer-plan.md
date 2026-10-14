# MessageBuffer Transcript Redesign — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans. Steps use checkbox (`- [ ]`) tracking.

**Goal:** Replace the transcript's widget-tree walk + compensating patches with the qt-irc-test MessageBuffer model: format once into immutable per-part buffers; per delta only the active tail renders; collapse/expand/scroll become trivial properties of the design.

**Architecture:** A new app-side `TranscriptBuffer` (src/tui/) owns parts: each part = its rendered SPANS (StyledText — the immutable source of truth) + a pre-wrapped rows cache + a dirty flag. Appends format only the new bytes into new spans. `render()` walks visible parts' formatted rows and blits. DESIGN DIVERGENCE from qt-irc's MessageBuffer (operator ruling 2026-10-14): NO raw-buffer retention for settled parts — qt-irc needed raw for multi-server/channel re-formatting (HTML/IRC/markdown renderers); here the model's output NEVER changes, so the spans ARE the source. Width change (resize) = re-wrap the SPANS, never re-parse markdown from raw. The live tail: appends extend the open part's spans. The live trio/park/sticky-hold/offscreen machinery is DELETED — the symptoms die with the design. Flag-gated (`NEXUS_MBUF=1`) until Phase-3 A/B, then default-on.

**Tech Stack:** C++17, the vendored nexustui (Buffer/Cell only — no upstream edits), jsoncpp. Reference implementation: `~/claude/qt-irc-test/src/ui/messagebuffer.h` — READ IT FIRST, in full.

**Spec:** plans/future-design-queue.md item 1 (the operator's model, verbatim) + this plan.

## Global Constraints

- Clean gate before EVERY commit (`rm -rf build && cmake -B build -G Ninja && cmake --build build --target tests && ctest --test-dir build`), chained with `&&`.
- No vendored-header edits; upstream Buffer/Cell only.
- No synthetic size cut-offs (operator ruling: cuts are not item boundaries).
- Read captures FULLY (operator standing rule); tmux panes hold no scrollback — size to fit.
- Live-test per rendering change (thinklong / ordermix / longreply harness).
- Every queued design item is preserved (plans/future-design-queue.md).

## Review Focus

1. Degenerate single-block stream (no \n\n): per-delta cost must stay O(new bytes) — the O(n²) that pegged 100% CPU.
2. Mid-stream collapse/expand: toggling must show/hide a formatted buffer — reliable, no frozen display, no fragmentation.
3. Steer-row stability: rows painted once hold their content-y while the active segment grows above/below.
4. Resize: full reformat from raw (the explicit-dirty path) — widths re-wrap correctly.
5. Scroll contract: pinTail/tailOffset semantics identical; the drag sticky-hold preserved (the offscreen machinery it patched is being deleted — the hold behavior must survive).

---

### Task 0: Read the reference + map the seams — DONE (read 2026-10-14; sites inventoried for Task 3): appendLine (info/error/cmd rows), appendPara, addGutterRow (●/↳/you rows), addAgentRow, gapBeforeBlockRow (blank separators), the live trio (header/closed/tail), the live reply row, collapseThinking's parked merge, toggleResult's in-place repaint, BusyChanged's per-turn reset.

### Task 1: The part model (TDD) — DONE (57b6fce): src/tui/mb_part.h + tests/test_mb_part.cpp, 5 pins ALL PASS (clean-zero-work, bounded append, width re-wrap, visibility gating, empty part). Aggregate wiring fixed in 3990072.

### Task 2: The TranscriptBuffer (TDD) — DONE (366219a): src/tui/transcript_buffer.h + tests/test_transcript_buffer.cpp, ALL PASS (chronological order, hide/show, THE DEGENERATE PIN: 100-batch 10k append linear <100k vs quadratic 10M+, windowRows viewport-walk). Aggregate wiring fixed in 3990072.

- [ ] Read ~/claude/qt-irc-test/src/ui/messagebuffer.h IN FULL. List its structures (per-line raw + formatted + dirty flags; the append path; the render path; the selection offsets) into the plan's workspace notes.
- [ ] Inventory the current transcript's part-creation sites in src/main.cpp: appendLine/appendPara/addGutterRow/addAgentRow — every site becomes a TranscriptBuffer part append. Inventory the in-place mutation set (live reply body, thinking header/closed/tail, parked toggles).
- [ ] Commit: notes only, no code.

### Task 1: The part model (TDD)

**Files:** Create `src/tui/mb_part.h` (header-only), `tests/test_mb_part.cpp`, wire into tests/CMakeLists.txt.

**Interfaces:** Produces `nexus::MbPart` — `struct MbPart { nexustui::StyledText spans; std::vector<std::string> wrapped; int width = -1; bool dirty; int contentHeight(); void wrapAt(int width); }` — the SPANS are the immutable source (no raw retention; the model's output never changes); wrapAt re-wraps spans on width change (never re-parses markdown); appends extend the open part's spans; theme switches re-tint via a global full-reformat event (rare, explicit dirty). Exact shape adapted from the qt-irc reference's per-line model, generalized to parts.

- [ ] Failing test: format a part at width 63 → wrapped rows; append raw → only the appended region re-wraps (a wrap-counter proves it); dirty semantics (format clears, append sets); full reformat from raw on width change.
- [ ] Implement MbPart (pair-token wrap reuse: call the same word-wrap the Input engine uses — do not duplicate).
- [ ] Gate. Commit.

### Task 2: The TranscriptBuffer (TDD)

**Files:** Create `src/tui/transcript_buffer.{h,cpp}`; test `tests/test_transcript_buffer.cpp`.

**Interfaces:** `nexus::TranscriptBuffer` — `appendPart(kind, raw)` → part id; `appendRaw(id, bytes)`; `formatNew(id, width)` (O(new bytes)); `markDirty(id)`; `visibleRows(width)` → the pre-wrapped view for the renderer; part show/hide (collapse); content_height = Σ visible parts.

- [ ] Failing tests: append-grows; hide-shrinks content_height; interleaved parts order strictly chronological; degenerate append (10k chars one part, no \n\n) stays O(new bytes) per call (a work counter pins it — the 100%-CPU class).
- [ ] Implement. Gate. Commit.

### Task 3: The renderer swap (flag-gated)

**Files:** Modify `src/main.cpp` (the transcript composition + paint path), behind `NEXUS_MBUF=1` (a getenv gate like NEXUS_OFFSCREEN).

- [ ] Route the part-creation sites (Task 0's inventory) into TranscriptBuffer appends. render() reads visibleRows + blits (the offscreen blit logic is REUSED — it was correct; the part model replaces the row widgets).
- [ ] DELETE under the flag: the trio paras, replyParkArmed, collapseThinking's merge, the offscreen dirty pump (MbPart owns dirtying). The legacy path stays for flag-off.
- [ ] Live verify: thinklong + ordermix + longreply at flag ON — collapse/expand mid-stream (Ctrl+T), steer rows stable, scroll contract identical.
- [ ] Gate. Commit.

### Task 4: The A/B + default-on decision

- [ ] Phase-0-style CPU harness (the existing /proc sampler + cpu_phase3_ab.py): BEFORE (flag off) vs AFTER (flag on) across thinklong sustained windows — the degenerate single-block run IS the pass signal.
- [ ] Phone pass: the operator verifies mid-stream collapse, drag with soft KB hidden, steer stability, CPU on a real GLM long stream.
- [ ] Default-on by operator call; the flag removal + legacy-path deletion is a follow-up commit.

## Execution handoff

Operator review requested. Recommend NATIVE execution (one coherent context; the tasks share the part-model interfaces tightly; a shipped mistake is caught by the harness matrix + phone pass).
