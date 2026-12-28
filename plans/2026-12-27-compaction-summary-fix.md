# Compaction summary fix — the echo bug (A) + the structured-format enforcement (B)

**Date:** 2026-12-27 · **Operator sequencing:** after the REA plan (complete 6/6, `b1aa555..785c5ab`) · **Status: IN PROGRESS**

## The operator's report

Two parts (memory key `compaction-summary-issue`):

- **(A) Display bug:** after the `Compaction · 779.2K in · 166 out` banner, the shown
  "summary" was the PREVIOUS turn's raw in-flight assistant text + tool markup.
- **(B) Format upgrade:** the summary should have SECTIONS, HEADINGS, RELATED FILES —
  like other code agents. Check the reference codebases first.

## ROOT CAUSE (established from the live log — `nexus-agent-1798375808.log`)

**:1190** `[15:41:04] [memory-seed] generateRaw: ok, content=The builder hit a rapidjson
typing problem — ...` — **the summarizer call RETURNED THE ECHO**: the model copied a
conversation message (166 tokens) instead of summarizing. **:1191** `checkpoint recorded:
seqs 2..1734 tokens 779154->166` — the echo replaced 1,733 messages / 779K tokens. The
TUI rendered faithfully; the display is NOT the bug.

Why the echo got through and why the model echoed — four stacked causes:

1. **The system-prompt contradiction.** `doRawGenerate`'s default system prompt
   (llama_client.cpp:1448-1453) says *"concise plain prose. Output only the summary. Do
   not add commentary or JSON."* — while `buildCompactionPrompt` (the user message)
   demands the structured-markdown contract (`## Objective` … `## Important Context`,
   the 2026-12-13 opencode-parity audit). Contradictory instructions; the system prompt
   outranks → flat prose at best, degenerate output at worst.
2. **No anti-echo lead.** opencode's `buildPrompt` (compaction.ts:217) opens with
   *"Summarize only what the user and the assistant said and did. Leave out instructions
   and setup the assistant was given rather than told by the user…"* — ours lacks it.
3. **No template validation / NUDGE retry.** opencode has NUDGE (compaction.ts:248-249:
   *"The previous response did not fill in the required summary template…"*) + output-limit
   detection (:872). Ours has only the length/bracket gate (llama_client.cpp:1418-1425) —
   an echo is ≥32 chars and bracket-free, so it sails through. An echo contains NO `## `
   heading → validation catches it.
4. **The misleading log tag.** The compaction summarize call logged under `[memory-seed]`
   (the G9 stale-tag class) — the diagnosis took a detour because of it.

Also established (context for the tasks):

- `prompts/compact.md` is **DEAD** (zero references in src — the live prompt is built
  inline in `context_compaction.h`). Two contradictory compaction prompts live in the tree.
- `recordCompaction`/`latestCompaction` (context_manager.cpp:1240/:1395) have **ZERO
  callers** — the `compactions` table is never written by current code (the recent
  compaction has no DB row; the checkpoint lives only in conversation_history). FLAGGED
  for the operator — NOT fixed here (scope).
- The renderer is READY (main.cpp `appendCompactionSummary`: banner + colored markdown
  body, opencode parity, demonstrated live 2026-12-26). (B) is a PROMPT-side +
  enforcement fix, not a renderer fix.
- `generateRaw(prompt, system?, role?)` — the memory distiller always passes its own
  system prompt (memory_capture.cpp:159/167/420/430); **compaction is the only default-
  system caller** → fixing the default is safe.
- The refusal path already exists: an EMPTY summary → `summaryIsSmaller`/empty guard
  (llama_client.cpp:2468-2474) ships the previous shape ✓ — a failed nudge degrades
  gracefully with zero new machinery.
- `test_compaction_summary.cpp` drives the REAL compaction path against a tiny fake
  server (answers every request with a fixed markdown summary) — the home for the
  nudge-retry E2E pin. `test_context_compaction.cpp` pins the prompt builder (the
  structured-markdown sections are ALREADY asserted there, 2026-12-13).

## Reference shapes (checked, per the operator's directive)

