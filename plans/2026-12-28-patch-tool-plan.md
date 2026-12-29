# The patch tool (B) — plan

Date: 2026-12-28
Status: APPROVED SHAPE (operator: "follow up with B" — B as described:
"add a patch/multiedit tool (model batches hunks per file into one call) +
render each call's body as a ---/+++ diff").

## The spec

The operator's original observation: opencode groups multiple edits to the
same file into ONE tool call whose body is a diff (`---`/`+++` headers +
`@@` hunks). A (the UI-side grouping of consecutive same-class calls) is
shipped (c4546a9 + 626ccb9 + 4724554). B is the tool-level half: the MODEL
batches its edits into one call, and the call's body renders as a unified
diff — fewer round-trips, one honest diff per file.

## The investigation (what exists today)

- `edit_file`: ONE old/new per call; the result = a summary line + a naive
  +/- payload (40-line cap, no headers — `tool_edit_file.cpp:98-117`).
- The renderer ALREADY colorizes diff bodies: `buildResultBody` keys on
  `toolName == "edit_file"` (`transcript_layout.h:293-306`) and routes the
  body through MiniHighlight's diff roles (+/-/context/muted ✓
  `mini_highlight.h:253-268`). Extending the key to `patch` is a one-line
  change; the coloring infrastructure EXISTS.
- opencode's shape (verified): `apply_patch` (normalized `patch`) — one
  call, `patchText` with `*** Update File:` sections; per-file unified diff
  in the metadata (`plugin/file-diff.ts`: `---`/`+++`/`@@` + additions/
  deletions counts). The `edit` tool stays one-old/new but emits a
  per-call diff.
- Tool plumbing: `tools.json` (name/description/handler/admin_only/
  parameters = JSON Schema) + `tools/child-tools.json` (the reduced child
  set); plugins register via `nexus_tool_plugin(<name> <src>)` in the root
  CMakeLists (POST_BUILD copies the .so into tools/lib); the dlopen ABI is
  `tool_execute` (tool_abi.h).
- Gating: `permissionGatedTools` default = {"edit_file", "write_file"}
  (`config.h:51`); modes ask/session/yolo.
- `toolArgMarquee` (`transcript_layout.h:112`) — the per-tool identifying
  argument preview on the call row.
- Tool grouping (A): the mutation class = {edit_file, write_file} keyed on
  the `path` argument (`tool_group.h`) — a patch's args carry `edits[]`,
  no single `path`, so patch calls do NOT group in v1 (decision 6).

## Design decisions (the rulings, written down)

