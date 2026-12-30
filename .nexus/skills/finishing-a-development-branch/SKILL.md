---
name: finishing-a-development-branch
description: Use when implementation is complete, all tests pass, and you need to decide how to integrate the work.
---

# Finishing a Development Branch

## When to use

Implementation is complete, all tests pass, and you need to decide
how to integrate the work.

## The rules

1. **The clean gate is green.** All tests pass on a clean build —
   the final build reports no pending work.

2. **The live battery passes** (for any change touching rendering or
   the UI): the project's harness drives the app end-to-end.

3. **The project's convention docs are current.** The architecture
   conventions match the code. If you changed a contract, update the
   contract comment.

4. **The ledger is updated.** The session ledger reflects the final
   state.

5. **The operator decides the merge strategy.** Present the summary:
   what landed, what's pinned, what's open. Let the operator choose
   squash vs. merge vs. rebase.

## What NOT to do

- Do NOT claim done without the clean gate + live battery
- Do NOT leave contract comments stale
- Do NOT merge without the operator's explicit confirmation
