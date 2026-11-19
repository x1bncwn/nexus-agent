# deepseek-harness (dsh) — reference notes for nexus-agent

Source tree: `~/claude/deepseek-harness`. All-plugin Cordis agent harness
(TypeScript, pnpm workspaces). nexus-agent already ported several of its
subsystems; this doc records what we ported, where the port lives, and what
remains portable but unported.

## Already ported into nexus-agent

| dsh package | nexus-agent home | Notes |
|---|---|---|
| `packages/jobs` (+ `jobs-local`, `tool-jobs`) | `src/tools/job_registry.{h,cpp}` | `<kind>-N` ids, bounded output ring (256KiB live / 16KiB settled) with spill files, owner-session fence, staged TERM→KILL, settle-notice-as-user-message. dsh contract README confirms our port matches the design: contract/impl separation, owner-fenced access, first-wins settlement, events released after waiters. |
| `packages/subagent` (+ `fork-in-process`) | `src/tools/subagent.{h,cpp}` | History-boundary seed copy (last complete turn prefix), depth gating, reduced child tool set, parallel waves (P3). dsh's `maxActiveSubagents` capacity pool (default 8, per activation tree, admit-rejects without queueing) is NOT ported — we have waves of 3 via config but no per-tree capacity accounting. |
| web policy | `src/tools/web_policy.{h,cpp}` | SSRF guards, same-origin redirects, content-type/charset, HTML→text, search merge. |
| shell hardening | `src/tools/plugins/tool_shell.cpp` | argv-only execvp, staged process-group kill, tail retention + spill, env scrub. |
| skills two-phase | `src/tools/skill_manager.{h,cpp}` | dsh/DeepSeek catalog-body split (name/desc in prompt, body via tool). |

## Portable, not yet ported

- **`packages/guard`** (`repeat-tool-reminder`, `timeout-policy`): loop/tool
  guards. repeat-tool-reminder injects a reminder when the model repeats the
  same tool call; timeout-policy bounds tool execution. nexus-agent has
  MAX_TOOL_ITERATIONS and the 60s shell timeout but no repeat-detection
  guard. Candidate for a cheap port: hash (name + normalized args), warn at
  first repeat, hard-block at N.
- **`packages/schedule`** (`schedule`, `tool-schedule`): scheduled
  follow-ups — delayed self-prompt with persistence across restart.
  nexus-agent has self_prompt (in-memory, 8-chain cap) but nothing durable.
- **`packages/spill`** (`spill`, `spill-local`, `spill-policy`): output
  spill as a first-class package family with a policy layer. We spill
  per-tool (shell tails, subagent 64KiB head+tail) but have no unified
  spill policy.
- **`packages/compaction`**: context compaction as its own package with
  per-file coverage gates. Ours lives in `context_compaction.h` +
  `compactedHistorySummary`. Their docs emphasize "KV Cache effect" per
  package — a prefix-stability discipline worth auditing ours against.
  **Trigger placement is now ported in intent (2026-11-11)** — see below.
- **`packages/feedback`, `packages/goal`, `packages/plan`, `packages/todo`**:
  human feedback capture, session goals, logged planning, todo_write.
  nexus-agent has the `think` tool but no logged-plan or goal persistence.
- **`packages/session-query`**: durable session browsing/search/export.
  Our transcript_events table (plan C) is the seed of this.
- **`packages/preset`**: agent composition presets — child presets
  selected independently of the parent (dsh `agentPreset` cold resume).
  For us: subagent children currently inherit everything.

## Key design rules worth copying

1. **Contract/implementation separation**: abstract service class throws on
   direct load; compositions fail loudly at load time, never register an
   empty capability.
2. **Ownership fences are authorization, not secrecy**: ids are
   predictable; every control op re-checks the owner session id.
3. **Settlement is first-wins**: one terminal record, release waiters, THEN
   one round of event delivery; the settle event says whether a live wait
   already collected it (no double-notice).
4. **Admission rejects, never queues, at capacity** — a parent waiting on
   descendants must not wait on its own slot.
5. **Archive admission**: a workspace-level seam asks each subsystem to
   report running work per session and stop it one-at-a-time so one
   refusing member doesn't strand siblings. nexus-agent equivalent: our
   shutdown kills jobs via the worker control verb; a session-archive
   equivalent (stop jobs + cancel subagent descendants on session switch)
   does not exist.
6. **Per-package KV-cache-effect discipline**: every capability doc must
   state what prefix changes it causes. Our system-prompt rebuilds
   (memory block, skills catalog) violate nothing today, but the discipline
   is the right one for the future.

## Compaction trigger placement (investigated 2026-11-11)

Found while debugging *"auto-compaction never fires"* in nexus-agent
(`plans/2026-11-11-compaction-trigger-investigation.md`). dsh's shape is the
one we are porting:

