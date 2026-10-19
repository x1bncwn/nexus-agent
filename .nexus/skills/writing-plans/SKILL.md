---
name: writing-plans
description: Use when you have a spec or requirements for a multi-step task, before touching code.
---

# Writing Plans

## When to use

You have a spec or requirements for a multi-step task — BEFORE
touching code.

## The rules

1. **The plan lives in the repo:** `plans/YYYY-MM-DD-<short-name>.md`.

2. **Each step has:**
   - What to change (files + the specific change)
   - How to verify (the test + the build + the battery if rendering)
   - What to commit (the commit message draft)

3. **The spec is the SOURCE.** The plan translates the spec into
   steps. If the spec is ambiguous, ask the operator BEFORE writing
   the plan.

4. **The design decisions are in the plan,** not in your head.
   The ruling, the constraint, the trade-off — write it down.

5. **Keep it under 2 pages.** A plan that's too long won't be
   followed. Reference the code for details; the plan carries the
   WHAT and the WHY, not every line of the HOW.

6. **The verification is part of each step,** not a final step.
   A step without verification is incomplete.

## What NOT to do

- Do NOT write a plan for a single-step change
- Do NOT write the plan after starting to code
- Do NOT skip the verification step for each step
- Do NOT leave design decisions implicit
