# Audit of recent changes — 2026-12-26

**Scope:** the 18 commits after the 2026-12-23 audit (`4a35636..HEAD`:
b104d06 … 5ebc332) + the uncommitted working tree. Read-only; no
`nexus-agent.db` rows touched. Prior audits (2026-12-15, DEFECT_AUDIT_2026-12-22,
2026-12-23) are not re-audited — this pass checks what landed SINCE them and
the status of their open items.

**Verification status:** VERIFIED, not static-only. `ninja -C build -n` →
`no work to do` (tree current at HEAD 5ebc332); full `ctest --test-dir build`
→ **86/86 PASSED in 463.62s** (run 2026-12-26, this audit's session). The
commit messages' gate claims (86/86 before each commit) are consistent with
the live run.

---

## The memory-system enhancements (the focus of this pass)

The reasoning-mirror series (9039413 plan → b319d37/2e3d55e/c0af086/0830dee/
95c854a/350ed1c, all 2026-12-26) is, measured against the memory system, the
biggest enhancement since the 2026-11-16 record-store redesign. The reasoning
channel — previously UI-only and discarded at every persistence seam — now
rides the full memory lifecycle:

1. **PERSISTENCE (Task 3, c0af086).** The typed log's `assistant/message`
   event gains a top-level `reasoning` member — turn-atomic (one event holds
   the turn's reasoning + content + calls). Emitted by the THREE reply-based
   writers (round-prose, round-tool, turn-end final); the clipped-continuation
   and malformed-nudge writers omit it by ruling (they write constructed
   pre-parse text — no parsed reply exists; documented at both sites). Empty
   reasoning adds NO member — a reasoning-free round's wire/log shape stays
   byte-identical. `session_projection` lifts the member onto
   `ProjectedMessage.reasoning` with guarded access (a corrupt row never
   breaks a resume; legacy events yield EMPTY — the resumed-pre-migration
   pin in test_session_projection).

2. **WIRE CARRIAGE (Task 4 → final ruling, 0830dee + 350ed1c).** Reasoning
   threads back into history on both writers with member order
   `{role, content, reasoning_content, tool_calls}` pinned by the parity test
   (test_request_shape). THE ORPHAN RULE: a reasoning-only turn (no Text, no
   ToolCall — the Esc-cut case) carries NO wire message on BOTH writers
   (claude-code `filterOrphanedThinkingOnly` parity) — the log keeps it, the
   wire drops it. Carriage is UNIVERSAL (the operator's ruling in 350ed1c:
   `reasoning_content` is part of the reply the provider emitted; threading
   it back is accepted or harmlessly ignored — the Task-4 per-provider knob
   `send_reasoning_history` landed and was removed the same day, schema +
   config parse + strip logic with it). The SCHEMA carrier lifts reasoning in
   `classifyReply` (the synthesized message's `reasoning_content` → leading
   Reasoning part) — the 2026-12-04 one-shape ruling holds: NO DIFFERENCE
   between carriers.

3. **COMPACTION COUNTS IT (Task 5, 95c854a).** `messageText` — the
   compaction estimator AND the summarizer's view of a projected message —
   now includes the reasoning. Moved from llama_client.cpp's file-local
   static to `history_message.h` so the seam is testable (session_projection.h
   ruled out by an include cycle). The summarizer SEES the thinking
   (claude-code parity: durable decisions live there); the estimator counts
   it ALWAYS (over-counting fires compaction a touch earlier — the safe
   direction; ledgered in the commit).

4. **THE DISTILLER READS IT (Task 5, 95c854a).** `captureEventText` renders
   the event's `reasoning` member as `[thinking] <r>\n<content>` — the
   distiller distills FROM reasoning (the live session's own reasoning carries
   audit findings; durable decisions and gotchas live in the thinking). The
   per-event cap bounds the combined text; orphan (reasoning-only) turns STILL
   render to the distiller — dropped from the wire, alive in the log. This
   discharges the gaps plan's reserved fold-in (gaps-plan :451-453: "the
   capture's reasoning-event rendering folds in THEN, not here" — THEN is
   now). Pinned in test_memory_capture (rendering + cap) and
   test_request_shape (messageText includes/excludes), both watched RED.

5. **MEMORY-ADJACENT (cb46477, 2026-12-24).** The context gauge PERSISTS
   across a model switch: the old zeroing both misreported occupancy and
   DISARMED the compaction trigger (a zeroed gauge defers compaction; the
   next request can blow past a smaller window). The gauge now holds until
   the next response re-measures; `promptMeasurement_` still resets
   (tokenizer-specific measure, invalid under a new model). The usage KV
   (`agent_memory usage.context_tokens`) persistence path is unchanged.

**Not memory enhancements (scope note):** the record store itself is
untouched in this window — no changes to `context_manager.*` or
`tool_remember.cpp` in `4a35636..HEAD`. The G1-G10 gaps of the 2026-12-25
audit stand as documented; G1 (no delete/condense path for `memory_record` —
zero `DELETE FROM memory_record` in `src/`, re-verified this pass) remains
the top open gap.

## Prior-audit item status

| Item (from) | Status this pass |
|---|---|
| F2/D1 — setModel clobbers reserved roles (12-23) | **FIXED** (cb46477): the loop gates on `isGeneralPoolRole` (:561-562); pinned by test_set_model_scope (PASSED) |
| F6 — status bar reads providers[0] (12-23) | **FIXED** (cb46477): thinking indicator + reasoning-effort label read `generalProviderPool(...)[0]`; live-verified per the commit |
| D2 — resolveContextWindow floors over the FULL vector (12-22) | **FIXED in the working tree** (uncommitted; the parallel opencode-agent session, 2026-12-26 — see the re-check section below): both call sites (init, setModel phase 3) now pass `nexus::generalProviderPool(config_.providers)` |
| D3 — catalogProviderFor takes the FIRST provider's id (12-22) | **FIXED in the working tree** (same session): `catalogProviderFor` iterates `generalProviderPool(cfg.providers)` |
| D4 — listModels dials providers[0] (12-22) | **FIXED in the working tree** (same session): the picker dials the general-pool head; a degenerate all-reserved config falls back to `providers.front()` (documented, no worse than the old shape) |
| F1 — config.openrouter.json live keys, untracked, NOT gitignored (12-23) | **OPEN** — `git check-ignore` still reports it unignored; one `git add -A` from committing live keys. Operator decision (gitignore rule vs overlay move vs rotation) |
| F3 — provider-level `comment_*` patternProperties missing (12-23) | **REFUTED — record corrected.** The provider items schema HAS the patternProperties (schemas/config.schema.json :336-338, blame → f5f3273 itself) and so does inference (:343-345); the 12-23 audit's line refs match a STALE COPY (the `tmp/audit-src*` lineage — the same copies that polluted this pass's greps before deletion). All `comment_*` keys in config.example.json live at inference or provider level; both validate. Residual LOW note: ROOT has `additionalProperties: false` with NO patternProperties — a root-level `comment_*` key would fail validation; nothing uses one today |
| F5 — subagent result bodies skip modelVisibleToolResult (12-23) | **OPEN (unchanged, narrow)** — the wave/single paths (:4280-4299) push the child's final body without the think-ack policy; the engine's final step is tool-free so exposure stays narrow |
| G1-G10 memory gaps (12-25 audit) | **DOCS ONLY this window** — all gaps stand except the reasoning fold-in (discharged, above) |
| AGENTS.md test counts (owed since 12-21) | **FIXED IN-WINDOW** — AGENTS.md now reads 85 unit-test binaries / 86 CTest entries (:244-246, matches the live ctest run); the 12-21 "owed" note was stale by 12-26. (This audit's first draft wrongly repeated the stale claim — corrected in place.) |

## The rest of the window (non-memory), verified-good

- **b104d06** background SEQUENCE (&&) jobs — the registry runs stages one at
  a time; test_job_registry extended (+76 lines), PASSED.
- **cfb4a03 / f4e7e0d / a4a2578** the config-interface pass completes: the
  writer addresses array elements (index segments), the schema-driven
  config-browser seam, and the /config browser + editor with staged edits,
  validation gate, and writer save. config_browser.h (744 new lines) +
  test_config_browser (717 lines) PASSED. The writer's atomic-swap mechanism
  (verified-good in the 12-23 pass) is unchanged.
- **4240d55** the plugin binaries untracked — `tools/lib/*.so` gitignored,
  POST_BUILD copies the freshly built ones in on every build. The committed
  stale-.so class (96c02a9) is dead by construction.
- **e096dd2 / 6e2d33f / 1b55700 / e75865b / 9039413 / 5ebc332** docs: the
  Ctrl+G deprecation, the REA executable-recovery plan, the memory gaps plan
  + audit, the parts-model plan, and the reasoning-mirror docs + the live
  e2e harness (`scripts/loadtest/e2e_reasoning_mirror.sh` +
  `config.reasoningmirror.json` — present, not run by this audit; ctest is
  offline by contract).
- **Working tree (uncommitted):** DEFECT_AUDIT_2026-12-22.md gains the
  verification pass (C1 fixed with teeth proven, H1/H3/M1/M2/M4 refuted,
  D-series added, H2 narrowed) and reference-notes/rea.md gains the
  delivery.next / failure-taxonomy / CAS-settings findings. Both are doc
  updates consistent with the code as read. The 2026-12-23 audit doc itself
  is still untracked — it should be committed (it is the record F3's
  correction amends).

## Working-tree re-check (2026-12-26, after the operator flagged the parallel opencode-agent session)

The working tree moved DURING this audit: a parallel session running the
opencode agent picked up the audit's minors. Its uncommitted change set
(verified line-by-line against the findings):

1. **D2/D3/D4 fixed as above** — pool scoping at `catalogProviderFor`, both
   `resolveContextWindow` call sites, and `listModels` (the operator:
   "opencode fixed to use chat pool not provider[0] etc."). The fixes match
   the 12-22 audit's sketch; the range-for over the `generalProviderPool`
   temporary is lifetime-safe; `listModels`' degenerate fallback is
   documented. **GAP: no direct test pins** accompanied the four sites
   initially — CLOSED by this session's completion pass (below): D2
   (window-floor) + D3 (catalog-scope) regression pins in
   `test_set_model_scope`, the `chatPoolHead` seam pin in
   `test_provider_pool`.
2. **REMAINING FINDING (same class, missed):** the flat-model backfill at
   TWO sites still reads the FULL vector's head — `config.cpp:337-340`
   (`cfg.model = cfg.providers.front().model` when `inference.model` is
   empty) and `llama_client.cpp:435-436` (the init-time duplicate). A
   role-reserved provider first in config would seed the CHAT model with the
   DISTILL model (mis-seeding the init catalog/window resolution + the
   status display; the rotation itself rides per-provider models, so live
   requests are unaffected). Masked today by config ORDER (the assistant
   provider is first) — the identical masking that hid D2/D3/D4. Fix shape:
   general-pool head with the same degenerate fallback listModels uses. NOT
   touched while the parallel agent held the files — FIXED by this session's
   completion pass after the operator's go-ahead (below).
3. **Reasoning-mirror review follow-ups ("the reviewer's I1/I2"):**
   `writeAssistantMessage` (assistant_reply.h — the TEST-ONLY round-trip
   serializer; zero production callers, grep-verified) now emits
   `reasoning_content`, completing universal carriage on the pin surface;
   the parity-test fixture gained a reasoning part so the member order
   `{role, content, reasoning_content, tool_calls}` is ACTUALLY pinned (I2 —
   the old fixture had none, so the byte-comparison never exercised it);
   the orphan-rule comment + AGENTS.md paragraph now state the guard is
   WRITER-LEVEL defense-in-depth — the engine never produces a
   reasoning-only turn today (I1). Stale "Task 4's knob" comments updated to
   the universal-carriage ruling. All consistent with 350ed1c.
4. **AGENTS.md test counts fixed** (73/74 → 85/86) in the same uncommitted
   diff — the "owed since 12-21" item is discharged there (this audit's
   first draft repeated the stale claim; corrected above).

**Verification (settled):** shell-1 completed on the merged tree (HEAD +
the opencode agent's working-tree changes): the tests target rebuilt and
**ctest passed 86/86 in 359.03s** — the diff builds and is green. (This
session's FIRST 86/86 run — 463.62s — verified HEAD 5ebc332 before the
working-tree changes landed.) NOTE: both runs are incremental; the
clean-first gate (hard rule) is still owed on the merged tree before any
commit.

## Hygiene note (resolved during this pass)

`tmp/audit-src`, `tmp/audit-src-1223`, `tmp/audit-src-1223b` (~1.1GB total)
were stale audit source copies from prior sessions — including RECURSIVE
self-copies (`tmp/audit-src/tmp/audit-src/…`, a copy that included the
previous copy) that polluted repo-wide greps with duplicate hits. The
operator deleted them during this pass. Lesson for future audits: copy the
tree EXCLUDING `tmp/` (or copy to a path outside the repo).

## Completion pass (2026-12-26, this session — the operator: "its your turn, you can fix it")

The D-class is CLOSED end-to-end:

1. **The seam:** `chatPoolHead()` in `provider_pool.h` — the general-pool
   head with the degenerate all-reserved fallback, nullptr only for the
   empty set. Pure, documented, pinned.
2. **The fixes:** both flat-model backfills now read the seam
   (`config.cpp` load-time + `llama_client.cpp` init), and `listModels`'
   pick was unified onto it (behavior-identical to the parallel agent's
   block — one pinned seam for the whole D-class).
3. **The pins (TDD — RED proven first):** `test_provider_pool` (the head's
   four cases), `test_set_model_scope` (the D2 window-floor + D3
   catalog-scope regression pins — observable through the fake-resolver
   seam — plus the backfill pin), `test_config_role_models` (the load-time
   backfill integration pin). The backfill pins were watched RED
   (`getModel()` → "distill-model") BEFORE the call-site fix; all three
   suites GREEN after.
4. **The gate:** FULL clean-first gate on the merged tree (HEAD + the
   parallel agent's changes + this session's): clean-first build passed,
   tests built, **ctest 86/86 PASSED in 356.28s**, final build printed
   `ninja: no work to do.` The tree is commit-ready (hard rule satisfied).

## Open items (no code changed by this audit)

1. **F1** — gitignore `config.openrouter.json` (or move the keys to the
   overlay); operator decision on rotation. HIGHEST urgency (live keys).
2. **G1** — the memory-record delete/condense path (the gaps plan's top
   item; the store grows forever).
3. Commit the working-tree doc updates + the 2026-12-23 audit doc (operator
   approval; this audit amends its F3 verdict — commit the correction, not
   just the original). The parallel session's code changes + this session's
   D-class completion ride the same commit decision — the clean gate has
   been run GREEN on the merged tree, so the commit is gate-ready pending
   operator approval.