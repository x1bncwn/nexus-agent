# The reference-notes mining — candidate list, 2026-12-30

The operator's directive: mine `plans/reference-notes/` for improvement ideas
from the other agents, research, implement. This doc is the durable candidate
list; each item carries its verification status against the CURRENT tree
(greps 2026-12-30 — the notes were written Dec 20-26, some items landed since).

## Verified PORTED already (do not re-propose)

- **REA executable recovery** (rea.md "tool-result budget contract", the
  highest-value item) — OPERATOR-CONFIRMED + code-verified:
  `src/core/tool_output.h` carries `deliveryNextForSpill` /
  `lossyDeliveryLine` / `deliveryPageArgsJson`; wired into shell spills
  (tool_shell.cpp, "REA recovery Task 2/5"), job_output (Task 3), subagent
  64KiB spills (subagent.cpp, Task 4), the job-registry settle notice
  (job_registry.cpp, Task 5). The rea.md note is STALE on this point —
  update it (mark PORTED with the sites).
- Seed snapshots (rea.md) — ported 2026-11-16 (seed_snapshot.h, the note
  says so).
- Compaction trigger placement (claude-code/deepseek-harness/kimi notes) —
  ported 2026-11-11 (the note says so; the compaction is opencode-shaped
  per AGENTS.md).
- Compaction template validation (opencode.md item 4) — landed 2026-12-27
  (summaryLooksStructured + the one-nudge retry — the very precedent the
  distill fix below mirrors).
- SessionMemory / extractMemories threshold-gated background extraction
  (Claudex.md) — covered by the memory capture system (G1-G10).
- Source tags on memory rows (qt-irc-test.md rec 3) — the record store
  carries provenance (rememberRecord's provenance member; the condense
  test pins it).
- Tool-loop cap graceful stop (tool-loop-max-steps note) — ported 2026-12-12
  (the cap branch at llama_client.cpp:3956).

## Open candidates (ranked by value/cost)

1. **REPEAT TOOL GUARD** — dsh `packages/guard/repeat-tool-reminder` +
   kimi `toolDedupe` converge; dsh's README calls it the cheap port that
   breaks stuck loops. VERIFIED unported (no repeat detection at the
   dispatch layer). Design (studied from the dsh source): advisory chains
   keyed by (tool name, canonical args — deep key-sort + stringify),
   reminders fire at EXACT counts [3, 5, 8] (first short, later detailed
   with a 500-char args preview), a different tracked call resets to 1,
   excluded tools (todo/think-class bookkeeping) are TRANSPARENT (neither
   count nor reset — they cannot launder a loop), restart-set tools
   (job_output/ask_user/subagent_status-class waits) END the chain on
   success without counting (failures count), new user message resets
   (our per-req scope does this naturally), in-memory only. Delivery:
   append the reminder to the tool result (in-band; the UI row shows it;
   the typed log carries it). Wiring site: `runOneCall`
   (llama_client.cpp:4072) — count post-execution (dsh's count point),
   append before the toolSink end event. Seam: `src/core/repeat_guard.h`
   (header-only pure: canonicalArgsJson + chain + verdict). Tests:
   canonicalization (key-order independence), chain counts/reset, threshold
   exactness, exclude transparency, restart semantics.
2. **GIT-STATUS SNAPSHOT** (claude-code.md "direct, cheap win") — branch +
   truncated status (2000-char cap + honest truncation note) + recent
   commits (log --oneline -5), memoized per conversation, injected into the
   system context. VERIFIED unported in the model context (the sidebar has
   git indicators — a UI affordance, not model context). Read-only git
   commands only, worker thread, bounded output.
3. **EXECUTABLE-RECOVERY REMAINDER** (rea.md) — the budget contract's
   other pieces: the per-tool `detail: complete|summary` knob, refuse-never-
   truncate, the catalog byte-budget. Partially relevant; needs a scoping
   pass before it is a task.
4. **PROMPT-HISTORY SESSION-FIRST ORDERING** (claude-code.md) — our
   PromptHistory exists (tui/prompt_history.h, unit-pinned) but is weaker:
   current-session-first ordering, persistence across restarts,
   remove-last-on-interrupt. Needs a gap pass against the current
   implementation before it is a task.
5. **SESSION TITLES** (opencode.md item 5 + kimi ranked 7) — LLM-derived
   titles for the session picker (ours shows raw ids). Medium cost (an LLM
   call + persistence), visible value.
6. **INSTRUCTION LEDGER** (opencode.md item 3) — typed append-only ledger of
   mid-chat user instructions with state folding, surviving compaction
   (ours decay with it). Bigger project.
7. **EXECUTION CLAIM / CRASH MARKER** (opencode.md item 1) — a
   turn-in-flight claim on the session; a claim surviving to next boot marks
   a crashed mid-turn. Medium.
8. **DURABLE SCHEDULE** (deepseek-harness.md) — delayed self-prompt with
   persistence across restart (self_prompt is in-memory, 8-chain cap).
9. **SUBAGENT CHILD PRESETS** (deepseek-harness.md) — children inherit
   everything today; presets would scope the child's tool/prompt set
   independently.
10. **SESSION-ARCHIVE ADMISSION** (deepseek-harness.md rule 5) — stop jobs
    + cancel subagent descendants on session switch (does not exist).
11. **TYPED FAILURE TAXONOMY** (rea.md + opencode.md design rule) — a closed
    failure set on every tool result; the UI never string-matches. Aligns
    with the test audit's flagged coverage degradations (the "Error:"
    discriminator family). Bigger project — the natural home for the audit's
    "product-side typed channels" flags.
12. **GUIDED WORKFLOW CONTRACTS** (rea.md) — the slash-command overhaul:
    objective + typed args + tool-naming steps + discipline preamble; user
    args rendered as JSON labeled "not instructions". The note calls it the
    upgrade the operator wants — needs an operator design conversation
    (scope).

Also noted, not ranked: reminder re-injection (kimi), permission policy
layers (kimi), pi-tui input kill-ring (kimi), keyset paging direction typing
(opencode — ours is equivalent), transfer/revert (opencode), canonical
conversation intermediate (deepseek-recipe — the multi-dialect path),
mode-aware max_tokens (deepseek-recipe), tokenizer-backed reasoning
accounting (deepseek-recipe), prompt-dump viewer (deepseek-recipe),
cache-key discipline (rea), Ghidra bridge pattern (rea — separate plan),
NDJSON decode primitive (rea — our MCP paths hand-roll it).

## Status

- 2026-12-30: list compiled; the operator-reported distill schema-gate
  defect took priority (plans/2026-12-30-distill-gate-retry-plan.md).
- Next: item 1 (the repeat tool guard) — design studied, ready to implement.