- The check is a **pre-request hook**, registered on `agent/pre-step`
  (`packages/compaction/compaction-basic/src/index.ts:158-176`), which the
  agent loop fires **once per LLM request** (`packages/core/agent-loop/src/agent.ts:315-367`).
  After a tool round the loop returns to `preStep` → the check runs again
  with the tool results already in the context. It is NOT a step inside
  message assembly.
- The comparison: `if (measurement.totalTokens < spec.thresholdTokens) return null`
  (`index.ts:319`), re-measured after pruning (`:327`) and after each
  summary attempt (`:340`).
- Token source: **hybrid** — the last successful call's provider-reported
  usage as the baseline, plus a signed delta for everything appended since
  (`packages/llm/token-meter/src/index.ts:146-191`); a full chars/4 estimate
  only when no matching anchor exists.
- Budget math (`packages/compaction/compaction-basic/src/config.ts:153-217`):
  `threshold = min(window * 0.8, window - reservedCompletionTokens - 65_536)`
  — the same 0.8 ratio and 65 536 headroom nexus-agent already uses.
- Firing is **two-stage**: (1) model-free pruning of over-budget
  `tool/result` blocks (`packages/compaction/compaction-tool-result-pruner/src/index.ts:136-182`),
  (2) an LLM summary of the oldest balanced span, committed as one
  user-role "compact checkpoint" message on the session surface
  (`packages/compaction/compaction-basic/src/region.ts:471-522`).
- A **reactive** path also exists: on `CONTEXT_WINDOW_EXCEEDED` the
  compaction runs regardless of the threshold and the request is retried
  (`index.ts:190-234`).

Portable rule for nexus-agent: **the budget check belongs on the per-request
re-entry point of the request loop** — our in-turn tool/length-continue
re-issues re-enter the loop and must re-evaluate the budget.

## The subprocess wait contract (investigated 2026-11-15 — the shell hang)

Source: `packages/subprocess/subprocess-local/src/spawn.ts` (+ its spec
`tests/spawn.spec.ts`). dsh keeps process EXIT and pipe DRAIN as two
INDEPENDENT promises and settles on **either** of them, with a **grace
timer** as the backstop — never a sleep to the deadline:

- `directChildResult(child)` → resolves on the child's `exit` event.
- `observeOutputStream(...)` → resolves on the stream's `end`/`close`.
- `outputStreamsClosed = Promise.all([stdoutClosed, stderrClosed])`.
- The result settles on `launch.direct` OR `outputStreamsClosed`, whichever
  comes first; `pipeDrainTimer = setTimeout(..., spec.graceMs)` bounds the
  drain wait after the exit (spec: "bounds inherited-pipe draining after the
  shell exits" expects `< 1_000` ms).

**The stdin contract** (`spawn.ts:121`, `spec.stdio.stdin === 'ignore'`):
no stdin ⇒ fd 0 is **`/dev/null`** ⇒ "a command that reads stdin sees EOF
when none is supplied" (the spec asserts `cat` exits 0 with empty output,
it does NOT block).

**Our defect (fixed 2026-11-15)**: our foreground shell treated "both
capture pipes hit EOF" as "nothing left to watch" and slept until the
TIMEOUT DEADLINE. The pipes EOF a moment BEFORE the child becomes
reapable (the child's fds close in `exit_files()`, the zombie appears
later), so the parent parked for the whole timeout: **3 of 8 `cat` runs
took 60.080 s** at the real 60 s timeout. The operator's symptom was
"sed with no filename will just sit there forever".

**Our port**: `src/tools/child_exit_fd.h` (`openChildExitFd` — a **pidfd**,
Linux ≥ 5.3) is the event-driven form of dsh's exit promise: the pidfd
becomes readable the moment the child exits, so the wait loop wakes
immediately and reaps. The deadline waits become a backstop (the fallback
for kernels without pidfd_open is a bounded 25 ms slice, NEVER a sleep to
the deadline). The background path (`job_registry.cpp`) exposes the same
exit-notification fds through `collectWaitFds`, so the actor's single wait
always has something to wake on — otherwise a job whose pipes EOF'd could
sit unsettled for the whole wait budget.

Portable rule for nexus-agent: **never let "no fds left" mean "sleep to the
deadline"** — the exit and the drain are separate facts, and one of them
must be event-driven.

## Harness engineering worth stealing

- `test:coverage` per-file 100% gate on packages/*/*/src; `test:snapshot`
  = keyless recorded-session replay through shipped profiles (our
  transcript_events replay is the same idea — record what painters
  consumed, replay deterministically).
- Monotonic `SCHEMA_VERSION` for SQLite + never mutate committed
  generations (append version-named successors instead).
- `doc-sync` gates + generated docs projection — READMEs carry front-matter
  (description, kind) and CI checks they stay current.

## Open items for nexus-agent

- Subagent per-tree capacity (`maxActiveSubagents` analog) — currently only
  wave size 3.
- Session-archive admission: on session switch/quit, stop jobs + cancel
  live subagent descendants with parent cause, one at a time.
- Durable scheduled follow-ups (schedule package analog).
- Repeat-tool guard.
