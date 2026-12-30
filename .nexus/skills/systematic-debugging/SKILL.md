---
name: systematic-debugging
description: Use when encountering any bug, test failure, or unexpected behavior, before proposing fixes. Check logs, reproduce, diagnose from evidence, fix the ROOT cause — no defensive hacks.
---

# Systematic Debugging

## When to use

Any bug, test failure, or unexpected behavior — BEFORE proposing any fix.

## The rules

1. **CHECK LOGS FIRST.** The project's logs have the raw evidence —
   search the newest log for the keyword.
   The log shows the request bodies, the tool-call shapes, the
   dispatch exceptions — everything.

2. **REPRODUCE before fixing.** If you can't reproduce it, you can't
   verify the fix. Use the project's reproduction harness (fake
   endpoint + the edge configs its convention docs name) and capture
   every outgoing request byte-for-byte.

3. **NO GUESSING.** Diagnose from evidence. Read the code. Read the log.
   Read the wire dump. Don't assume — measure. Add log-marker bisection
   between known-good and known-bad points when the exact throw site
   is unclear.

4. **Fix the ROOT, not the symptom.** No defensive guards around the
   crash — find WHY the bad shape reached the code. A guard around a
   symptom is a patch; a root fix is a solution.

5. **VERIFY the fix.** Reproduce the original failure — it must be gone.
   Run the matching test suite. Then the full clean gate (the project's
   documented build + test commands).

6. **UPDATE the matching tests** to pin the fixed behavior. A fix
   without a pin will regress.

## What NOT to do

- Do NOT add defensive try/catch around symptoms
- Do NOT guess at the root cause without evidence
- Do NOT skip the reproduction step
- Do NOT claim it's fixed without running the clean gate
- Do NOT add name/extension lists where content inspection serves
