---
name: dispatching-parallel-agents
description: Use when facing 2+ independent tasks that can be worked on without shared state or sequential dependencies.
---

# Dispatching Parallel Agents

## When to use

2+ independent tasks that can be worked on without shared state or
sequential dependencies.

## The rules

1. **Identify what's actually independent.** Two tasks that touch
   the same file are NOT independent. Two tasks that each need the
   clean gate are NOT independent (the gate rebuilds everything).

2. **The `subagent` tool is the dispatch mechanism.** Same-round
   subagent calls group into ONE `SubagentRunner::runParallel`
   (waves of `subagent.max_parallel`, default 3). Each child gets
   its own tool set (reduced: no subagent/remember/ask_user).

3. **Each dispatch needs a COMPLETE brief.** The subagent has no
   conversation context — the task description must be
   self-contained: what to read, what to write, how to verify,
   what to report back.

4. **Per-child token budgets arrive in the result.** Check the
   budget before claiming success — a child that hit its budget
   may have truncated work.

5. **Subagent results:** decoded message text only, bounded 64KiB
   head+tail with in-band spill. `[desc]-prefixed child tool
   events render in the transcript.

## What NOT to do

- Do NOT dispatch subagents for sequential work
- Do NOT dispatch without a complete, self-contained brief
- Do NOT assume the subagent knows anything from the parent's context
