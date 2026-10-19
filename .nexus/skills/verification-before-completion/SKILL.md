---
name: verification-before-completion
description: Use when about to claim work is complete, fixed, or passing, before committing. Run the verification commands and confirm output BEFORE making any success claims — evidence before assertions always.
---

# Verification Before Completion

## When to use

About to claim work is complete, fixed, or passing — BEFORE committing.

## The rules

1. **Evidence before assertions ALWAYS.** Run the verification command
   and read the output before saying anything works.

2. **The clean gate is the minimum bar:**
   ```sh
   cmake --build build --clean-first --target tests
   cmake --build build
   ctest --test-dir build
   ```
   All pass or the claim is FALSE.

3. **For ANY change touching rendering** (src/main.cpp, src/tui/,
   third_party/nexus-tui/): also run the live test battery —
   the app under tmux against the fake server, drive the interaction,
   capture the pane, and EYEBALL IT before claiming the rendering works.

4. **Run the gate AFTER your last edit.** If you edit a file after
   the last gate run, the gate is stale. Run it again.

5. **`ninja: no work to do`** is the signal that everything is current.
   If your build prints compile lines, something was stale.

6. **If you can't verify, say so.** "I couldn't run the gate because..."
   is honest. "It should work" is not.

## What NOT to do

- Do NOT claim tests pass without running them
- Do NOT claim "it should work" without evidence
- Do NOT skip the live-test rule for rendering changes
- Do NOT run a partial build and say "green"
