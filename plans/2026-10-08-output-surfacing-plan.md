# Output Surfacing Contracts — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Async completions surface their own result (settle notices carry the output tail inline; launches script the notification contract; subagent replies are bounded with spill + an empty-output guard).

**Architecture:** Registry-side notice formatting (JobRegistry owns the ring + spills — it builds the notice body); plugin-side launch-contract strings; runner-side reply bounding (head+tail + spill file + empty marker). No engine/actor changes.

**Tech Stack:** C++17, existing JobRegistry/plugin/runner surfaces. No new deps.

**Spec:** `plans/2026-10-08-output-surfacing-design.md` (operator-approved 2026-10-08).

## Global Constraints

- The settle notice's inline tail is the **last 2048 bytes** of the retained ring output; the spill path appears in-band **only when the stream overflowed** the live-retain cap (`"[output truncated; full output: <spill>]"` — the shell tool's exact marker shape).
- The launch contract text is fixed by the spec (verbatim in Task 2) and stated on TWO surfaces: the tool result string + the `background` param description in tools.json.
- Subagent reply bound: **64KiB, half head + half tail** (32KiB each); spill file under the process temp regime; marker `"[subagent reply truncated; full reply: <spill path>]"`; empty decoded reply → the exact line `(subagent returned no output)`.
- `job_output` is UNCHANGED (full-log tool; the notice makes it optional).
- Existing pins hold: no raw `{"messages"` in subagent results; the budgets line; the `Error:` classification.
- Doxygen-style doc comments on all new/edited interface docs.
- Clean gate before every commit: `rm -rf build && cmake -B build -G Ninja && cmake --build build --target tests && ctest --test-dir build` — all green or no commit. Gate chains use `&&` (never `;`) between gate and commit.

## Review Focus

Failure modes the spec implies but no happy path exercises — pinned to owning tasks:

1. **A job whose output exceeds the live-retain cap** (spill exists) settles with the truncated marker + a REAL spill path in the notice. Test in Task 1 (a >256KiB-output job).
2. **A job whose output exceeds 2048 but not the cap** — the notice tail is the last 2048, no spill marker (spill path cleared at settle). Test in Task 1.
3. **A subagent reply exactly at the 64KiB boundary** — not truncated (bound is `>`, not `>=`). Test in Task 3.
4. **A settled job whose notice fired while a waiter (job_output wait:true) observed the settle** — the existing `waiters == 0` guard keeps the notice SUPPRESSED (the wait delivered it); the tail must not double-fire. Test in Task 1 (regression pin of the dsh-parity guard).
5. **A failed/killed job** settles with status + detail + the same tail shape. Test in Task 1.

---

### Task 1: Settle notice carries the output tail inline

**Files:**
- Modify: `src/tools/job_registry.{h,cpp}`, `src/agent.cpp`
- Test: `tests/test_job_registry.cpp`

**Interfaces (produces — Task 4 docs reference; Agent consumes):**

```cpp
// job_registry.h — the sink's second parameter becomes the FULL notice
// body (status + tail + spill path), registry-formatted:
using SettleSink = std::function<void(const JobId&, const std::string& noticeBody)>;
// The registry's notice body (built in settle(), after trimRing + finishSpills):
//   "status: <Completed|Failed|Killed>[, <detail>]\n<last 2048 bytes of j.out>
//    [ preceded by "[output truncated; full output: <outSpillPath>]\n"
//      when !outSpillPath.empty() ]"
```

- Agent wrapper (agent.cpp:94-102): `"[background job " + id + " finished]\n" + noticeBody + "\nFull output (if truncated): the spill path above; use job_output to stream more."`
- [ ] **Step 1: Failing tests** (append to test_job_registry.cpp; the suite already constructs registries + captures sinks):
  1. Job with ~4KB output → sink body contains `"status: Completed"` + the LAST 2048 bytes verbatim + no `"output truncated"` marker.
  2. Job with >256KiB output (e.g. `seq 1 40000`) → body contains the marker + a spill path; the file exists.
  3. Killed job → `"status: Killed"` + tail present.
  4. Waiter-observed settle (existing wait:true test shape) → sink NOT invoked (regression pin).
- [ ] **Step 2: Run → FAIL** (current body is just `[status: X]` — the tail assertions fail).
- [ ] **Step 3: Implement** — settle() builds the body after trimRing (j.out is the settled ring ≤16KiB): tail = last min(2048, size) bytes; marker line first when `!j.outSpillPath.empty()`.
- [ ] **Step 4: Run → PASS.** **Step 5: Clean gate + commit** `jobs: settle notices carry the output tail inline (spill path in-band)`.