- **opencode** (`packages/core/src/session/compaction.ts`): SUMMARY_TEMPLATE (:174-205 —
  the exact `##` sections we already carry; its Relevant Files rule is RICHER: "at most
  15, most important first… include paths outside the cwd"), SUMMARY_RULES (:207-213 —
  terse bullets, exact paths/symbols/commands, **workflow state: uncommitted/committed/
  pushed/under review/merged**, never mention the summary process), the anti-echo lead
  (:217), update/consolidate semantics (:229-245), NUDGE (:248-249), output-limit
  detection (:872). Our buildCompactionPrompt already ported most of this (2026-12-13) —
  the gaps are the anti-echo lead, the richer Relevant Files rule, the workflow-state
  rule, and the ENFORCEMENT (validation + nudge + system alignment).
- **claude-code**: the checkpoint shape in our own conversation history mirrors it
  (sections + related files); no further port needed — opencode is the direct ancestor
  of our contract.

## Tasks

### Task 1: template validation + the NUDGE retry (the (A) fix)

**Files:** `src/core/context_compaction.h` (the pure helper), `src/core/llama_client.cpp`
(`compactedHistorySummary` :1386-1434 — the retry), `tests/test_context_compaction.cpp`
(the helper pins), `tests/test_compaction_summary.cpp` (the E2E pin).

- [x] **Step 1:** RED — `summaryLooksStructured(text)`: true iff some line starts with
  `"## "` (the LENIENT rule — the existing fixture `"## Earlier work"` must pass; an
  echo must fail). Pins: the live echo text → false; the fixture → false-proof; plain
  prose → false; a `##`-bearing summary → true.
  (Also pinned: a `###`-only text → false; a heading on the LAST line without a
  trailing newline → true ✓.)
- [x] **Step 2:** RED (E2E) — test_compaction_summary: the fake server answers the FIRST
  request with the echo-shaped reply and the SECOND with the template summary → the
  recorded checkpoint is the TEMPLATE one (the nudge fired). (Server: a request counter
  switching the reply.)
  (The kEcho fixture IS the live reply from log :1190 ✓; the FakeServer gained a
  firstReply mode set BEFORE start ✓ — no race; the RED run failed EXACTLY the three
  new assertions: the sink got the echo, requests()==1, the log got the echo ✓.)
- [x] **Step 3:** implement — the helper in context_compaction.h; `compactedHistorySummary`
  validates after the existing sanity gate; on failure: WARN log + ONE retry with
  opencode's NUDGE text (as the user turn of a second generateRaw carrying the same
  prompt); re-validate; still bad → return "" (the :2468 guard ships the previous shape).
  (Implemented as the TWO-ATTEMPT LOOP ✓ — empty/invalid is NOT retried (the old
  contract ✓); an unstructured reply is cleared + nudged once ✓; a second failure falls
  through to the existing refusal ✓. `kCompactionNudge` sits beside the helper ✓.)
- [x] **Step 4:** GREEN both; **Step 5:** gate + commit
  `fix(compaction): the summarizer's output is validated — the nudge retry retires the echo (Task 1)`.

### Task 2: the system-prompt contradiction (the (B) enforcement, half 1)

**Files:** `src/core/context_compaction.h` (the named constant), `src/core/llama_client.cpp`
(doRawGenerate's default :1448-1453), `tests/test_context_compaction.cpp`.

- [x] RED: pin `kCompactionSystemPrompt` — contains "structured" + "Markdown", BANS
  "plain prose", bans repeating the conversation ("never repeat the conversation"),
  bans JSON/commentary. GREEN: the constant; doRawGenerate's default uses it (the only
  default-system caller is compaction ✓; the distiller passes its own ✓).
  (The constant avoids the literal "plain prose" while banning the CLASS
  ("never substitute prose paragraphs for the template") ✓ — the pin's
  absence check stays honest ✓. RED = the undefined symbol ✓.)
- [x] Gate + commit `fix(compaction): the summarizer's system prompt matches the contract — plain-prose contradiction retired (Task 2)`.

### Task 3: the opencode prompt enrichments (the (B) content)

**Files:** `src/core/context_compaction.h` (buildCompactionPrompt), `tests/test_context_compaction.cpp`.

- [x] RED pins: the anti-echo lead ("Summarize only what the user and the assistant said
  and did…"), the Relevant Files enrichment (at most 15, most important first, outside
  the cwd included), the workflow-state rule (uncommitted/committed/pushed/under review/
  merged). GREEN: port the three passages (keeping the existing sections/rules — they
  already match opencode).
  (RED = exactly the 8 new assertions ✓. Also fixed in the pass: the prompt's
  "the conversation ABOVE" was an opencode wording carry-over — our transcript rides
  BELOW the instructions ✓ → "below" ✓. All three passages ported VERBATIM from
  compaction.ts (:217 / :200 / :212) ✓.)