1. **Name: `patch`** (opencode's canonical display name).
2. **Input: JSON `{edits: [{path, old_string, new_string, replace_all?}]}`**
   — schema-validatable by the existing ToolManager path (V4A patch TEXT is
   not, and is error-prone for the model). Same-file multi-edit = the core
   case; multi-file batches allowed.
3. **Semantics: two-phase ALL-OR-NOTHING.** Phase 1 simulates every edit in
   memory (each applied to the EVOLVING content — edit N sees edits 1..N-1;
   exact match, unique unless replace_all — edit_file's own rules). ANY
   failure rejects the WHOLE call with an honest error (which edit, which
   path, why) and writes NOTHING. Phase 2 writes the files. (The
   parseCondenseActions philosophy: a half-applied batch is worse than none.)
4. **Result: summary line + per-file unified diff** — `--- path` /
   `+++ path` / `@@ -a,b +c,d @@` + 3 context lines + -/+ lines. v1 = ONE
   hunk per file (common prefix/suffix line-trim; the middle carries the
   change — distant edits appear as one wide hunk with unchanged context
   between; multi-hunk refinement deferred). Per-file diff cap 60 lines,
   total cap 200, honest truncation note (the edit_file 40-line pattern).
5. **Renderer**: `isDiff` := toolName ∈ {edit_file, patch} — patch bodies
   color through the EXISTING diff roles. `toolArgMarquee("patch", args)` →
   the first edit's path + "+N" (e.g. `src/main.cpp +2`).
6. **Grouping**: patch does NOT join the mutation group class in v1 (its
   args have no single `path` — the seam's compatibility rule (non-empty
   equal paths) already excludes it). Batching IS the point — one patch
   call replaces the run. Revisit only if the operator wants patch-runs
   grouped.
7. **Gating**: `patch` joins the write-class gate — `permissionGatedTools`
   default += "patch"; `config.example.json`'s gated_tools += "patch".
8. **Manifests**: `tools.json` AND `child-tools.json` (children gain patch —
   batching helps them most; edit_file stays for single edits).
9. **Prompt**: one short `prompts/system.md` rule — multiple edits to the
   same file (or several files) go in ONE `patch` call.
10. **Seam**: `src/core/patch_ops.h` — header-only PURE (the repo's seam
    pattern): `PatchEdit`, `parsePatchEdits` (typed, honest errors),
    `applyPatchEdits` (the simulation — all-or-nothing), `unifiedDiffFor`
    (prefix/suffix trim + context + caps). Unit-testable without dlopen.
11. **Out of scope (v1)**: Add/Delete File sections; multi-hunk diffs;
    patch grouping; the MCP expose surface (unchanged — operators add
    `patch` to `mcp.expose` themselves if wanted); edit_file replacement
    (both tools coexist — single edits keep the cheap path).

## Tasks

### Task 1 — the seam + tests

- NEW `src/core/patch_ops.h` (decisions 2-4, 10) + NEW
  `tests/test_patch_ops.cpp` + CMake entry (rapidjson).
- Pins (fixture-derived content only — no product-wording pins): one edit;
  SEQUENTIAL same-file edits (edit 2 sees edit 1's output); replace_all;
  every failure shape (not found / ambiguous / empty old / missing field /
  bad type) → ok=false + the content map UNCHANGED; the diff shape (header
  lines exact, @@ integers, context lines, +/- lines, the cap's truncation
  note).
- VERIFY: `cmake --build build --target test_patch_ops &&
  ./build/tests/test_patch_ops` + ctest.
- COMMIT: `feat(core): the patch-ops seam — simulated all-or-nothing batch
  application + unified-diff hunks`.

### Task 2 — the plugin + manifests

- NEW `src/tools/plugins/tool_patch.cpp` (the dlopen TU: parse → read the
  files → `applyPatchEdits` → write → result = summary + per-file diff
  blocks; errors honest).
- Root CMakeLists: `nexus_tool_plugin(patch src/tools/plugins/tool_patch.cpp)`.
- `tools.json` + `tools/child-tools.json` entries (the schema: edits array,
  items required [path, old_string, new_string], replace_all boolean,
  additionalProperties false at BOTH levels; the description teaches the
  shape + the batching rule).
- VERIFY: the build (the .so compiles + POST_BUILD copies it) + a manifest
  load check (test_tools validates the manifest) + the seam suite still
  green.
- COMMIT: `feat(tools): the patch tool — batch edits, one call, diff bodies`.

### Task 3 — the renderer + gating + prompt + live proof

- `transcript_layout.h`: `isDiff` := {edit_file, patch}; the marquee patch
  case (decision 5).
- `config.h`: the gated default += "patch"; `config.example.json`:
  gated_tools += "patch"; `prompts/system.md`: the one-line batching rule
  (decisions 7, 9).
- `AGENTS.md`: the plugin count 19→20 + the tool list += patch.
- LIVE PROOF (the AGENTS.md rule): the fake server gains a `patchcall` mode
  (one patch call editing a scratch file twice) + the harness pane capture —
  the pane must show ONE `patch` call row + the colored diff body.
- VERIFY: the full clean gate (expect 90/90 — the new suite) + the live
  probe.
- COMMIT: `feat(tui): patch results render as unified diffs + write-class
  gating + the batching prompt`.

### Task 4 — push

- Push after the gate + the live proof (operator-authorized: push after
  clean gate/commit).

## Out of scope (v1) — restated

Add/Delete File sections; multi-hunk diffs; patch grouping in the tool
groups; the MCP expose surface; removing edit_file.

## 2026-12-29 rulings (operator)

Recorded here per the comment rule (code comments carry contracts only;
rulings live in their own files):

- The call line wears the "edit" display alias — the transcript NEVER
  shows "patch" as a tool name (months of opencode use, never a "patch"
  display); the model-facing name stays "patch" (manifest + wire).
- The result = per-file "Edited <path> (N occurrence(s) replaced)"
  summaries + the diff bodies; the batch "Patched N file(s), M edit(s)"
  count is never used.
- Diff bodies are numbered + bordered; width > 120 renders the split
  view.