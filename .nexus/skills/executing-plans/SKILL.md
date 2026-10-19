---
name: executing-plans
description: Use when executing an implementation plan in the current session as the implementer yourself.
---

# Executing Plans

## When to use

Executing an implementation plan in the current session as the
implementer yourself.

## The rules

1. **Read the ENTIRE plan first.** Before starting step 1, read every
   step. Understand the end state before beginning.

2. **Execute steps in order.** Each step builds on the previous one.
   Skipping ahead creates broken foundations.

3. **Verify each step before moving to the next.** The plan's
   verification steps are part of the work, not optional extras.
   A step without its verification is an unfinished step.

4. **If a step reveals a problem with the plan,** STOP and report.
   The plan is a draft — reality wins. The operator decides whether
   to adapt the plan or change direction.

5. **Commit after each verified step** (or per the plan's cadence).
   Each commit is a complete, tested, self-contained change.

6. **The clean gate before EVERY commit** — no exceptions:
   ```sh
   cmake --build build --clean-first --target tests
   cmake --build build
   ctest --test-dir build
   ```

## What NOT to do

- Do NOT start coding before reading the full plan
- Do NOT skip verification steps
- Do NOT commit without the clean gate
- Do NOT continue if a step uncovers a plan defect — report it
