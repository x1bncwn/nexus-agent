# Plan C steps — resume replay execution (per writing-plans skill)

Spec/design: plans/2026-10-21-plan-c-resume-replay.md (operator-ruled:
FULL fidelity, thinking bodies capped 64 KiB; pre-table sessions get
coarse reconstruction + one honest info row).
Standing rule: NO commits/pushes without explicit operator approval.

## Step 1 — ContextManager table + API + pin (DONE 2026-10-21)

- What: transcript_events DDL (session_id, seq, kind, payload JSON
  object, ts ms; PK (session_id, seq)); recordTranscriptEvent (seq =
  MAX+1 under dbMutex_); getTranscriptEvents (ORDER BY seq ASC);
  eraseSession cascades a 4th DELETE.
- Files: src/core/context_manager.{h,cpp}
- Verify: tests/test_transcript_events.cpp — round-trip all four kinds,
  seq ordering, cascade, persistence across reopen. BUILT + PASSED.
  Wired in tests/CMakeLists.txt (executable + aggregate `tests`).
- Commit draft (pending operator approval): "plan C 1/4:
  transcript_events table + record/get API, erase cascade, pin test"

## Step 2 — Record hooks at the three paint funnels

- What: main.cpp gains a recorder: one ContextManager on cfg.dbPath
  (UI-thread use; sqlite handle is mutex-guarded) + a `replaying` flag.
  Hook sites, each recording AFTER the paint mutation succeeded:
  - appendLine(who, text) → kind "line", payload {who, text}
  - renderToolEvent: Start → "tool_start" {name, arg-marquee};
    End → "tool_end" {name, preview, bytes, more_lines, is_error}
  - collapseThinking() → "thought_settled" {title, body capped 64 KiB}
  Payloads built with jsoncpp; recording is best-effort (a failed
  write must never break the paint).
- Files: src/main.cpp only.
- Verify: build green; boot against fake server MODE=tool, one turn,
  then inspect the loadtest DB: rows present for line/tool_start/
  tool_end in order. No new unit test (pure glue over Step 1's pinned
  API).
- Commit draft: "plan C 2/4: record transcript events at the paint
  funnels (appendLine / renderToolEvent / thinking settle)"

## Step 3 — Replay on session restore

- What: the existing restore path (startWithSession/--resume and the
  /sessions pick) gains: clear the live part registry + live state;
  stream getTranscriptEvents (cap 5000) through the SAME painters with
  `replaying` = true (a replay must not re-record itself); parse
  failures on individual payloads are SKIPPED (a corrupt row never
  breaks a resume). Empty event list → keep today's coarse
  reconstruction from conversation_history + info row "replay: session
  predates transcript events — showing engine rows only".
- Files: src/main.cpp (restore site + replay loop);
  src/tui/transcript_buffer.h ONLY IF a clear() helper is needed.
- Verify: unit — extend test_transcript_events.cpp if a pure
  payload-encode/decode helper is extracted (it should be: encode in
  main.cpp, decode shared); live — MODE=tool two turns, quit, --resume,
  pane shows tool rows + you-rows + replies.
- Commit draft: "plan C 3/4: replay transcript events through the same
  painters on resume/session switch; coarse fallback + honest info row"

## Step 4 — Live E2E battery + clean gate

- What: scripts/loadtest/e2e_resume.sh — boot MODE=tool, prompt,
  capture pane, quit; re-boot with --resume, capture; script greps the
  captures for the tool row / you-row / reply markers and prints
  PASS/FAIL lines. Manual harness, NOT ctest.
- Verify: clean gate: cmake --build build --clean-first --target
  tests && cmake --build build && ctest --test-dir build (all green,
  now 25 suites); e2e_resume.sh output eyeballed.
- Commit draft: "plan C 4/4: e2e_resume.sh live battery (record →
  quit → --resume → assert rows back)"

## Order

2 → 3 → 4. Each step: build + its verify before moving on. No step
lands in git without the operator saying commit.
