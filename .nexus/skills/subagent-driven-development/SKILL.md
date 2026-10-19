---
name: subagent-driven-development
description: Use when executing implementation plans with independent tasks — dispatch each task to a subagent for fresh-context execution.
---

# Subagent-Driven Development

## When to use

Executing implementation plans with independent tasks — dispatching
each task to a subagent for fresh-context execution.

## The rules

1. **Read the plan, split into independent tasks.** Tasks that share
   files or state are NOT independent — group them into one task.

2. **Each task gets a COMPLETE, self-contained brief.** The subagent
   starts fresh — no conversation context. The brief must include:
   - What files to read (and WHY — the contract to understand)
   - What to write (the exact spec — API contracts, test expectations)
   - How to verify (the build + test commands + what "pass" means)
   - What to report back (diff summary, test results, deviations)

3. **Same-round calls group into ONE parallel run** (waves of
   `subagent.max_parallel`, default 3). Each child inherits history
   to the last complete turn; depth-gated (`subagent.depth`;
   `config subagent.max_depth`, default 1).

4. **The child's tool set is REDUCED** (tools/child-tools.json):
   no subagent, no remember, no ask_user. Design the task to work
   with the child's tools.

5. **Verify the subagent's work yourself.** The subagent reports —
   but you run the clean gate before committing. The subagent's
   "tests pass" is a claim, not evidence.

## What NOT to do

- Do NOT dispatch without a complete brief
- Do NOT trust the subagent's verification — run the gate yourself
- Do NOT give a subagent a task that depends on conversation context
