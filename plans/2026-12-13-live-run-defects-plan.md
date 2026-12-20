# Live-run defects: the compaction span, the reasoning separator, the summary divider, the delta rate

**Goal:** Fix the four defects observed in the operator's live audit run
(session `s-20261213-162631`, PID 19595) and raise the default parallel
subagent limit from 3 to 8.

**Architecture:** Four independent fixes, each with its own RED pin. The
compaction fix is a pure seam in `src/core/context_compaction.h` (the span
selector). The reasoning fix is a pure seam in `src/tui/think_block.h` (the
separator between rendered blocks) plus the live painter in `src/main.cpp`.
The summary fix is a new pure header (`src/tui/compaction_divider.h`) plus
the painter wiring in `src/main.cpp`. The CPU fix is the event-drain
coalescing in `src/main.cpp`'s agent sink (one posted drain per batch
instead of one post per event).

**Tech Stack:** C++17, CMake (build dir `build-cat/`), RapidJSON (the only
JSON library), nexustui (the vendored single-header TUI).

**Spec:** the root-cause notes under `plans/reference-notes/` —
`compaction-span-user-boundary.md`, `reasoning-block-separator.md`,
`live-run-cpu-profile.md`. The opencode references are quoted in them.

## Global Constraints

- **No commits, no staging** (the operator's standing instruction). Every
  "commit" step below is "stage nothing; report the diff".
- **Never modify production DB rows** (`nexus-agent.db`) — read-only
  queries only. The offline probe reads the DB with `mode=ro`.
- **TDD for every fix**: the RED pin must be written and observed failing
  before the implementation, and the GREEN must be observed after.
- **Structural checks only** in tests (parse JSON, ask for members); never
  grep raw wire text for structure.
- **Full clean gate before the final report**:
  `cmake --build build-cat --clean-first --target tests && cmake --build build-cat && ctest --test-dir build-cat --output-on-failure`.
- **Live-test the UI changes** (fake SSE server, isolated `db_path`,
  `tmux`, capture the pane) before the final report.
- Rebuild the tracked `tools/lib/libtool_*.so` ONLY if a plugin source or
  a build flag changes (none of these tasks touches a plugin).
- Doxygen-style (`///`, `/** */`) documentation comments on new interfaces.

## Review Focus

- A child lane whose conversation has **no user row after the seed** (the
  agentic-loop shape) — the span must still be the old content, not the
  seed.
- A surface where the cut lands exactly **on** a `user` row — the tail
  starts there and the span is everything older.
- A surface whose **newest node alone** exceeds the keep budget — the tail
  is that node and the span is the rest.
- A compaction whose summary is **empty** — nothing paints (the current
  contract) and no divider row appears.
- A reasoning stream whose blocks close **while the tail is empty** — the
  separator is not duplicated.
- A burst of deltas that **ends** — the last delta must still paint (the
  coalescing must not drop the tail of the stream).

---

### Task 1: The compaction span's local boundary rule

**Files:**
- Modify: `src/core/context_compaction.h` (`selectCompactionSpan`)
- Test: `tests/test_context_compaction.cpp`

**Interfaces:**
- Consumes: `nexus::SurfaceNode`, `nodeTokens`, `nodeRoles`, `keepTokens`
  (unchanged signature).
- Produces: the same signature; the span's boundary semantics change.

- [ ] **Step 1: Write the failing test**

  Add `test_span_boundary_is_local`: a surface shaped like a child lane —
  `system, user(seed), user(prompt), assistant, tool×8, assistant, tool×8`
  — with the token budget cutting inside the SECOND tool run. The span
  must contain the seed AND the first tool run (i.e. the old content), and
  the tail must hold the second run. Today the span collapses to the seed
  alone (the cut walks back to the nearest `user` row).

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-cat --target test_context_compaction && ./build-cat/tests/test_context_compaction`
  Expected: FAIL — the span holds one node (the seed), not the old content.

- [ ] **Step 3: Implement the local boundary rule**

  In `selectCompactionSpan`: delete the unbounded "nearest preceding
  `user` row" search. Keep the token-budget walk. If the cut lands on a
  `tool` row, move it back over the tool run to the owning `assistant`
  (the existing RULE 2). Then, if the row immediately BEFORE the cut is a
  `user` row AND the span stays non-empty, move the cut back one row (the
  tail then reads as one whole exchange). The span must never be empty.

- [ ] **Step 4: Run the test to verify it passes**

  Run: `./build-cat/tests/test_context_compaction`
  Expected: PASS — including the three existing span pins
  (`test_span_comes_from_the_surface`, `test_span_is_empty_when_everything_fits`,
  `test_span_reports_its_range`, `test_span_never_splits_a_tool_pair`),
  which must be unchanged.

- [ ] **Step 5: Re-verify against the real child log**

  Run the offline probe (`/tmp/opencode/child_gate_probe` rebuilt from
  `src/core/session_projection.cpp`) against
  `nexus-agent.db` `s-20261213-162631-sub-3` (read-only). Expected: the
  span is ~160 nodes and `before` ≈ 210 000 tokens (not 868).

- [ ] **Step 6: Stage nothing; report the diff**

---

### Task 2: The default parallel subagent limit is 8

**Files:**
- Modify: `src/tools/subagent.h` (`SubagentRunner::maxParallel_`)
- Modify: `src/config.cpp` (the `subagent.max_parallel` default)
- Modify: `schemas/config.schema.json`, `config.example.json`
- Test: `tests/test_subagent.cpp`

**Interfaces:**
- Consumes: `nexus::LlamaConfig::subagentMaxParallel` (existing).
- Produces: the same field; its DEFAULT becomes 8 (and the runner's
  fallback default becomes 8).

- [ ] **Step 1: Write the failing test**

  In `tests/test_subagent.cpp`, pin that a runner built without an
  explicit limit admits 8 concurrent children (the current default admits
  3), and that the config's default value is 8.

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-cat --target test_subagent && ./build-cat/tests/test_subagent`
  Expected: FAIL — the default is 3.

- [ ] **Step 3: Implement the default change**

  `maxParallel_ = 8` in `src/tools/subagent.h`; the config default in
  `src/config.cpp` becomes 8; `schemas/config.schema.json` and
  `config.example.json` carry the matching default/documentation.

- [ ] **Step 4: Run the test to verify it passes**

  Run: `./build-cat/tests/test_subagent`
  Expected: PASS.

- [ ] **Step 5: Stage nothing; report the diff**

---

### Task 3: The reasoning body's paragraph separators

**Files:**
- Modify: `src/tui/think_block.h` (a pure separator seam)
- Modify: `src/main.cpp` (the live closed-block + tail painting)
- Test: `tests/test_think_block.cpp` (new; wire it into
  `tests/CMakeLists.txt`)

**Interfaces:**
- Consumes: `nexus::renderMarkdown`, the `StyledText` span helpers.
- Produces: `nexus::thinkBlockSeparator()` → a `StyledText` carrying one
  `\n` span (the blank line between two rendered blocks).

- [ ] **Step 1: Write the failing test**

  Pin the seam: two rendered blocks joined with the separator render as
  `"A\n\nB"` (three rows' worth of text), and WITHOUT the separator they
  render as `"A\nB"` (the blank line lost). Also pin that the separator is
  not emitted for the first block.

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-cat --target test_think_block && ./build-cat/tests/test_think_block`
  Expected: FAIL — the seam does not exist.

- [ ] **Step 3: Implement the seam and wire the painter**

  `thinkBlockSeparator()` in `src/tui/think_block.h`. In `src/main.cpp`:
  when a newly closed block is appended to `live.reasonSpansCache`, append
  the separator FIRST (when the cache is non-empty); render the active
  tail with a leading separator when the closed body is non-empty.

- [ ] **Step 4: Run the test to verify it passes**

  Run: `./build-cat/tests/test_think_block`
  Expected: PASS.

- [ ] **Step 5: Stage nothing; report the diff**

---

### Task 4: The compaction banner + the colored markdown summary

**Files:**
- Create: `src/tui/compaction_banner.h` (pure builders)
- Modify: `src/core/context_compaction.h` (`buildCompactionPrompt` — the
  structured summary template)
- Modify: `src/core/llama_client.{h,cpp}` (the compaction sink carries the
  token counts)
- Modify: `src/agent.{h,cpp}` (the event carries the counts)
- Modify: `src/main.cpp` (`appendCompactionSummary` — the banner + the body)
- Test: `tests/test_compaction_banner.cpp` (new; wire it into
  `tests/CMakeLists.txt`), `tests/test_context_compaction.cpp` (the prompt)

**Interfaces:**
- Consumes: `nexus::MiniTheme`, `Color`, `StyledText`.
- Produces: `nexus::formatTokenCount(long long)` → opencode's
  `Locale.number` shape ("183.3K", "3.2K", "999");
  `nexus::buildCompactionBanner(inTokens, outTokens, width, ruleColor,
  labelColor)` → the banner row's `StyledText` (a `─` rule on each side of
  the centered " Compaction · 183.3K in · 3.2K out " label).

**The opencode reference** (`packages/tui/src/routes/session/index.tsx`,
`CompactionMessage`): a hairline rule on each side of the label
"Compaction · 183.3K in · 3.2K out" (the label + the compaction request's
own usage), the whole row faint (`theme.text.muted`); below it a blank
line and the summary as MARKDOWN (`<markdown>` — the colored, highlighted
body).

THE CONTENT IS THE OTHER HALF: opencode's summarizer prompt
(`packages/core/src/session/compaction.ts`) demands a STRUCTURED MARKDOWN
summary ("## Objective", "## Requirements", …). Nexus's prompt demanded
"plain prose … no markdown headers", so the summary carried NOTHING to
color — the live report: "it just looks like formatted bolded text". The
prompt moves to opencode's template; the body then renders through the
same markdown renderer as the agent's replies.

- [ ] **Step 1: Write the failing tests**

  Pin the banner's shape: the label is present, the rule is drawn on both
  sides, the row's width is respected, the rule and the label carry their
  own colors, and the usage numbers use opencode's `Locale.number` shape.
  Pin the prompt's shape: it demands opencode's sections and no longer
  bans markdown headers.

- [ ] **Step 2: Run the tests to verify they fail**

  Run: `cmake --build build-cat --target test_compaction_banner test_context_compaction && ./build-cat/tests/test_compaction_banner && ./build-cat/tests/test_context_compaction`
  Expected: FAIL — the header does not exist; the prompt still bans
  markdown.

- [ ] **Step 3: Implement the header, the prompt and the painter**

  `src/tui/compaction_banner.h`: the token-count formatter and the banner
  builder. `src/core/context_compaction.h`: opencode's summary template in
  the prompt. `src/core/llama_client.{h,cpp}` + `src/agent.{h,cpp}`: the
  compaction sink and the event carry the counts (the shadowed span's
  tokens "in", the summary's tokens "out" — estimates, chars/4). In
  `src/main.cpp`'s `appendCompactionSummary`: paint the banner row, a blank
  line, then the summary body as markdown (indented three columns, like
  opencode's `paddingLeft={3}`). The recorded transcript event stays
  `compaction_summary` and carries the counts (the replay walks the same
  painter).

- [ ] **Step 4: Run the tests to verify they pass**

  Run: `./build-cat/tests/test_compaction_banner && ./build-cat/tests/test_context_compaction`
  Expected: PASS.

- [ ] **Step 5: Stage nothing; report the diff**

---

### Task 5: One frame per batch, not one per delta

**Files:**
- Modify: `src/main.cpp` (the agent event sink's post → a queued drain)
- Test: `tests/test_event_drain.cpp` (new; wire it into
  `tests/CMakeLists.txt`)

**Interfaces:**
- Consumes: `agent::AgentEvent`, `App::post`.
- Produces: `nexus::EventDrain` — a tiny pure queue+flag helper in
  `src/tui/event_drain.h` (new, header-only): `push(event)` /
  `takeBatch()` / `markPosted()` / `takePosted()`.

- [ ] **Step 1: Write the failing test**

  Pin the helper's contract: N pushes produce N events in FIFO order in
  one batch; the posted flag is set once and cleared by the consumer; an
  event pushed while the flag is set is still delivered by the NEXT
  batch (no loss).

- [ ] **Step 2: Run the test to verify it fails**

  Run: `cmake --build build-cat --target test_event_drain && ./build-cat/tests/test_event_drain`
  Expected: FAIL — the header does not exist.

- [ ] **Step 3: Implement the helper and wire the sink**

  `src/tui/event_drain.h`: the queue + the posted flag (mutex-guarded; the
  worker pushes, the UI thread drains). In `src/main.cpp`: the sink pushes
  the event and posts the drain ONLY when no drain is pending; the drain
  swaps the whole queue and processes every event (the existing switch,
  refactored into a named lambda), then paints the live blocks ONCE if
  the feed is dirty. The delta case no longer posts its own paint.

- [ ] **Step 4: Run the test to verify it passes**

  Run: `./build-cat/tests/test_event_drain`
  Expected: PASS.

- [ ] **Step 5: Stage nothing; report the diff**

---

### Task 6: The gate, the live test, the notes

**Files:**
- Modify: `plans/reference-notes/compaction-span-user-boundary.md`,
  `plans/reference-notes/reasoning-block-separator.md`,
  `plans/reference-notes/live-run-cpu-profile.md` (the fix's outcome)
- Modify: `.superpowers/sdd/2026-12-13-live-run-defects-plan/progress.md`
  (the ledger)

- [ ] **Step 1: The full clean gate**

  Run: `cmake --build build-cat --clean-first --target tests && cmake --build build-cat && ctest --test-dir build-cat --output-on-failure`
  Expected: all tests pass.

- [ ] **Step 2: The live test (the UI changes)**

  Run the fake SSE server (`scripts/loadtest/fake_sse_server.py`) under
  `tmux` with an isolated `db_path`; drive a thinking stream (the
  reasoning separators), a compaction (the divider) and two subagents
  (the parallel default); capture the panes and eyeball them.

- [ ] **Step 3: Verify the tracked plugin binaries**

  Run: `cmp` over `tools/lib/libtool_*.so` against the build's copies.
  Expected: byte-identical (no plugin source changed).

- [ ] **Step 4: Update the notes and the ledger**

  Record what each fix changed, the measured effect, and the deviation
  notes.

- [ ] **Step 5: Stage nothing; report the diff**