### Task 2: Launch contract text

**Files:**
- Modify: `src/tools/plugins/tool_shell.cpp:406-413`, `tools/tools.json`
- Test: `tests/test_tools.cpp` (the shell-plugin section)

**Interfaces:** none consumed; produces the fixed contract strings.

- [ ] **Step 1: Failing test** — the bg-launch result string asserts (verbatim from the spec):
  - contains `"you will be notified automatically when it completes"`;
  - contains `"Do NOT poll"`;
  - contains `"end your turn"`;
  - contains the job id.
- [ ] **Step 2: Run → FAIL** (old text: "read newer output with job_output, stop it with job_kill").
- [ ] **Step 3: Implement** — replace the ostringstream text (tool_shell.cpp:409-413) with the spec's verbatim block:
  ```
  Background job <id> started — you will be notified automatically
  when it completes; the notice will carry the output tail. Do NOT poll
  job_output while waiting. Briefly tell the operator what you launched
  and end your turn. (job_output for full logs mid-run; job_kill to stop.)
  ```
  And tools.json's `background` param description → `"true: run detached; the completion notice carries the output tail — do not poll; end your turn."`
- [ ] **Step 4: Run → PASS.** **Step 5: Clean gate + commit** `shell: bg-launch contract text + schema description (notification-promise)`.

### Task 3: Subagent reply bound + spill + empty guard

**Files:**
- Modify: `src/tools/subagent.cpp`
- Test: `tests/test_subagent.cpp`; harness: `scripts/loadtest/fake_sse_server.py` gains `MODE=bigreply` (~100KB envelope reply) and `MODE=emptyreply` (`{"messages":[{"message":""}],"tool_calls":[]}`)

**Interfaces (produces):**

```cpp
// subagent.cpp, file-scope helper (used by run() and runParallel's
// ok-body assembly):
/// Bound to 64KiB (32KiB head + 32KiB tail). When truncated, spill the
/// full reply to a temp file and insert the marker line; spillPath empty
/// on the no-truncation path. Empty input passes through unchanged (the
/// empty guard handles it at the call site).
static std::string boundedReplyWithSpill(const std::string& full,
                                         std::string* spillPathOut);
```

- Assembly change (both paths): decoded reply empty → append the exact line `(subagent returned no output)`; else `boundedReplyWithSpill(decoded, &spill)` with the marker in-band.
- [ ] **Step 1: Failing tests** (append; runner/harness pattern from the existing parallel suite):
  1. `bigreply` child (maxParallel 1, one child) → result body contains the 32KiB head fragment AND the 32KiB tail fragment, the marker `"subagent reply truncated; full reply:"`, and the spill file exists with the full text.
  2. `emptyreply` child → body contains `(subagent returned no output)`.
  3. Boundary: a reply at exactly 64KiB (65536 bytes, harness-served) → NOT truncated, no marker.
  4. Existing pins re-run green (no raw JSON; budgets line; decode).
- [ ] **Step 2: Run → FAIL.** **Step 3: Implement** (spill: temp-dir file `nexus-subagent-reply-<pid>-<seq>.txt`, written once; unlink responsibility: none — temp regime; document in the helper comment).
- [ ] **Step 4: Run → PASS.** **Step 5: Clean gate + commit** `subagent: 64KiB reply bound + spill + empty-output guard`.

### Task 4: Live pass + docs + finish

**Files:**
- Modify: `scripts/loadtest/fake_sse_server.py` (jobsnotice gains a >2KB-output job variant), `AGENTS.md`
- Live: tmux (tool-result rendering touched)

- [ ] **Step 1: Extend jobsnotice** — the bg job emits >2048 bytes; tmux capture shows the notice turn carrying the tail inline + the marker.
- [ ] **Step 2: AGENTS.md** — jobs section: the notice contract (tail inline, spill in-band, job_output optional); subagent section: the 64KiB bound + empty guard.
- [ ] **Step 3: Full clean gate + commit** `jobs/subagent: output-surfacing contracts live-verified + docs`.

## Post-plan notes

- The follow-up spec (recorded in the handoff): mid-turn settle delivery, timeout→auto-background, stall watchdog, background subagents, subagent navigator UI (+ the reasoning-persistence decision).
