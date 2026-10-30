# Plan C — Resume replay: transcript_events record + replay

Operator-ruled scope (2026-10-21): FULL-fidelity replay — thinking bodies
included, capped. Old sessions (pre-table) get coarse reconstruction from
conversation_history + one honest info row. This file is the design; the
2026-10-19 plan A/B are DONE (A.5 E2E green, A.3 length-cut Info row green
under 24/24, B wheel-unpin E2E green).

## Goal

`--resume` and `/sessions` switch currently land on a transcript that shows
ONLY the engine rows (the coarse reconstruction path, main.cpp
session-restore). The live transcript — tool rows with previews, you-rows
with band styling, info/error rows, thinking blocks — is gone because it
lives only in the UI's mbuf_ parts, which are wiped per session load.
Plan C records what the painters consume at the paint funnels and replays
it through the SAME painters on resume.

## The data flow (record side)

Three funnels cover everything the transcript shows:

1. **appendLine(who, text)** (main.cpp ~953) — you / agent / ·cmd / ·help /
   ·info / !error rows. who+text is the whole payload.
2. **renderToolEvent(ev)** (main.cpp ~1725) — ToolCallStart (toolName +
   argPreview marquee) and ToolCallEnd (toolName, resultPreview,
   resultBytes, resultMoreLines, isError).
3. **Thinking settle** — collapseThinking() parks the live reasoning block
   into the transcript with a settled header (∴ ± Thought: title · dur).
   Record at settle: title + body (full, capped).

Everything else the transcript shows is transient (spinner state, live
cursor, pickers) and is NOT recorded.

## Schema

    transcript_events (
      session_id TEXT NOT NULL,
      seq        INTEGER NOT NULL,   -- 0,1,2,... strictly chronological
      kind       TEXT NOT NULL,     -- see kinds below
      payload    TEXT NOT NULL,     -- JSON object, kind-specific fields
      ts         INTEGER NOT NULL   -- epoch ms (ordering audit only)
    )
    PRIMARY KEY (session_id, seq)

Kinds + payload fields:
- "line"          : who, text
- "tool_start"    : name, arg        (arg = the marquee preview string)
- "tool_end"      : name, preview, bytes, more_lines, is_error
- "thought_settled": title, body    (body capped at kThoughtBodyCap)

Total row count per session is bounded by what the transcript actually
showed — no prompt-payload duplication (payloads hold PREVIEWS, never full
tool results; the live result body is click-to-expand, rebuilt from
conversation_history on coarse replay only).

## Writer (ContextManager)

- `recordTranscriptEvent(sessionId, kind, jsonPayloadString)` — appends with
  seq = (SELECT MAX(seq)+1 for session) inside the same dbMutex_ transaction;
  ts = now ms.
- `getTranscriptEvents(sessionId)` — ordered by seq.
- `eraseSession` gains a fourth DELETE for transcript_events (cascade).
- Recorded from the UI thread (paint funnels) via a ContextManager* the UI
  already constructs for /sessions; the Worker-thread rule does not apply —
  sqlite handle is mutex-guarded. UI thread only; no cross-thread marshal
  needed since all paint funnels run on app.post (UI thread).

Sequencing guard: record AFTER the paint mutation succeeded (appendLine/
renderToolEvent already ran), so a crashed write never leaves a recorded
event with no painted twin (replay would show a ghost row).

## Replay

On `--resume` / `startWithSession` / `/sessions` pick (the existing
session-restore sites in main.cpp): after mbuf_ parts are cleared and the
coarse history rows are painted, stream the session's transcript_events
through the SAME painters (appendLine / renderToolEvent-like synth /
thought-settle synth), skipping the DB write (a replay must not re-record
itself).

For old sessions with no events: the existing coarse reconstruction stays
(what main.cpp does today) + one info row:
"[replay: session predates transcript events — showing engine rows only]".

Bounded replay: cap events at 5000 per session load (pathological guard).

## Thought body cap

kThoughtBodyCap = 64 KiB (matches the subagent result bound; thinking
bodies are large by nature and the cap is the same class of bound).

## Tests

1. Pure-logic round-trip: record line/tool_start/tool_end/thought_settled
   for a session, read back, assert field-for-field + ordering. Cover:
   seq gap-free, eraseSession cascades, cap on replay, and the pre-table
   (empty events) path.
   File: tests/test_transcript_events.cpp (+ CMake wiring, pattern of
   test_context_manager).
2. Live: boot against fake server MODE=tool, one turn, quit, re-boot with
   --resume, capture pane: tool rows + you-rows + reply row must be back
   where they painted. Manual harness script scripts/loadtest/e2e_resume.sh
   (NOT ctest).

## Order

1. ContextManager table + API + test (pure logic, no UI).
2. main.cpp record hooks at the three funnels.
3. main.cpp replay path on session restore.
4. Live E2E script + gate.