- [x] Gate + commit `fix(compaction): the anti-echo lead + the richer file list + the workflow-state rule (opencode parity, Task 3)`.

### Task 4: the misleading log tag — OBSOLETE (already fixed by 27aa8bf)

**Files:** ~~`src/core/llama_client.cpp`~~ — verified 2026-12-27: the tag fix LANDED
with the memory-gaps plan's Task 11 (`27aa8bf` — `git log -S memory-seed -- src/` shows
it as the removing commit; today's source logs `generateRaw` under `[llama_client]`,
llama_client.cpp:1556, and `memory-seed` has ZERO occurrences in src). The live log's
`[memory-seed]` lines (including :1190, the echo) come from the STALE RUNNING BINARY —
a process keeps its binary until restart; after the operator restarts, the compaction
call logs honestly. The role-following refinement (role arg or `[raw-generate]`) is
nice-to-have, NOT needed for honesty — dropped.

- [x] Verified obsolete (no code change; the grep + git history are the evidence).

### Task 5: the dead prompt file

- [x] Delete `prompts/compact.md` (ZERO references — the live prompt is inline; leaving
  a contradictory second compaction prompt in the tree is a trap). Note in the commit.
  (git rm'd ✓ — the reference scan was re-verified at deletion time: zero hits in src.)
- [x] Gate + commit `chore(prompts): delete the dead compact.md — the inline builder is the only compaction prompt (Task 5)`.

## Verification

- Unit pins (Tasks 1-3) + the E2E nudge pin (Task 1) + full clean gate per task.
- **Live check — COMPLETE 2026-12-27** (`e2e_compaction.sh`, MODE=compactmd —
  the structured fixture; MODE=compact's prose fixture is now REFUSED by the
  new validation BY DESIGN, the echo class ✓): the run recorded NINE
  compaction events in the harness session ✓; the folded requests shrank
  structurally (9 messages against 29 turns of history ✓ persisted across
  --resume ✓); the rendered pane carried EVERY template section (Decisions /
  Work State + Completed/Active/Blocked / Next Move / Relevant Files /
  Important Context ✓ — headings colored by the renderer ✓). The harness is
  data-driven + structural (dump shapes, typed-log events, zero text
  matching — the validation gate is the structural oracle: a recorded event
  exists ONLY for a validation-passing summary ✓). The nudge-recovery path is
  pinned by the unit E2E (test_compaction_summary — the LIVE echo as its
  fixture ✓), not re-run live.

## Out of scope (flagged, not fixed)

- ~~`recordCompaction`/`latestCompaction` zero callers~~ → **OPERATOR RULED 2026-12-27:
  DELETE (option 1 of the two)** — became Task 6 below. The table + its historical rows
  stay untouched (never a destructive DB operation); the typed log's `compaction/summary`
  events remain the single source of truth (same DB, same SQL for audit).
- The compaction-summarize call's model choice / role pool (which model wrote the echo)
  — the validation + nudge retire the CLASS of damage regardless of the model.

### Task 6: delete the orphaned compaction-record API (operator ruling: option 1)

**Files:** `src/core/context_manager.h` (the two declarations), `src/core/context_manager.cpp`
(recordCompaction :1240-, latestCompaction :1395-), any test references (checked first).

- [x] Check: zero callers in src ✓ (established) + grep tests/ for both names — any
  referencing test goes with the functions (they test the deleted API).
  (Both greps re-run at deletion time: ZERO hits in src AND tests ✓ — the only test
  was test_compaction_store.cpp, itself 100% orphan-API ✓ → deleted with its CMake
  entry (:279-287 block + the aggregate list line); ctest count 89 → 88.)
- [x] Delete both declarations + definitions + the CompactionRow struct IF it has no
  other user (check). The TABLE stays (historical rows; no destructive DB operation).
  (Done ✓ — struct + both decls (context_manager.h), both defs (context_manager.cpp);
  CompactionRow had NO other user ✓. The stale llama_client.h comment ("the
  compactions table is the durable source") corrected to the typed-log truth ✓.
  CREATE TABLE + the eraseSession cascade STAY (non-destructive ✓). Compile sanity:
  test_context_manager rebuilt+linked ✓, CMake reconfigured ✓.)
- [x] Gate + commit `chore(memory): delete the orphaned compaction-record API — the typed log is the single source of truth (operator ruling, Task 6)`.