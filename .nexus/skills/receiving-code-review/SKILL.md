---
name: receiving-code-review
description: Use when receiving code review feedback, before implementing suggestions. Requires technical rigor and verification, not performative agreement or blind implementation.
---

# Receiving Code Review

## When to use

Receiving feedback on your work, before implementing suggestions.

## The rules

1. **Verify technically — don't blindly implement.** Test the
   suggestion against the evidence. Read the code the feedback
   references. Run the test the feedback claims fails.

2. **If the feedback is WRONG, say so with evidence.** Show the
   code, the log, the test output — the concrete artifact that
   contradicts the claim. The reviewer will thank you for preventing
   a bad fix.

3. **If the feedback is RIGHT, fix the ROOT cause.** Don't apply
   the suggestion as a surface patch — understand WHY it's right
   and fix the underlying issue.

4. **The most common failure:** performative agreement — "you're
   right, I'll fix that" without actually understanding the issue.
   Understand first, then fix.

## What NOT to do

- Do NOT implement a suggestion without verifying it's correct
- Do NOT agree to be agreeable — verify or push back with evidence
- Do NOT fix the symptom the reviewer noticed while leaving the
  root cause in place
