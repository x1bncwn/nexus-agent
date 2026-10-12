# Re-vendor cpp-tui (upstream-gospel) — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Replace the drifted nexus-tui fork with a FRESH vendoring of current upstream cpp-tui, re-applying only the patches proven necessary, so we stop working against upstream's stream.

**Architecture:** One mechanical swap (upstream `cpptui.hpp` → `third_party/nexus-tui/nexus_tui.hpp`, wrapped in `namespace nexustui`), then a classification-driven re-apply of the surviving patch set (wrap cache, focus_on_click, scrollbar_visible_, width_safety, and any upstream gaps the hunk-by-hunk audit surfaces), then main.cpp API-drift fixes, then the full regression gauntlet (unit gate + probe binaries + tmux live suite + phone verification).

**Tech Stack:** C++17 header-only TUI (vendored), CMake/Ninja, clang++, jsoncpp; probes compiled standalone against the header.

**Spec:** Operator directives 2026-10-11: "upstream fixes that overlap with ours are the gospel", "figure out what is absolutely necessary from our patches and apply over fresh vendored copy", "we are working against the stream, not with". Audit inputs: `third_party/nexus-tui/README` (10-patch history), `git log --follow` on the header, the symbol audit below, and the session's probe evidence (fork.diff = `/tmp/opencode/fork.diff`, upstream = `/tmp/opencode/upstream.hpp`).

## Global Constraints

- Clean gate before EVERY commit: `rm -rf build && cmake -B build -G Ninja && cmake --build build --target tests && ctest --test-dir build` chained with `&&`; `cmake --build build` must then print `ninja: no work to do.`
- Live-test in tmux for ANY rendering-path change (fake_sse_server.py; `REASON_TEXT` env; restart the server per long-stream test — `_thinklong_sent` is once-per-process).
- Never touch production `nexus-agent.db`; harness uses `scripts/loadtest/config.loadtest.json` only.
- Phone is the primary deployment target; tmux evidence is valid only for app-side correctness, never for phone font behavior.
- Upstream semantics win wherever they overlap our patches; our patches survive ONLY with a measured reason logged in the README patch list.
- Vendored patch list (README) must be rebuilt from scratch listing ONLY surviving patches + reasons.

## Pre-seeded audit facts (from symbol comparison of upstream main vs fork)

- Upstream HAS: styled painting via `set_styled` + char-position span mapping; `wrap_text_static` (plain, word-wrap); heavy mouse support (268 refs — likely full DECSET); UTF-8 selection via `count_codepoints`/`utf8_substr`; the wide-char-drop render fix (chars after width-2 glyphs no longer lost).
- Upstream LACKS: wrap cache (`content_version_` absent → per-paint re-wrap = the 25%-CPU burn), `scrollbar_visible_`, `focus_on_click`, `set_width_safety`, `colored_italic`.
- Fork-only and DEAD: ambiguous-width table (reverted, 680e0c3).
- Namespace: fork wraps everything in `namespace nexustui`; app code uses it. Upstream is namespace-free (verify during swap).

## Review Focus

