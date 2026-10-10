# Output Surfacing Contracts — Subagents & Background Jobs — Design

Status: DRAFT for operator review (2026-10-08). Research-backed: the
Claude Code leak (~/claude/claude-code) and opencode (~/claude/opencode)
studies in this session's transcript; all cited line numbers verified.
Roadmap position: post-P3 polish; supersedes nothing.

## Context

The operator's live complaints — subagent results unreadable (fixed:
decode, 3a58cd2), turns "never settling", narration-fabrication of bg
launches, output repetition — map to contracts the reference codebases
solve with three techniques nexus-agent lacks:

1. The completion notice CARRIES THE RESULT INLINE (Claude Code's
   `<task-notification>` embeds the child's full final reply in
   `<result>` and the job's output-file path — `LocalAgentTask.tsx:249-257`;
   opencode injects the result as a synthetic user message, `task.ts:227-254`).
   Our settle notice says "finished — read job_output": a mandatory
   second round-trip the model sometimes declines.
2. The LAUNCH RESULT SCRIPTS THE NEXT MOVE ("You will be notified
   automatically when it completes. Do NOT poll… briefly tell the user
   what you launched and end your response." — CC `AgentTool.tsx:1327-1338`,
   opencode `task.ts:31-41`). Ending the turn after an async launch is
   CORRECT behavior there because the contract promises the notification.
3. Results are BOUNDED with spill-to-disk (CC: 100K chars then persist +
   2KB preview, `toolResultStorage.ts:272-334`; opencode: 2000 lines /
   50KiB head+tail + spill, `tool-output-store.ts:74-104`), and empty
   results get an explicit marker ("(Subagent completed but returned no
   output.)" — CC `AgentTool.tsx:1344-1350`) because metadata-only tails
   make models end turns with nothing.

Out of scope (a follow-up spec): mid-turn settle delivery (mailbox join
at tool-round boundaries — CC `query.ts:1547-1643`), foreground-timeout→
auto-background, the interactive-stall watchdog, background subagents
(only background SHELL jobs exist here today).

## Goal

Every async completion surfaces its own result; every launch teaches the
model what happens next; no result grows unbounded; no empty result
passes silently.

## Changes

### 1. Settle notices carry the result inline (JobRegistry + Agent sink)

The settle sink's prompt text changes from
`"[background job shell-1 finished] [status: Completed]\nRead any
remaining output with job_output."` to a structured notice:

```
[background job shell-1 finished]
status: Completed
<output tail — last 2048 bytes of the retained ring, spill-prefixed when
 truncated: "[output truncated; full output: <spill path>]">
```

- The tail rides INLINE (the model rarely needs job_output after this —
  only for full logs; the spill path is in-band).
- Failure/kill notices carry the same tail plus the status detail.
- The old "Read any remaining output with job_output." line becomes
  "Full output (if truncated): the spill path above; use job_output to
  stream more." — the model reads files or calls job_output only when
  the tail is insufficient.
- Implementation surface: `JobRegistry::settle` (job_registry.cpp:359)
  gains the tail snapshot (it already runs after `trimRing` — take
  `j.out`'s last bytes); `Agent`'s sink wrapper (agent.cpp:94-102)
  formats the prompt. `settleSink_`'s signature gains the tail string.

### 2. Launch results script the contract (tool_shell plugin)

The background-launch tool result changes from
`"Background job shell-1 started.\nThe command keeps running in the
background. You will be notified when it finishes; read newer output
with job_output, stop it with job_kill."` to:

```
Background job shell-1 started — you will be notified automatically
when it completes; the notice will carry the output tail. Do NOT poll
job_output while waiting. Briefly tell the operator what you launched
and end your turn. (job_output for full logs mid-run; job_kill to stop.)
```

And tools.json's shell tool `background` parameter description gains:
`"true: run detached; the completion notice carries the output tail —
do not poll; end your turn."` (CC states the contract in schema, result,
AND prompt — three surfaces, `BashTool.tsx:241` + `prompt.ts:317,319`).
prompts/system.md keeps its anti-fabrication rule (2026-10-07) unchanged.

### 3. Subagent results: empty guard + bounded body + usage trailer

The result shape (both run() and runParallel paths; decode landed in
3a58cd2) becomes:

```
Subagent '<desc>' completed. <desc> · <in> tok in / <out> tok out

<decoded child reply — bounded>

<when the reply was truncated: "[subagent reply truncated; full reply:
<spill path>]">
<when the child replied with nothing: "(subagent returned no output)">
```

- Bound: 64KiB head+tail (half head, half tail — opencode's shape,
  `tool-output-store.ts:74-104`). Spill file under the same temp regime
  as the shell tool's (path in-band; the spill-writer helper follows
  the shell plugin's pattern). CC's 100K single-cap loses the tail; research says head+tail.
- Empty decoded reply → the explicit marker line (CC's
  `AgentTool.tsx:1344-1350` finding: metadata-only results make models
  end turns silently).
- Failure results keep the current `Error:`-classified text.

### 4. job_output stays as-is

The deprecated-in-CC lesson does NOT apply here: CC deprecated
TaskOutputTool because Read-on-file covers it; nexus has no file-read
guarantee on the ring (job_output IS the streaming read). job_output
remains the full-log tool; the notice makes it optional, not mandatory.

## Testing

- Unit (tests/test_job_registry.cpp): settle-sink tail content — a job
  whose output exceeds 2048 bytes settles with the LAST 2048 + the
  truncation marker; spill path in-band; a short-output job settles
  with the full tail and no marker.
- Unit (test_subagent.cpp): the 64KiB bound — a child reply > 64KiB
  (harness: mixedcall/subparallel mode serving a huge envelope) yields
  head+tail with the marker + spill path; an empty-reply child yields
  the "(subagent returned no output)" marker; existing pins (no raw
  `{"messages"`, budgets line) unchanged.
- Unit (test_tools.cpp): the launch-result contract text pinned (the
  shell plugin's background return string).
- Live: MODE=jobsnotice gains a long-output job; tmux capture shows the
  notice turn carrying the tail inline. MODE=mixedcall with a big-reply
  child; the ↳ preview shows the truncated marker.

## Files

- Modify: `src/tools/job_registry.{h,cpp}` (settleSink tail param,
  tail snapshot), `src/agent.cpp` (sink formatting), 
  `src/tools/plugins/tool_shell.cpp` (launch result text, spill-helper
  reuse), `src/tools/subagent.cpp` (bound + spill + empty guard),
  `tools/tools.json` (background param description),
  `scripts/loadtest/fake_sse_server.py` (long-output/big-reply modes),
  tests (three suites above), AGENTS.md (jobs section: the notice
  contract).

## Follow-up spec (not this one)

Mid-turn settle delivery; foreground-timeout→background; stall
watchdog; background subagents (runner detach + synthetic injection).
