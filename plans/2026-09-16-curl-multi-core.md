# curl-multi async core — design (2026-09-16)

Status: M1 IMPLEMENTED 2026-09-17 (build + 10/10 ctest green). The agent worker loop IS the curl-multi
dispatch loop: `Agent::run()` now calls `processAsyncBatch(inferenceTid_,
running_, kMaxInflight=1, ctrlSink, turnSink)` directly — no adapter, no
second loop. `PromptRequest` gained `Kind::{Prompt,Control}`; all worker
traffic (fetchModels/init/compact verbs) flows as Control-kind messages
handled inline by `Agent::onControlPayload`. `AgentInboxMsg` is DEPRECATED
(agent_inbox.h header kept for tests/QA archeology only). BusyChanged now
comes exclusively from turn admission/drain edges (turnSink) — the
hand-emitted busy=1/0 pairs, including Fix E's InitProject pairing, are gone
by construction. `/init` is now a normal prompt turn (init.md text enqueued
as Kind::Prompt); `/compact` runs the planner + `compactedHistorySummary`
inline on the dispatch thread. The sync `generate()` tool-loop is gone from
the interactive path; `generateRaw` remains for one-shots (compaction
summary). Remaining for M1 sign-off: manual smoke with real provider,
robustness-parity review (M2: nudge retries, envelope synth fallback, rate
limiter, 429 rotation — verify each exists in the async path), then delete
any dead sync-path remnants. M3 (subagent turn lanes) unchanged — future.
References: qt-irc-test spec
`docs/superpowers/specs/2026-08-07-async-prompts-via-libcurl-multi.md`
(already mirrored into our llama_client), kimi-code `agent-core-v2`
(machine.ts/turn.ts + loopService), claudex (query.ts + services/api/*).

## Why this exists

nexus-agent today runs TWO loops for the same job:

- `generate()` — sync-blocking per turn (tool loop + SSE + retries inline),
  owns the interactive path.
- `processAsyncBatch()` / `stepInflight` — the curl-multi engine, ported
  from qt-irc-test per its spec, fully built & tested in isolation, but
  nothing interactive calls it.

The duplication means every behavioral fix (steer drain, compaction,
context window) lands twice or regresses in the path nobody uses. And
subagents (planned) need real concurrency: one curl_multi driving several
in-flight turns — qt-irc-test proved the engine shape; claudex/kimi-code
prove it is what real coding agents do (claudex forks child `query()`
generators per subagent; kimi spawns per-turn actors on its loop).

## Decision frame

- **ONE engine.** The curl-multi state machine becomes the only way a user
  prompt flows. Sync `generate()` DIES for interactive turns (stays for
  one-shots: /compact, /init, and compaction summary calls — they have no
  mailbox semantics and do not overlap a live turn because the mailbox
  lane serializes them against it).
- **N=1 interactive lane.** kMaxInflight=1 at first — a coding agent's UI
  is single-turn; the cap field stays because subagents will raise it per
  parent-turn scope, not globally.
- **The agent worker mailbox is the loop's mailbox.** No adapter threads,
  no shim turns. `processAsyncBatch(inferenceTid_, running_)` becomes what
  `Agent::run()` drives — same skeletal shape as qt-irc-test's
  `MurphyBot::processPrompts` trampoline.
- **Named phases, not callback soup** (kimi turn.ts mapping):
  `BuildingBody → InflightHTTP → ParsingReply → ToolCallPending →
  NudgePending → AwaitingRetryBackoff → Done`. This is already the shape of
  `InflightRequest` + `stepInflight`; we complete it rather than invent.

## What the live path must gain on top of today's stepInflight

1. **Mailbox kinds.** `PromptRequest` carries {Prompt, InitProject,
   CompactNow, FetchModels} kinds so ALL worker traffic flows down the one
   ordered mailbox. Non-turn kinds are handled by the dispatch loop as
   in-line control steps (FetchModels → GET /models → ModelsFetched emit;
   CompactNow → synchronous summary turn that does NOT enter multi as HTTP
   — it calls generateRaw through the same per-request rotator).
2. **Steer.** In ToolCallPending (after the tool batch's results are
   folded, before the next attempt builds) AND in ParsingReply on the
   final-envelope edge (the turn-close drain we added 2026-09-16 for the
   sync path), drain steerQueue_ into `messages` — user-role rows
   appended after tool results — and PERSIST the rows (ContextManager
   addMessage, same as sync path).
3. **Token + UI sinks snapshot per turn.** streamSink_/toolEventSink_/
   infoSink_ snapshots already exist per-request via cfgSnap — verified
   wiring in stepInflight for ToolCallStart/End emission (currently the
   async path routes tool output via ircEmit-style text; convert to the
   structured ToolEvent the redesign uses).
4. **Cancel.** Esc → today: progress-callback abort on the in-flight easy.
   In multi: same flag; progress abort works identically per-handle;
   partial tool batch needs synthetic results? NO — kimi models this
   (synthetic tool_results with 'Interrupted by user'), we SHOULD NOT send
   them: our envelope protocol can just end the turn (context is
   checkpointed by the DB rows, resume works).
5. **Busy/accounting pairing.** Turn boundaries (admission → Done)
   emit BusyChanged exactly once each; the InitProject busy-leak class of
   bugs dies with the state machine (Done path always emits).
6. **DB ordering.** Rows persist at emit points (step completion), which
   for N=1 equals submission order by construction. getHistory SELECT
   ORDER BY id stays correct.

## Milestones

- M1: redesign PromptRequest (kind + flags), Agent::run body = thin
  dispatch into processAsyncBatch; stepInflight learns steer drains,
  compaction/Info wiring parity, ToolEvent emission; N=1; compile+run
  manual smoke with real provider; delete the sync tool-loop
  (keep generateRaw for compact).
- M2: robustness parity review vs the sync path (nudge retries, envelope
  synth fallback, rate limiter, 429 rotation) — one behavior, one place.
- M3: subagent kind: turn lanes. UI lanes by turn-id prefix; kMaxInflight
  config knob. (Future, own doc.)
- M4 (operator note 2026-09-17, potential design improvement): event-driven
  dispatch instead of timers — libev + `curl_multi_socket_action` (the
  qt-irc-test "Tier B" spec direction that the async spec deliberately
  deferred). Kills the 50ms multi-poll and the flush-timer cadence entirely:
  socket fds + a timerfd for backoffs drive the loop; the UI flush becomes
  delta-driven off the same event base. Do NOT adopt libev's thread
  multiplication (that's why Tier B was rejected); embed ONE loop on the
  existing inference thread.

## Anti-goals (learned the hard way today)

- No "engine adapter" that wraps the multi loop in a fake generate() —
  that is the hack that was rejected; the mailbox integration is the point.
- No message-count context knob revival; window stays token-based,
  model-driven.
- No threads besides the existing ones: curl-multi lets us multiplex on
  the one inference worker; subagents are more mailbox-fed requests, not
  threads (qt-irc-test spec §5.1's hard rule).
