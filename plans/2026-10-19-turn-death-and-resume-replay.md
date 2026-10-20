# 2026-10-19 — Turn death, wheel unpin, resume replay

Evidence log: `nexus-agent-1792443456.log` (16:57:36). Also: THIS platform
mangles oversized tool-call batches (three calls rejected with "missing
required parameter" despite params present) — keep tool calls small.

## A. Premature turn ends — root cause (pinned)

NOT steer/interrupt: zero cancel lines at death moments; operator steers
(16:59:43, 17:45:24) were consumed properly mid-turn.

Killer: GLM-5.3@NIM leaks the MANUAL envelope (`{"messages":[],
"tool_calls":[…]}`) as prose even in native mode. Recovery depends on shape:

- Complete leak → salvage/nudge recovers (survived: 17:04:03, 17:07:31,
  17:48:34; 17:48:30 repair even executed the calls).
- TRUNCATED leak → `looksLikeToolCallEnvelope` misses it → `nativeFinal`
  (llama_client.cpp ~4405) accepts raw envelope JSON as the final reply →
  turn CLOSES, tool calls never run. Deaths: 17:08:16 (len=336, 2 calls),
  17:42:48 (len=258, ends mid-token, 2 calls).

Aggravators: finish_reason not logged (length-cut suspected); bodies grew
176K→283K chars; envelope JSON may persist as prose via
`proseAsEnvelope` + `extractReadableAssistantText` (history re-teaches the
habit — verify).

### Steps

1. Pin: read `looksLikeToolCallEnvelope`, `repairUnescapedArguments`,
   `isValidEnvelope`, manual machinery after nativeFinal (~4430–4600);
   confirm no second `[rr]` acceptance site; nudge budget scope.
2. Fix: PREFIX-based envelope guard (starts `{\"messages\"` + contains
   `\"tool_calls\"`). Envelope-shaped prose in native mode is NEVER final:
   repair-and-execute if salvageable (truncation-tolerant), else honest
   error row. Never silent turn close.
3. Surface truncation: log finish_reason + completion tokens; length →
   Error row ("output cut by max_tokens — raise inference.max_tokens").
4. History hygiene: stop persisting unparseable envelope strings as prose.
5. Tests: truncated-envelope prefix guard; truncation-tolerant salvage;
   never-accept-as-final. E2E: fake server MODE=nativemix envelope-leak →
   recovery, not death.

Gate: clean build + full ctest; live fake-server tmux pass.

## B. Wheel unpin after turn close

Root cause (pinned): wheel falls through to vendored
`ScrollableVertical::on_event` (main.cpp:461) which never touches
`followTail`; the only wheel-side breaker is the position re-derivation in
`paintLiveBlocks` (1845) — delta-driven, dead after BusyChanged "0". Keys
work via `scrollBy` (2820).

Fix: `TailScroll::on_event` — wheel = manual scroll: fire
`on_manual_scroll()` after base adjusts, clamp by `tailOffset()`; wheel-down
within 1 row of tail → `on_rearm()`.

Verify: tmux — wheel up after turn close stays unpinned; wheel to bottom
re-arms.

## C. Resume replay (operator-ruled: full fidelity)

1. Store: `transcript_events(session_id, seq, kind, payload, ts)` via
   ContextManager; record what painters consume: you-rows, final replies,
   tool starts {name,argPreview}, tool ends {resultPreview,bytes,moreLines,
   isError}, settled thoughts, info/error rows. eraseSession cascades.
2. Write at paint funnels (appendLine/renderToolEvent/reply settle).
3. Replay on --resume + /sessions switch: clear mbuf_+live state, stream
   through SAME painters. Old sessions: coarse reconstruction from
   conversation_history + honest info row.
4. Tests: record/replay round-trip; live resume under MODE=tool.

Open ruling: thinking bodies — full (capped, recommended) vs headers only.

## Order

A → B → C. Each: own clean gate + commit. No commits without operator OK.
