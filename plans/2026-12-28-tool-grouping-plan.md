# Tool grouping (opencode-style) — plan

Date: 2026-12-28
Status: APPROVED SHAPE (operator: "yes, opencode style, and then follow up
with B")

## The spec

The transcript shows a wall of rows for consecutive tool calls — many
successive reads/edits of the same file each paint their own "● name(args)"
row + "↳ result" row. The operator wants them FOLDED into a single tool-call
body in the UI, opencode-style.

The investigation (2026-12-28, ~/claude/opencode @ local clone):

- **Reads fold at the UI level, kind-based** — `routes/session/grouping/
  session.ts:78`: consecutive `read/glob/grep/webfetch/websearch` calls merge
  into one collapsible "exploration" group; config `session.grouping:
  auto|none` + a toggle keybind.
- **Edits fold at the TOOL level** — the `patch` tool (`apply_patch`,
  `packages/core/src/tool/plugin/patch.ts`): ONE call carries a `patchText`
  with multiple `*** Update File:` sections; the metadata carries a
  per-file unified diff (`plugin/file-diff.ts`: `---`/`+++` headers + `@@`
  hunks + additions/deletions). The `edit` tool itself is one old/new per
  call but emits a per-call diff body.
- That edit mechanism is **B (the follow-up)** — a new tool + schema +
  prompts; separate plan.

This plan is **A**: the UI-level folding, opencode-style.

## Design decisions (the rulings, written down)

1. **Two group classes.**
   - `Exploration` = `read_file`, `glob`, `grep`, `web_fetch`, `web_search`
     (opencode's explorationTools mapped to our tool names). Kind-based:
     any two consecutive exploration calls fold, REGARDLESS of path.
   - `Mutation` = `edit_file`, `write_file`. Path-based: fold only when the
     `path` argument is EQUAL and non-empty (the operator's "same file"
     requirement — edits to different files are different work).
   - Everything else (`shell`, `todo`, `think`, `skill`, `subagent*`,
     `job_*`, `ask_user`, `remember`, `self_prompt`) = `None` — never folds.
2. **First row = header (no new part type).** The first call of a run paints
   its normal row and OPENS the group (that row is the header). When a
   compatible call joins, the header's label grows ("● read_file ×4",
   mutation: "● edit_file ×3 (src/main.cpp)") and the joiner's rows paint
   then HIDE. A run of ONE is visually IDENTICAL to today (no ×1 suffix
   until a joiner arrives) — zero regression.
3. **Collapse hides every child row** (joiner call rows + ALL result rows
   including the first call's) — a collapsed group is ONE row. The existing
   `TranscriptBuffer::hide(id)` ("hide/show = collapse/expand (content
   height responds)") is the mechanism — no buffer changes.
4. **Click toggles.** The header row's body is a ClickableParagraph (the
   existing result-toggle pattern): collapsed → show/hide the child part
   ids + a dim " ▸"/" ▾" state suffix on the header. Expanded, each child's
   result row keeps its OWN click-to-expand (existing expandables) — the
   toggles live on different rows; no conflict.
5. **Adjacency by part-id contiguity + explicit boundaries.** The group is
   open only while compatible calls paint back-to-back. At the next
   ToolCallStart the group survives only if (a) the classes are compatible,
   (b) the group's last painted part is STILL the buffer's newest part
   (append-only registry ⇒ contiguity proves no row painted between), and
   (c) no pending-steer pin is active (`deliverPendingSteers` remaps ids —
   a steer boundary closes the group, semantically correct). Any
   incompatible/non-tool paint fails (b) or (c) and the group closes. No
   painter needs touching except renderToolEvent.
6. **Replay is free.** transcript_events stay per-call (tool_start/tool_end
   — unchanged records); replay re-runs renderToolEvent, so the SAME
   grouping logic re-derives the groups deterministically. The coarse
   conversation_history reconstruction path does NOT group (v1 scope).
7. **Pure seam first.** Classification/compatibility/path-extraction live
   in a header-only `src/tui/tool_group.h` (the tool_output.h /
   transcript_layout.h pattern) — unit-pinnable without a terminal; the
   paint wiring is verified live (tmux + fake server, the AGENTS.md rule).
8. **Path extraction** reuses the engine's arg JSON: `ev.toolArg` is the
   arguments JSON string (toolArgMarquee already parses `path` from it) →
   `parseJsonObject` + `getString(doc, "path")`. Missing/malformed/empty →
   never groups (mutation); exploration ignores paths.

## Tasks

### Task 1 — the pure seam + tests

- NEW `src/tui/tool_group.h` (header-only, nexus::):
  - `enum class ToolGroupKind { None, Exploration, Mutation };`
  - `toolGroupKind(name)` — the ruling-1 mapping.
  - `toolGroupPath(toolArgJson)` — the parsed `path` member ("" on
    missing/malformed/non-object).
  - `toolGroupCompatible(openKind, openPath, newKind, newPath)` — ruling-1
    compatibility (exploration×exploration → true; mutation×mutation →
    same non-empty path; else false).
- NEW `tests/test_tool_group.cpp` + CMake entry (rapidjson link).
  Cases: every tool name classifies per ruling 1 (+ empty/unknown → None);
  path extraction (valid / missing / malformed / array-root); compatibility
  matrix (exploration×exploration any paths incl. empty ✓; mutation same
  path ✓ / different ✗ / empty ✗; cross-class ✗; None×anything ✗).
- VERIFY: `cmake --build build --target test_tool_group &&
  ./build/tests/test_tool_group` green; `ctest -R tool_group`.
- COMMIT: `feat(tui): the tool-group classification seam (exploration kinds
  + same-path mutations)`.

### Task 2 — the paint wiring (main.cpp)

- Target state (the paint-target struct — main + lanes each own one):
  `openGroup` = {kind, path, headerRowPart, headerBodyPart, expanded,
  childPartIds, count}.
- `renderToolEvent` ToolCallStart: compute (kind, path); group survives per
  ruling 5 → paint the call row + record it as a child (hide when
  collapsed), grow the header label (×N / path suffix), markDirty the
  header. kind != None and no open group → paint normally, OPEN a group on
  that row (header = the call row; its body becomes clickable once count
  ≥ 2). kind == None → close, paint normally.
- ToolCallEnd: unchanged painting; the result row hides with the group when
  collapsed (the child-hiding covers it — the result part id joins
  childPartIds).
- Header toggle: ClickableParagraph on_activate → buffer show/hide over
  childPartIds + the ▸/▾ suffix + markDirty (the toggleResult pattern).
- Steer-pin boundary: `hasPendingSteerPins()` closes the group (ruling 5c).
- Replay: nothing to change (ruling 6) — verified by the live test.
- VERIFY: build; then the AGENTS.md live rule — tmux + fake server
  (MODE=tool): a run of 3+ successive read_file calls paints ONE collapsed
  row (×3); click → the rows return; 2 edits to the SAME path group, an
  edit to a DIFFERENT path starts a new group; a text row between calls
  splits the run; --resume replays the same grouping.
- COMMIT: `feat(tui): fold consecutive same-class tool calls into one
  group row (opencode-style exploration grouping + same-path mutations)`.

### Task 3 — B, the follow-up (SEPARATE plan)

The patch/multiedit tool: one call carries multiple hunks per file
(opencode's `apply_patch` shape — `*** Update File:` sections, per-file
`---`/`+++`/`@@` diff bodies, additions/deletions counts), rendered as a
diff. New tool plugin + tools.json schema + prompts + the diff renderer.
Written as its own plan when A lands.

## Out of scope (v1)

- The grouping knob (opencode's `session.grouping: auto|none` + keybind) —
  folding is always on; a knob can follow if the operator wants it off.
- File lists in exploration headers (v1 shows ×N; mutation shows the path).
- Grouping on the coarse history-reconstruction path.

## 2026-12-29 rulings (operator)

Recorded here per the comment rule (code comments carry contracts only;
rulings live in their own files):

- An exploration group = its OWN label row ("Exploring/Explored: N reads,
  M searches") + EVERY call line as a child — the first call's line
  included (the header must not consume it); member result bodies are
  never drawn; a lone exploration call folds too (label + hidden line).
- A mutation = successive same-path edits fold into ONE entry + ONE
  combined body (member results joined, exactly one newline); joiners
  paint no call line; born EXPANDED (the diffs visible without a click).
- The group label flips "Exploring" → "Explored" when the last result
  arrives; the glyph shows at any exploration count.

## 2026-12-30 rulings (operator)

- **Successive same-file exploration actions fold into ONE line**: a
  read_file joiner whose path matches an existing member line GROWS that
  line (×N) instead of painting a new one. The trigger: the operator
  expanded a 4-reads group, saw four separate call lines for the same
  file, and required the fold — "successive actions to the same file
  should be folded into one."
- Different paths keep their own lines ✓; non-read tools never fold ✓
  (each call is distinct work — a grep's pattern is its identity); the
  group's label, collapse behavior and replay derivation are unchanged ✓.
- The reproduction harness: `scripts/loadtest/e2e_sameread.sh` (the
  sameread fake-server mode — four same-file reads in ONE round; the
  pane shows the collapsed label in BOTH the live and the resumed boot).
  The fold itself manifests in the EXPANDED view — a click tmux cannot
  inject — so its verification is the operator's live session ✓.
- Status 2026-12-31: EXECUTED — gate green (clean-first tests → binary →
  ctest 93/94; job_registry load-flake passed standalone); the harness ran
  green: BOTH panes show "Explored: 4 reads" as one collapsed line.