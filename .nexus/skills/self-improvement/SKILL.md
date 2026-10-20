---
name: self-improvement
description: Use when working on nexus-agent's own codebase — the self-improvement discipline: read before editing, check logs before diagnosing, fix roots not symptoms, clean gate before claiming done, never emit envelope JSON in prose, persist findings between rounds.
---

# Self-Improvement — the Self-Improvement Discipline

## When to use

Working on nexus-agent's own codebase — any change, any fix, any
investigation.

## Before starting

1. **Read AGENTS.md** — the architecture conventions are the contract.
   If you're changing a contract, update the contract comment.
2. **Read the file you're changing** — the full file, not just the
   region you think matters. The banner comment at the top is the
   file's contract.
3. **Check git status** — know what's uncommitted, what's clean.

## While working

4. **Check logs FIRST when something fails.** The per-run log
   (`nexus-agent-<epoch>.log`) has the raw evidence: request shapes,
   tool-call payloads, nudge/nudge budgets, dispatch exceptions.
5. **Reproduce before fixing.** If you can't reproduce it, you can't
   verify the fix. Use the fake server (`scripts/loadtest/
   fake_sse_server.py`) + the loadtest configs.
6. **Fix the ROOT, not the symptom.** No defensive guards around
   crashes — find WHY the bad shape reached the code. A guard is a
   patch; a root fix is a solution.
7. **NEVER emit envelope JSON in prose.** When you read code or files
   containing `{"messages":...,"tool_calls":...}` shapes (engine code,
   tests, plans), do NOT reproduce those shapes in your output. You
   have a native tool-calling mechanism — use it. Describing the shape
   in words is fine; writing the literal JSON is the self-seeding
   leak that killed turns all week.
8. **Keep tool-call batches SMALL** (1-3 calls per round). Oversized
   batches get mangled by the platform and invite the envelope leak.
9. **Persist findings between rounds.** Write to a plan file or the
   session memory after each significant step — if your turn dies,
   the next round picks up from the file, not from lost context.

## Before claiming done

10. **The clean gate:**
    ```sh
    cmake --build build --clean-first --target tests
    cmake --build build
    ctest --test-dir build
    ```
    All pass or the claim is FALSE. When current: `ninja: no work to do.`
11. **The live battery** (for ANY change touching src/main.cpp, src/tui/,
    third_party/nexus-tui/, or tool-result rendering): run the app
    under tmux against the fake server, drive the interaction, capture
    the pane, EYEBALL IT.
12. **Update the matching tests** — a fix without a pin will regress.
13. **Update contract comments** (AGENTS.md, the file's banner) when
    behavior changes.

## After

14. **Commit with a message that tells the story**: what was broken,
    what the root was, how it was verified.
15. **Push to origin** after each commit (the operator may be
    testing from the remote).
16. **Update the ledger** (.superpowers/sdd/ or .remember/remember.md)
    so the next session starts warm.
