# The execution record — plan: plans/2026-11-19-single-child-path-plan.md

<!-- The durable copy of the SDD ledger. The scratch workspace
     (.superpowers/sdd/2026-11-19-single-child-path-plan/) is deleted once the
     final review is clean; this file keeps the rulings, the RED/GREEN evidence
     and the live proof in the repo (the durable-markdown convention). -->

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
  HTTP 400 — the wave's failure body is then the bare "HTTP error ..." text, which the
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

Task 5: complete (commits f519aa2..cc7ed65, tests: ./build/tests/test_subagent + test_session_projection + test_request_shape + test_context_compaction -> PASS; the clean gate -> 49/49 passed)
  - The nudge coverage rides the async engine ✓ (it passed on the re-point ✓ — the async path already had the nudge recovery ✓; the server's nudge round now streams the native tool call ✓).
  - The sync engine (~1170 lines) is deleted ✓; the build named no orphan helper ✓.
  - The rate-limit pre-flight (estimateRequestTokens + kRateLimitOutputAllowance + its test) is deleted ✓; the limiter stays as bookkeeping ✓.

Task 6: complete (the clean gate -> 49/49 passed; the LIVE proof ✓)
  - The live run: the worktree's binary against the live NIM endpoint ✓ (a
    config.json copy ✓ — gitignored ✓ — and a CONSISTENT DB SNAPSHOT of the
    live store ✓ (sqlite3 .backup ✓ — 29 records ✓ — the production DB was
    only READ ✓)).
  - THE EVIDENCE:
    * the child's shape line ✓:
      "[request-shape] req=2 session=live-seedcheck-sub-1 msgs=3
       roles=[system,user,user] seed=nexus-seed-v1 facts=3
       digest=4c8c31457430 memory=none" ✓ — the seed rides ✓ — the memory
       block does NOT ✓ (the child gets the seed only ✓);
    * the dumped child request ✓ (req-2-1.json ✓): role=system ✓,
      role=user "[seed nexus-seed-v1 — the parent's durable context] ## The
      parent's durable facts - The cpp-tui library is vendored ..." ✓,
      role=user = the task ✓, tools=11 ✓ (the child kept its tools ✓);
    * the child's typed log ✓: seq 0 = system/message ✓ (the node-0
      invariant ✓), seq 1 = the seed's user/message ✓ (with the structured
      descriptor ✓: "seed":{"checkpoint":false,"digest":"4c8c...","facts":3} ✓);
    * the child answered ✓: "The cpp-tui TUI framework is vendored at
      third_party/nexus-tui/" ✓ and the parent relayed it ✓ — the wave's
      result shape ✓ ("Subagent 'seed-check' completed. seed-check · 2346 tok
      in / 92 tok out" ✓).
  - The live app is left running for the operator ✓ (tmux socket "nexuswt",
    session "live" ✓ — the worktree's own binary + its own DB snapshot ✓).

## FINAL REVIEW (the whole branch: 8f29603..765650b)

Reviewer: a fresh `general` subagent (the strongest available model ✓ —
nvidia/nvidia/nemotron-3.5-super-vl-120b-a12b ✓), read-only ✓, against the
review package `(the review package — scratch, deleted with the workspace)`
(151,967 bytes ✓ — 7 commits ✓) + the plan ✓ + the spec ✓ + the Review Focus
✓ + these Rulings ✓.

Verdict: **Ready to merge: YES** ✓ — Critical: NONE ✓ — Important: NONE ✓
— Minor: 2 ✓ (both handled below ✓).

### Minor 1 — the memoryInjection_ flag's thread contract (FIXED ✓)

- Finding: `memoryInjection_` is a plain `bool` on a public setter ✓ with no
  stated thread constraint ✓ (the header's doc said "set before the turn
  begins" ✓ — it did not pin the THREAD ✓).
- Verified: the write is `subagent.cpp:507` (beginChild ✓ — the worker ✓);
  the read is `llama_client.cpp:3537` (the request build ✓ — the worker's
  dispatch loop ✓). Same thread ✓ — no race ✓.
- FIX: the setter's and the member's doc now state the contract ✓ (the
  repo's convention ✓ — "most public methods carry a contract comment
  (thread-safety, ownership, units)" ✓): worker-thread-only ✓, written
  before the turn ✓, read once per request build ✓, no synchronization
  needed ✓, and NOT atomic ✓ (make it atomic if another writer appears ✓).
- Cost: a comment only ✓ — no behavior change ✓ — no test needed ✓.

### Minor 2 — the "lost" child-session log line (DEFERRED ✓ — the premise is wrong ✓)

- Finding: "the old run() logged `[subagent] child session <id> (depth N,
  seeded M rows, model '...')` ✓ and the delegated run() no longer emits
  this log ✓, and runParallel has no equivalent child-session/seeded log
  line ✓."
- VERIFIED AND CORRECTED: the log line was NOT lost ✓ — it lives in
  `prepChildSession` ✓ (subagent.cpp:228 ✓), which EVERY dispatch calls ✓
  (the sequential ✓ via the delegated wave ✓, the parallel ✓, the
  background ✓). It carries MORE than the old line ✓: the session id ✓,
  the dispatch tag ✓ ("run" ✓ / "parallel" ✓ / "bg" ✓ — the origin ✓),
  the depth ✓, the seed's record count ✓, and the digest's head ✓.
- The ONE field genuinely not in that line is the model ✓ — and the child's
  model is recorded STRUCTURALLY ✓ in the child's typed log's
  `request/header` event ✓ (the live run ✓:
  `{"config":"minimaxai/minimax-m3.1-flash|0|1.000000",...}` ✓) — a
  better home for it than a log line ✓ (the durable record ✓).
- The model OVERRIDE still reaches the child ✓ — verified:
  `beginChild` applies `applySubagentModelOverride(cfg, req.model)` ✓
  (subagent.cpp:496 ✓) — the delegated path passes the override through
  `ChildRequest.model` ✓ (subagent.cpp:424 ✓).
- Ruling: DEFERRED ✓ (the diagnostic is preserved ✓ — the only delta is
  the model's home ✓ — which is now a durable structured field ✓). Cost if
  wrong: an operator grepping the INFO log for the child's model finds it
  in the child's `request/header` event instead ✓ — one extra hop ✓.

### The reviewer's "declined to judge" lines — the executor's rulings ✓

1. **The background child's memory injection** — VERIFIED by the executor ✓:
   the background path builds its client through `beginChild` ✓
   (subagent.cpp:782 ✓ — the same call the parallel path makes ✓ at :599 ✓),
   so it inherits `setMemoryInjection(false)` ✓ (subagent.cpp:507 ✓). The
   background child gets the seed only ✓ — no finding ✓.
2. **`childOutcomeOk`'s prefix set's inconsistent punctuation** ("Error: "
   with a colon-space ✓, "CURL error" ✓ / "HTTP error" ✓ without) —
   ACCEPTED as pre-existing and harmless ✓ (no legitimate model reply
   begins with those two strings ✓; the failure classification is the
   point ✓, not the punctuation ✓). Deferred ✓ (a cosmetic change to a
   failure classifier ✓ — a regression risk for no user-visible gain ✓).
3. **The child-session log line** — see Minor 2 ✓ (the premise was wrong ✓;
   the diagnostic is preserved ✓).
4. **The P3 same-round subagent grouping** (`setSubagentRunner` ✓ / the
   union pump ✓) — orthogonal ✓ and unmodified by this branch ✓; it rides
   `runParallel` ✓, the path this branch unified ✓ — so it inherits the
   unification ✓ automatically ✓. No finding ✓.

### Final

Final: minor (deferred) — 1 minor FIXED ✓ (the doc contract ✓), 1 minor
DEFERRED ✓ (the log line ✓ — the premise was wrong ✓), 0 critical ✓,
0 important ✓. The branch is clean ✓ — the operator's merge step ✓.

## FOLLOW-UP — the lane's live body is the main's body (the 1:1 parity fix, 2026-11-19)

The operator's report: "child render same as fucking parent, parent has no
[earlier text hidden]". The lane's live body carried a
"…[earlier text hidden]" marker ✓ — the parent NEVER does ✓.

### Root cause (traced, not guessed)

- `nexus::laneLiveWindow` (src/tui/transcript_layout.h) windowed the lane's
  live body to the last 60 lines / 16 KiB ✓ and prefixed the cut with the
  marker ✓.
- The window was REMOVED for parity by the child-lane plan's Task 3 ✓
  ("the lane renders the FULL body ✓ — the tail was the lane's divergence ✓")
  and RE-ADDED by its Task 6 optimization phase ✓ ("the window is in the
  DATA ✓, so the main's and the lane's rendering stay ONE code path ✓").
- The premise was wrong ✓: ONE renderer, MANY targets means the same INPUT ✓ —
  a window on the INPUT is a DIFFERENT input ✓ → a different OUTPUT ✓ → the
  lane is NOT 1:1 with the main ✓.
- Second defect: the shared painter's amortization cache is keyed on a byte
  OFFSET into the body ✓ and assumes APPEND-ONLY growth ✓ ("a SHRINK is the
  non-append signature" ✓). The window's cut point MOVES ✓ → the body
  FREEZES (nothing re-renders ✓) or GARBLES (the delta is taken from a
  shifted string ✓) once the cut engages ✓.
- Third: the window broke the envelope-shape hygiene check ✓ — a windowed
  tail can start mid-envelope ✓ and let a raw envelope through ✓
  (src/tui/child_lane_text.h ✓).

### Ruling

- The window is DELETED ✓ — the lane hands the painter the FULL buffers ✓
  (a REFERENCE ✓, not a copy ✓ — the copy would be O(n) per delta ✓ — the
  O(n²) the window avoided ✓). The amortization is the PAINTER's job ✓ (the
  lane's target carries its own cache ✓) → the full body costs O(new bytes)
  per delta ✓ — exactly like the main's ✓.
- The lane's live reasoning body and its live reply body BOTH go through the
  seam ✓ (`nexus::laneLiveBody` ✓ — the parity contract ✓, pinned by a unit
  test ✓).

### TDD evidence

- RED ✓: `nexus::laneLiveBody` did not exist ✓ → 4 compile errors ✓ ("no
  member named 'laneLiveBody' in namespace 'nexus'" ✓).
- GREEN ✓: tests/test_transcript_layout.cpp section 6 now pins the contract
  ✓ — the FULL buffer passes through untouched ✓, no marker ✓, append-only ✓.

### The live before/after proof (the fake server's `sublanenative` mode ✓)

The rig: scripts/loadtest/fake_sse_server.py's new `sublanenative` mode ✓
(native transport ✓ — config.native.json ✓ — so the child's reply is PROSE ✓
and the lane's live row shows it ✓; the child's reply is 120 short lines ✓
→ over the window's 60-line cap ✓).

- BEFORE (the windowed build ✓): the lane's live body starts with
  `● …[earlier text hidden]` ✓ and line 000 is CUT ✓ (capture:
  /tmp/opencode/parity-BEFORE-proof.txt ✓).
- AFTER (the fix ✓): 120 captures over the live stream ✓ — the marker NEVER
  appears ✓; the body's head is `Child parity line 000: full body, no cut` ✓
  and its tail is `CHILD-PARITY-TAIL-END` ✓ (capture:
  /tmp/opencode/parity-AFTER-proof.txt ✓).
- The same rig surfaced the SECOND bundle's scroll defect ✓: the lane's
  PageUp does not move the view ✓ — `scrollBy` clamps against the MAIN's
  `content_height` ✓ (not the lane's ✓) → the lane's offset is clamped to 0 ✓.
  That is one of the operator's reported bugs ✓ (the bundle ✓).

## The 2026-11-20 audit fixes (the live run's defects)

The live 2026-11-19 run (nexus-agent-1795143255.log, 9982 lines) plus the
verification findings (plans/2026-11-19-verification-findings.md) named
eight defects. All are fixed on this branch; the tests are GREEN in
`build-fix/` (49/49) while the operator's live `build/` app runs (its
mapped plugin .so files must not be rewritten under it).

### Compaction correctness

- **The span never splits a tool pair** (`context_compaction.h`): the
  selector takes the projection's per-node ROLES (aligned by seq — never by
  array position, since the projection skips non-object payloads) and
  applies two boundary rules: the tail starts at a user message when one
  is reachable, and the tail never starts on a tool result whose assistant
  is in the span. A cut that would empty the span is refused (empty span)
  — a deferred compaction beats an incoherent shape. RED pinned by
  `test_span_never_splits_a_tool_pair` (3 shapes: user-reachable,
  no-user, pathological).
- **The minimum-summarize economy rule is shared** (`kMinSummarizeTokens`
  + `summarizeWorthwhile`): the surface path used to pay a blocking
  summarizer round-trip for ANY overflow; `/compact` still forces it. RED
  pinned by `test_summarize_worthwhile`.
- **The compacted shape must fit under the ceiling**:
  `compactedShapeFits` (dead since it was written) is now the production
  fitness gate — the SHIPPED replacement (summary + checkpoint framing) +
  the verbatim tail must fit, else the pass refuses and the previous shape
  ships.
- **The gauge's calibration basis is the WHOLE shape** (both sides): the
  denominator is the raw whole-shape estimate (`rawTotal`), not the
  shadowed span; the numerator is the shipped new shape (framed
  replacement + role overhead + tail). The old factor was whole/span and
  inflated the gauge by the span's share.
- The `prev` summary being empty is CORRECT on the surface path: the prior
  checkpoint node is inside the span and gets consolidated by the
  summarizer (no code change; recorded so it is not "fixed" later).

### The 429/5xx retry budget

The async engine has no retry driver above it: once the pool parked on
`backoffFor429` it retried FOREVER — the live log shows ONE child request
retrying the same reqId for 93 minutes (19 retryable responses) while the
parent's turn waited. `http_retry.h` now owns the limits
(`kAsyncRetryBudget = 300s`, `kAsyncRetryAttempts = 16`,
`asyncRetryBudgetExhausted`); the clock starts at the FIRST retryable
response (build time is not the provider's fault), a 200 resets the storm
(the budget bounds continuous effort, not request lifetime), a Retry-After
wait is clamped so it cannot sleep past the deadline, and exhaustion ships
an honest error envelope. RED pinned by `test_async_retry_budget`.

### Diagnostics + hygiene

- **The 429 diagnostic's body is per-attempt**: `responseBody` is cleared
  for BOTH attempt branches (the streaming branch never writes it, so a
  stale success body from an earlier non-stream attempt was printed as if
  it were the 429 payload).
- **A bare transport fault is prefixed exactly once**: test (c3) points a
  child at an unsupported URL scheme (a NON-transient curl result → the
  engine's honest envelope immediately, no 10-attempt backoff) and asserts
  `Error: CURL error …` carries one prefix.
- **Dead code removed**: the one-arg `requestShapeSummary` TU-local
  declaration (the header-only two-arg shape is the only one) and
  `LLMRateLimiter::checkRateLimit` + its `tryConsume*` helpers +
  `totalRequests_` (the limiter is BOOKKEEPING per Task 5's ruling; the
  rotator/retry driver own enforcement). The class banner now says so.

### Evidence + gate status

- `build-fix` configure (Ninja) → `cmake --build build-fix --target tests
  nexus-agent` → `ctest --test-dir build-fix` → **49/49 passed** (the
  second run after the final edits; the first run also pinned the RED
  failures before the API existed).
- The CANONICAL gate ran once the operator closed the live app:
  `cmake --build build --clean-first --target tests && cmake --build
  build && ctest --test-dir build` → **49/49 passed**. Committed as
  `e8b11fb` (the live proof of the retry budget: 16 × 429 then the honest
  TUI row — /tmp/opencode/retry-live/PROOF.txt).

### The live proof (the retry budget, 2026-11-20 11:08)

Rig: `MODE=429 PORT=8088` fake server (Retry-After: 1s) + `build-fix/nexus-agent`
with a temp config (/tmp/opencode/retry-live/config.json — its OWN db + catalog
copy; the production DB was never touched). One prompt.

- 16 `[async-http] retryable … retry_after=1s` lines, one per second, same reqId,
  every `body[0..300]=(empty)` — the per-attempt body clear works (the old
  diagnostic printed a stale success body here).
- Then `[async-http] retry budget exhausted (attempts=16 over 15s)` and the TUI
  row `● Error: the provider kept answering 429/5xx past the retry budget
  (16 attempts over 15s); the request was abandoned — try again in a moment`.
- The previous behavior was the live child's 93-minute endless retry (19
  responses) — the budget ends it at the attempt backstop / wall clock.
- Capture: /tmp/opencode/retry-live/PROOF.txt.

**Harness defect found by the rig** (`scripts/loadtest/fake_sse_server.py`):
the `MODE=429` branch replied WITHOUT draining the request body, so the next
keep-alive request on that socket was parsed with the previous body prefixed
and the server itself returned "Bad request syntax" (HTTP 400) — the app
correctly hard-bailed on it. The branch now drains Content-Length before the
429 reply. This is a harness bug, not an app bug (the log's 400 body was the
server's own HTML error page).
