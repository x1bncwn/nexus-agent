---
name: requesting-code-review
description: Use when completing tasks, implementing major features, or before committing to verify work meets requirements.
---

# Requesting Code Review

## When to use

Completing a task, implementing a major feature, or before committing
— to verify the work meets requirements.

## The rules

1. **Before requesting, verify your own work first.** Run the clean
   gate. Run the live battery if rendering changed. Don't ask for
   review of code you haven't tested.

2. **Ask the reviewer to check the RIGHT thing.** "Does this fix the
   root cause?" not "Is this OK?" — specific questions get specific
   answers.

3. **Provide the evidence with the request.** The test output, the
   battery capture, the log excerpt — the reviewer shouldn't have to
   re-run everything to evaluate the change.

4. **The review checklist:**
   - Does the change fix the ROOT cause (not a guard around a symptom)?
   - Are the matching tests updated and pinned?
   - Is the clean gate green (the project's full test suite)?
   - Does the live battery pass (if rendering changed)?
   - Are the contract comments updated (the project's convention
     docs, the file's banner)?
   - Is there any defensive code that should be removed?
