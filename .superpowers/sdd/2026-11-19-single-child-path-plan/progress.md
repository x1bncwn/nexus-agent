# SDD ledger — plan: plans/2026-11-19-single-child-path-plan.md

Spec: plans/2026-11-19-single-child-path-design.md (approved by the operator 2026-11-19).
Executor: native (executing-plans) — the operator switched from subagent-driven to native
on 2026-11-19 (the subagent endpoint was failing).

## Workspace / isolation

- The operator's live app runs on the MAIN tree (/home/x1bncwn/claude/nexus-agent), and the
  build POST_BUILD-copies every plugin .so into <repo>/tools/lib — the files the running
  app has dlopen'd. Overwriting a mapped .so in place can SIGBUS the live app, so the
  implementation runs in an ISOLATED WORKTREE and the main tree's build is never touched.
- Ruling: the plan's "NO commits" constraint is superseded by the operator (2026-11-19:
  "if we use worktree we can commit", "commit* and merge back to master after live tests").
  Commits happen on the worktree's branch; the merge to master stays with the operator
  after the live test. — Cost if wrong: a commit that the operator wanted uncommitted; they
  can reset.
- Ruling: the BASELINE commit (the tree's pre-existing uncommitted Phase-4 work) is made in
  the main tree with the build current ("ninja: no work to do") + a green ctest, NOT with a
  clean-first rebuild — a rebuild would rewrite the live app's mapped plugin .so files.
  The plan's own commits get the full clean gate, in the worktree, where the build is
  isolated. — Cost if wrong: the baseline commit carries a stale-cache risk the clean gate
  would have ruled out; the worktree's clean gate re-verifies the same code anyway.

## Pre-flight scan (task pairs that share a file or an interface)

| Pair | Produces | Consumes | Finding |
|---|---|---|---|
| T1 -> T2 | ProjectedMessage{seedFormat,seedFacts,seedHasCheckpoint,seedDigest} | T2's requestShapeSummary reads them | Compatible; T2 lands after T1. No conflict. |
| T1 -> T4 | the seed event's payload `seed` object | T4's test (b) walks the child's events for it | Compatible. No conflict. |
| T1 <-> T3 | T1 edits the seed block inside prepChildSession | T3 inserts the system event ABOVE that block | No overlap — T3's insert goes before `if (!seed.text.empty())`. No conflict. |
| T2 <-> T5 | T2 deletes the old requestShapeSummary + the sync shape block; T5 deletes generate() (which CONTAINS that block) | — | T2's deletion is required to compile (the helper is gone); T5 subsumes it. No conflict. |
| T3 -> T4 | the child's first surface event = system/message | T4's test (b) asserts the seed event is ABSENT for an empty parent | Compatible. No conflict. |
| T4 <-> T5 | T4 adds setMemoryInjection to llama_client.h/.cpp | T5 deletes generate() from the same files | Different regions; T5 runs after T4. No conflict. |
| T4 <-> T5 (tests) | T4 adds four cases to test_subagent.cpp | T5 re-points the nudge case + drops the parity sync leg | Different functions. No conflict. |
| T5 (limiter) | estimateRequestTokens + kRateLimitOutputAllowance deleted | checkRateLimit stays | Ruling: checkRateLimit stays (the public limiter API; the async path records usage and handles 429s; a pre-flight sleep would stall the curl-multi loop). Only the estimate helper and its test go. |

Task self-consistency: each task's tests target the code the same task specifies; T2's new
header is dependency-light (session_fold.h is dependency-free by design, session_projection.h
adds only jsoncpp's ProjectedMessage) — the new test target needs jsoncpp only.

## Rulings (execution-time decisions)

- Task 4: run() drops its OWN depth gate; runParallel() owns it (the plan keeps only the
  context-store / active-session / non-empty-prompt checks in run()). The visible refusal
  text is identical either way ("Error: subagent delegation depth exceeded (max N)" after
  the plugin's prefix), and one gate means one code path. — Cost if wrong: none visible; the
  depth refusal text is unchanged.
- Task 4 (c): the contract is on the PLUGIN-VISIBLE text, not on `err` alone — the plugin
  composes "Error: " + err, so `err` must NOT itself start with "Error: " (run() strips one
  leading prefix from the wave's body). The plan's wording ("err carries exactly one
  leading Error: ") was wrong; corrected here and in the brief.
- Task 4 (c): the bare-engine-fault case needs the child's endpoint to fail. run() has no
  testApiUrl, so the test points the provider block's apiUrl at a fake server that answers
  HTTP 500 — the wave's failure body is then the bare "HTTP error ..." text, which the
  plugin prefixes exactly once.

Task 1: complete (commits 8f29603..045d303, tests: ./build/tests/test_session_projection -> PASS; the clean gate -> 49/49 passed)
  - RED: "no member named 'seedFormat' in 'nexus::ProjectedMessage'" (the API was missing ✓).
  - GREEN: the projection lifts payload["seed"] ✓; the seed event carries the descriptor ✓.
  - Ruling: the missing test_length_cut target (a pre-existing defect: the DEPENDS list named it, no add_executable defined it — the operator's stale build dir hid it; a fresh configure failed) was restored as its own commit ✓ — a tracked test file must run ✓. Cost if wrong: one extra dormant test now runs (it passes ✓).

Task 2: complete (commits 045d303..2defd7d, tests: ./build/tests/test_request_shape -> PASS; the clean gate -> 50/50 passed)
  - RED: "fatal error: 'core/request_shape.h' file not found" ✓.
  - GREEN: the header-only summary ✓; the old text-scraping helper is deleted ✓; the sync path's shape block is gone ✓; the async site passes the hoisted projection ✓.

Task 3: complete (commits 2defd7d..de0c621, tests: ./build/tests/test_subagent -> "subagent: all passed"; the clean gate -> 50/50 passed)
  - RED: "ev.type == \"system/message\"" failed for both children (the seed was first ✓).
  - GREEN: prepChildSession writes the system/message event before the seed ✓.

Task 4: complete (commits de0c621..f519aa2, tests: ./build/tests/test_subagent -> "subagent: all passed"; the clean gate -> 50/50 passed)
  - RED: exactly one failure — "sawSeed" (the seed was absent from the sequential child's request ✓ — the live defect ✓).
  - GREEN: run() delegates to runParallel (a wave of one ✓); the child's memory injection is off ✓; the Settled event carries the description ✓; the failure text keeps exactly one "Error: " ✓.
  - Ruling: run() drops its OWN depth gate — runParallel owns it ✓ (one gate, one path ✓; the refusal text is unchanged ✓). Cost if wrong: none visible; the text is identical.
  - Ruling: an engine fault's visible text loses the old "child engine failed: " prefix — the wave's body is the single contract now ✓ ("Error: HTTP error: 400" ✓). Cost if wrong: the model sees four fewer words on a failure; the failure is still clearly marked ✓.
  - Ruling: the bare-fault case uses a TEST-LOCAL HTTP-400 server ✓ (scripts/loadtest/* is off limits per the test file's own note ✓; a dead port would burn the engine's 10 transport retries with backoff ✓). Cost if wrong: none — the server answers one 4xx ✓.
