---
name: test-driven-development
description: Use when implementing any feature or bugfix, before writing implementation code. Write the pin test first, watch it fail, implement, watch it pass, clean gate.
---

# Test-Driven Development

## When to use

Implementing any feature or bugfix — BEFORE writing implementation code.

## The rules

1. **Write the pin test first.** The test defines the contract. Tests
   are pure-logic only (no network, no TUI) — plain `main()` with
   asserts, registered with CTest. Each test compiles only the TUs
   it needs.

2. **Watch it fail.** Run the test — it must fail for the right reason
   (the feature doesn't exist, or the bug still reproduces).

3. **Implement the minimal fix.** The smallest change that makes the
   pin pass. Don't gold-plate.

4. **Watch it pass.** Run the test again — it must pass.

5. **The full clean gate before claiming done:**
   ```sh
   cmake --build build --clean-first --target tests
   cmake --build build
   ctest --test-dir build
   ```
   All 22+ tests pass or the work is NOT done. When everything is
   current: `cmake --build build` prints `ninja: no work to do.`

## Wire the test

New tests go in `tests/test_*.cpp` + `tests/CMakeLists.txt`. If the
component is header-only (like `tool_call_parse.h` or
`context_compaction.h`), the test includes it standalone — no linking
against the full client.

## What NOT to do

- Do NOT write implementation first and tests after
- Do NOT skip the "watch it fail" step
- Do NOT run a partial build and claim green (partial builds hide
  header-only changes)
- Do NOT skip the clean gate (`--clean-first` is the equivalent of
  `rm -rf build && cmake -B build`)
