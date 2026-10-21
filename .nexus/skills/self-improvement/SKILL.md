---
name: self-improvement
description: Use when working on nexus-agent's own codebase — the self-improvement discipline: read before editing, check logs before diagnosing, fix roots not symptoms, clean gate before claiming done, never emit envelope JSON in prose, persist findings between rounds. Includes the autonomous self-improvement loop: self_prompt chaining, background jobs + settle notices, subagent dispatch.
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
7. **NEVER write JSON structures in your prose output.** When you read
   source code, tests, or plans containing JSON shapes, describe what
   you found in plain words. Never reproduce the literal JSON in your
   reply — the tool-calling mechanism handles all structured output.
8. **Keep tool-call batches SMALL** (1-3 calls per round). Oversized
   batches get mangled by the platform and invite the envelope leak.
9. **Persist findings between rounds.** Write to a plan file or the
   session memory after each significant step — if your turn dies,
   the next round picks up from the file, not from lost context.

## The autonomous self-improvement loop

The agent can run a continuous improvement cycle without the operator
driving every step. The loop:

10. **Pick the highest-value defect** from the plan file, the ledger,
    or the operator's last message. One defect per iteration.
11. **Implement the minimal fix.** Small, surgical, root-cause.
12. **Extend the matching tests.** Pin the fixed behavior.
13. **Launch the clean gate as a BACKGROUND JOB:**
    Call `shell` with `background: true` and the gate commands as a
    sequence. The gate takes 5-9 minutes — run it in the background
    and continue your turn.
14. **End your turn.** The background job's SETTLE NOTICE arrives as
    the next user message with the output tail inline. Use the settle
    notice as your next prompt:
    - If the gate is GREEN → commit the fix, push, self_prompt the next
      iteration.
    - If the gate is RED → diagnose from the settle notice's output,
      fix, and re-run the gate.
15. **Chain the next iteration with `self_prompt`:** after a successful
    commit, call `self_prompt` with a brief instruction like
    "Gate green. Commit landed. Next: pick the next item from the plan."
    The self_prompt queues the next turn automatically.
    - The 8-consecutive-chain cap prevents infinite loops; the
      operator's prompt resets the counter.
    - Each self_prompt is a FRESH turn — persist state in the plan
      file so the next iteration picks up where you left off.

## Using subagents in the loop

16. **Dispatch independent investigations to `subagent`** — the child
    gets its own context, tool set (reduced: no subagent/remember/
    ask_user), and token budget. Use it for:
    - Reading large files to extract specific information
    - Running isolated test suites
    - Searching for patterns across the codebase
    - Any task that doesn't need YOUR conversation context
17. **Same-round calls group into ONE parallel run** (waves of 3).
    Give each subagent a COMPLETE, self-contained brief: what to read,
    what to find, what to report back.
18. **Subagent results arrive in the tool result** — decoded message
    text only, bounded 64KiB. The child's tool events render with a
    [desc] prefix.

## Before claiming done

19. **The clean gate:**
    ```sh
    cmake --build build --clean-first --target tests
    cmake --build build
    ctest --test-dir build
    ```
    All pass or the claim is FALSE. When current: `ninja: no work to do.`
20. **The live battery** (for ANY change touching src/main.cpp, src/tui/,
    third_party/nexus-tui/, or tool-result rendering): run the app
    under tmux against the fake server, drive the interaction, capture
    the pane, EYEBALL IT.
21. **Update the matching tests** — a fix without a pin will regress.
22. **Update contract comments** (AGENTS.md, the file's banner) when
    behavior changes.

## After

23. **Commit with a message that tells the story**: what was broken,
    what the root was, how it was verified.
24. **Push to origin** after each commit (the operator may be
    testing from the remote).
25. **Update the ledger** (.superpowers/sdd/ or .remember/remember.md)
    so the next session starts warm.
26. **Self-prompt the next iteration** if the loop should continue.