1. **Multibyte span color alignment** (the original #1 bug): colored text through a span boundary mid-UTF8 — upstream's char-mapping must color every cell correctly; pin with a probe using em-dash/CJK spans.
2. **Per-paint re-wrap CPU** (the original #4 burn): a 250ms-tick repaint of a large live paragraph must cost O(1) wraps after the cache is ported; pin with the thinklong harness + a CPU sample while streaming (the operator's 2.5%-flat post-fix number is the reference).
3. **Wide-char adjacency**: upstream's fix means the cell after a width-2 glyph must render (probe: "日x" line — 'x' must appear).
4. **Phone touch**: mouse DECSET family + SGR 1006 must be enabled by upstream natively or re-patched — tap-to-expand and drag-scroll live-verify.
5. **The truncation regression suite**: the exact-text probes (probe/probe2/probe3/probe4 in `/tmp/opencode/wraptest/`) — port them into `tests/` as a pinned suite so the re-vendor cannot silently regress the wrap contract (word-boundary wraps, no over-limit lines, no lost chars).

---

### Task 1: Hunk-by-hunk fork.diff classification → definitive KEEP list

**Files:**
- Create: `third_party/nexus-tui/AUDIT.md` (the classification table; folded into README at Task 9)
- Read: `/tmp/opencode/fork.diff` (upstream↔fork), `third_party/nexus-tui/README`, `git log --follow -- third_party/nexus-tui/nexus_tui.hpp`

**Interfaces:**
- Produces: the KEEP list every later task consumes: for each fork hunk — `{patch-id, upstream-status: superseded|absent|conflicts, verdict: adopt-upstream|re-apply|drop, reason}`.

- [ ] **Step 1: Classify every hunk** of fork.diff against upstream main (the pre-seeded table above is the starting point; resolve the unknowns: upstream mouse-enable modes, upstream `char_display_width` Misc Symbols handling, upstream TAB handling in `prepare_text_for_render`, upstream span-mapping char-vs-byte indexing, `colored_italic` usage in `src/tui/mini_highlight.h`).
- [ ] **Step 2: Verify classification mechanically** — for each `re-apply` verdict, grep upstream for the symbol to confirm absence; for each `superseded`, cite the upstream line that replaces it.
- [ ] **Step 3: Commit the audit** (AUDIT.md standalone, tree otherwise untouched).

### Task 2: Fresh vendor swap (upstream as-is, zero patches)

**Files:**
- Modify: `third_party/nexus-tui/nexus_tui.hpp` (full replace with upstream content, wrapped in `namespace nexustui`)
- Modify: `src/main.cpp` (comment out the few direct seam calls: `Terminal::set_width_safety`, `transcript->scrollbar_visible_`, `app.focus_on_click`, any `colored_italic` uses) — temporary, restored in later tasks
- Test: build compiles; app boots to a usable transcript

**Interfaces:**
- Consumes: Task 1 KEEP list (to know what is temporarily missing).
- Produces: a compiling, running app on PRISTINE upstream — the baseline every patch re-apply is measured against.

- [ ] **Step 1: Swap the header** — paste upstream `cpptui.hpp` inside `namespace nexustui { ... }` in nexus_tui.hpp; record the upstream commit SHA in the file header comment + README.
- [ ] **Step 2: Fix main.cpp drift** — temporarily neutralize seam calls (listed above) with `// re-vendor: restored in Task N` markers.
- [ ] **Step 3: Build + run the app under tmux at 66/67 cols** — Expect: compiles; transcript renders plain; capture `ready` banner + a fake-server think turn (body may re-wrap per paint — that is Task 3's problem, not a failure here).
- [ ] **Step 4: Run probe binaries** (they compile against the header — recompile; expect failures only where the fork API is gone: `build_stream_`-based probes get rewritten to upstream's public API in Task 3's test port).
- [ ] **Step 5: Commit** "vendor: fresh re-vendor from upstream <sha>; seam calls temporarily disabled pending patch re-apply".

### Task 3: Port the wrap cache (patch #4, CPU-critical) + regression probes

**Files:**
- Modify: `third_party/nexus-tui/nexus_tui.hpp` (Paragraph: cache `wrap_text_static` output + span mapping keyed on content/width/indents)
- Create: `tests/test_wrap_regression.cpp` (port of the probe suite: word-boundary wraps, over-limit pin, wide-char adjacency, multibyte span alignment) wired into `tests/CMakeLists.txt`

**Interfaces:**
- Consumes: upstream's `Paragraph::render` (plain wrap + span mapping) — the cache wraps THOSE outputs, not the fork's stream core.
- Produces: `cache_lines_` semantics: a 250ms repaint costs zero wrap work; probe suite pins the wrap contract.

- [ ] **Step 1: Write `tests/test_wrap_regression.cpp`** pinning: (a) `wrap_text_static(text, 63, 2, 2)` on the operator's exact sentences produces no line over the indent-adjusted limit; (b) "useful" wraps whole; (c) the cell after a width-2 glyph renders; (d) em-dash spans color correctly across the boundary. Run: FAIL (test not wired / behaviors unpinned).
- [ ] **Step 2: Port the cache** onto upstream's render (key: `content_version_` from set_text/set_styled + width + first_line_indent + hanging_indent + word_wrap).
- [ ] **Step 3: Run the new test + full tests target** — PASS.
- [ ] **Step 4: CPU spot-check** — thinklong stream (fresh server), sample CPU while the ∴ header ticks: expect the pre-#4 burn to be ABSENT (flat, not climbing).
- [ ] **Step 5: Commit** "vendor: wrap cache over upstream render (CPU O(n²)→O(new)); wrap regression suite".

### Task 4: Re-apply the small seams (#5 focus_on_click, #9 scrollbar_visible_, #10 width_safety, TAB/Misc-Symbols if absent)

**Files:**
- Modify: `third_party/nexus-tui/nexus_tui.hpp`, `src/main.cpp` (restore the calls disabled in Task 2)

**Interfaces:**
- Consumes: Task 1 verdicts per symbol.
- Produces: `App::focus_on_click` (default true; app sets false), `ScrollableVertical::scrollbar_visible_` (reserve only when painted), `Terminal::set_width_safety`/`width_safety_` + `Terminal::getSize()` honoring it; TAB-as-spaces in `prepare_text_for_render`; `char_display_width` narrow override for ✻/❯/⚠ if upstream lacks it.

- [ ] **Step 1: Re-apply each surviving seam exactly as in the pre-re-vendor commit (680e0c3's header state is the reference).** One sub-step per symbol, guarded by Task 1's verdicts.
- [ ] **Step 2: Build + restore main.cpp calls; run the full tests target** — PASS.
- [ ] **Step 3: Live-verify the seams** — tmux: status bar full-width paint (ruler `]` visible at transcript edge), scrollbar absent, `/ruler` + Ctrl+R echo correct; tap-to-expand a tool row (ClickableParagraph is app-side but depends on upstream mouse event fields — verify field names match).
- [ ] **Step 4: Commit** "vendor: re-apply seams (focus_on_click, scrollbar_visible_, width_safety[, tab, misc-symbols]) per audit".

### Task 5: Mouse/DECSET verification + colored_italic disposition

**Files:**
- Modify: `third_party/nexus-tui/nexus_tui.hpp` ONLY if upstream's mouse enable is incomplete; `src/tui/mini_highlight.h` if colored_italic is replaced by upstream's bold_italic.

- [ ] **Step 1: Compare upstream's terminal-setup escape sequence set** against the fork's (1000/1002/1003/1006 + focus-in 1004). If upstream enables the same family — DROP our #7 (README note: superseded). If not, re-apply the missing DECSETs.
- [ ] **Step 2: colored_italic** — if `src/` uses it, either port upstream's `bold_italic` (preferred) or re-add the helper; grep-verify no other fork-only StyledText API is used.
- [ ] **Step 3: Live-verify touch** under tmux (mouse-mode simulation) — click + drag-scroll behaviors fire.
- [ ] **Step 4: Commit** "vendor: mouse parity verified against upstream; colored_italic disposition per audit".

### Task 6: Full gauntlet + README/handoff rebuild

**Files:**
- Modify: `third_party/nexus-tui/README` (new patch list: ONLY surviving patches + reasons + upstream base SHA), `.remember/remember.md`

- [ ] **Step 1: Clean gate** (`rm -rf build && ... && ctest`) — 20+ tests green including test_wrap_regression.
- [ ] **Step 2: tmux live suite** — the exact-text truncation probes, parked-block persist + toggle cycle, ruler geometry, status bar full-width, CPU spot-check; capture each.
- [ ] **Step 3: README patch list rewrite** from AUDIT.md; delete AUDIT.md (folded in).
- [ ] **Step 4: Hand the binary to the operator for phone verification** — /ruler both kb states, a live GLM reasoning turn (settled block intact, no mid-word settled truncation), tap-to-expand.
- [ ] **Step 5: On operator confirmation, commit** "vendor: upstream-gospel re-vendor complete — patch list: <survivors>"; update handoff.

## Self-review notes

- Coverage: every README patch (#1–#10 + TAB + Misc Symbols extras) has a Task-1 verdict slot and an owning task (2–5) or a documented drop.
- The riskiest dependency: Task 3's cache must wrap UPSTREAM's render outputs — do not resurrect the fork's stream core; if upstream's span mapping proves byte-based (multibyte colors misalign), the fix goes into the cache layer or as a minimal upstream-shaped patch, decided by Task 1's verdict for #1.
- probe1–4 live in /tmp (wiped): Task 3 Step 1 ports them into tests/ permanently.
