# kimi-code — reference notes (2026-10-24)

Survey: direct reads of ~/claude/kimi-code (pnpm monorepo, 15 packages).
Already PORTED to nexus-agent (AGENTS.md "Input semantics (kimi-code port)"):
Enter submits a new prompt; busy-Enter parks in the UI-side FIFO queue,
turn-end auto-dispatches; Ctrl+S steers queue+input into the live turn.

## Packages that matter

- `packages/agent-core-v2` — the engine (agent/, session/, persistence/,
  state/, tool/, wire/, llm-adapter/, runtime/, features/, human/).
- `packages/transcript` — session-recording layer: history/, pagination/,
  store/, granularity/, contract/, model/, ops/, view/.
- `packages/pi-tui` — terminal UI layer (line editor machinery).
- `packages/minidb` — embedded DB used by persistence.
- Others: acp-server, kaos, kap-server, klient, kosong, migration-legacy,
  node-sdk, oauth, remote-control, telemetry, tree-sitter-bash.

## agent-core-v2 internals (src/agent/)

- `loop/`, `llmRequester/`, `actorService/` — the turn loop as an actor
  service (matches our mailbox model).
- `toolRegistry/`, `toolExecutor/`, `toolPolicy/`, `toolActivation/`,
  `toolApproval/`, `toolSelect/`, `userTool/` — a full tool pipeline:
  registry → activation → policy → select → approval → execute.
- `toolDedupe/` — ENGINE-side duplicate tool-call suppression (we only
  suppress UI-side verbatim re-emit; the engine path is portable).
- `toolResultTruncation/` — structured result truncation policy (we
  truncate at the plugin; a central policy seam is portable).
- `permissionGate/`, `permissionMode/`, `permissionPolicy/`,
  `permissionRules/` — a 4-layer permission engine vs our single gate.
- `contextMemory/`, `contextProjector/`, `fullCompaction/`,
  `tokenCounting/` — context assembly + compaction family.
- `replayBuilder/` — session replay construction (plan-C-relevant: they
  rebuild a turn sequence from the recorded session log).
- `undo/` — turn-level undo (revert a turn and its tool effects).
- `agentsMdReminder/`, `interruptionReminder/` — SYSTEMATIC reminder
  re-injection: the AGENTS.md contract and interrupt-state reminders are
  re-injected at defined points rather than trusted to persist.
- `task/`, `shellCommand/`, `media/`, `blob/`, `plugin/`, `profile/`.

## session internals (src/session/)

- `agentLifecycle/` — agent start/stop as first-class session state.
- `sessionActivity/`, `sessionLog/` — activity feed + durable log.
- `sessionTitle/` — auto title generation (opencode has this too).
- `sessionToolPolicy/`, `sessionToolPolicyGate/` — policy snapshots.
- `subagent/` — child sessions with their own lifecycle.
- `workspaceContext/`, `workspaceInfo/` — workspace-scoped context.

## transcript package (src/)

- `history/foldFacts.ts`, `history/groupTurns.ts` — the interesting pair:
  raw events are folded into FACTS and grouped into TURNS for display
  (our transcript_events are flat; a fold/group pass is portable and
  would give resume replay turn-level semantics).
- `pagination/` — cursor pagination over history.
- `granularity/`, `contract/`, `model/`, `ops/`, `store/`, `view/` — the
  store is contract-first (see deepseek-harness notes: same rule).

## pi-tui line editor (src/pi-tui/)

- `kill-ring.ts`, `undo-stack.ts` — editor state machinery.
- `paste-burst.ts` — paste coalescing (multi-packet paste handling).
- `word-navigation.ts`, `autocomplete.ts`, `fuzzy.ts` — input UX.
- `tui-alt-screen.ts`, `stdin-buffer.ts`, `paste-burst.ts` — terminal IO.

## Portable, unported (ranked)

1. transcript foldFacts/groupTurns — turn-level replay structure.
2. toolDedupe — engine-side dup suppression (kills the repeat-tool-call
   class at the dispatch layer, complements our UI suppression).
3. reminder re-injection (agentsMdReminder) — periodic contract reminders.
4. permission policy layers (mode/policy/rules split).
5. toolResultTruncation as a central seam.
6. pi-tui kill-ring/undo-stack/paste-burst for the input path.
7. sessionTitle auto-generation.

## Compaction trigger placement (investigated 2026-11-11)

Found while debugging *"auto-compaction never fires"* in nexus-agent
(`plans/2026-11-11-compaction-trigger-investigation.md`).

- The check is a **per-request** pre-step hook:
  `loopService.hooks.onWillBeginStep` →
  `fullCompactionService.beforeStep()` →
  `checkAutoCompaction()` (`packages/agent-core-v2/src/agent/fullCompaction/fullCompactionService.ts:186-197, 497-522`).
  The loop's unit is a step = one LLM request
  (`packages/agent-core-v2/src/agent/loop/loopService.ts:579-629`), so the
  check re-runs after every tool round, with the tool results in the context.
- Token count: **measured anchor + chars/4 delta**
  (`packages/agent-core-v2/src/session/tokenCounting/tokenCountingAgentModel.ts:86-99`) —
  the anchor holds the provider-reported usage, the delta covers what was
  appended since.
- Budget (`.../fullCompaction/strategy.ts:18-28, 116-135`): `triggerRatio`
  and `blockRatio` default to **0.85**, `reservedContextSize` **50_000**;
  `shouldUseReservedContext` fires when `used + reserved >= max`.
- Firing replaces the context wholesale: assistant messages and tool results
  are dropped, only user input survives plus one summary message
  (`.../contextMemory/compactionHandoff.ts:61-124`).
- A reactive overflow handler compacts and retries
  (`fullCompactionService.ts:468-477`).

Portable rule for nexus-agent: the trigger must be evaluated **per
request**, and the model must keep its working memory (the tool results of
the current turn) across the compaction.

## The steer semantics (investigated 2026-11-16)

kimi-code's input semantics (the port source for our Ctrl+S steer) treat a
run of operator input as ONE intent:

- consecutive operator steers are **coalesced into a single user message**
  (the texts joined by a blank line) — a flood of separate user turns
  reorders the conversation and reads as spam to the model;
- a **notice** (the environment speaking — a job settle) stays its own
  message and **breaks** the operator's run: the environment's words are
  never merged into the operator's;
- a steer that arrives **before the request is built** rides THAT request
  (the first boundary), not the next one — otherwise the model answers the
  prompt the steer belongs with before the steer is even seen;
- a turn never ends with unconsumed steers: the interrupt path drains them
  and keeps the turn open.

Our port (2026-11-16): `src/core/steer_coalesce.h` (the pure coalescing,
pinned by `tests/test_steer_coalesce.cpp`), the drain in
`llama_client.cpp`'s request build (the orphan-steer drain at the first
request boundary), and the turn-close/interrupt drains.

## Design rules worth copying

- Actor-service turn loop: the loop is a service, not a function —
  matches our mailbox discipline.
- Fold-then-group transcript: events are facts; turns are projections.
- Reminders are re-injected, never trusted to persist in context.
- Contract-first store packages (same as deepseek-harness).

## Reasoning persistence (ThinkPart / wire journal) — and NO fact store (investigated 2026-12-25)

**Persistence model.** Append-only JSONL "wire journal" per agent, event-sourced
(`packages/agent-core-v2/src/wire/record.ts:3` `wire.jsonl`; first line is metadata
`:38-44`). Durable events are the write unit
(`state/eventDispatcherService.ts:623-627` — `cls.durable` → `wire.appendRecord`);
context events are durable (`agent/contextMemory/contextEvents.ts:20-21, 37-38`).
Large parts are offloaded to a blob store (`wire/wireService.ts:86-89`). Journal
health: corruption/truncation detected + repaired on read
(`wireService.ts:105-237`, `persistence/interface/appendLogStore.ts:25-29`).

**Reasoning IS persisted + replayed + re-sent.** `ThinkPart {type:'think', think,
encrypted?, detailsIndex?}` (`human/llm/message.ts:15-20`); assistant messages hold
`content: ContentPart[]` (`:68-72`), so think parts ride along. At step completion
EVERY content part (think included) is recorded as a durable loop event
(`agent/loop/loopService.ts:933-941`). The fold does NOT filter
(`contextMemory/loopEventFold.ts:164-167`; vacuity `:124-128` drops an assistant
message only when ENTIRELY vacuous — a think part is vacuous only when
`encrypted === undefined && think.trim().length === 0`, `vacuousContent.ts:7-8`).
Resume replay restores parts unfiltered (`replayBuilder/fold.ts:209-217`).

**Re-lowering per provider dialect.** OpenAI chat: think never in `content`
(`openai/lower.ts:15-16`) but re-emitted as `reasoning_details`/`reasoning_content`
(`:121-135`; `preserveThinking` defaults false — `openai/requester.ts:80`).
Anthropic: a `thinking` block + `signature` from `encrypted`
(`anthropic/lower.ts:125-130`); UNSIGNED thinking is STRIPPED for known Claude
models at send time (`anthropic/patterns.ts:6-16` `stripUnsignedThinking`, wired
`anthropic/format.ts:194`, profile `:208-213`). OpenAI Responses: `reasoning` items
with `encrypted_content` (`openai-responses/lower.ts:196-200`). Inbound capture:
thinking/redacted_thinking → ThinkPart (`anthropic/format.ts:307-312`), reasoning
items → ThinkPart (`openai-responses/format.ts:556-557`).

**NO fact store / NO lifecycle.** NOT FOUND: kimi-code has no cross-session memory
or fact store — `features/` has no memory module; `minidb` is a query/read model,
not agent memory (`persistence/backends/minidb/miniDbQueryStore.ts:250`). The only
persistent cross-session knowledge is AGENTS.md instruction files (discovery +
change-diff reminders, `agent/profile/context.ts:79`,
`agentsMdReminderService.ts:355-363`) — human/agent-edited, no prune/condense/evict.

**Takeaway for nexus-agent:** kimi-code confirms the pattern — reasoning persists as
a first-class part, replayed unfiltered, re-lowered per dialect, with dangling/
unsigned reasoning pruned at the boundary. Its encrypted-blob + signature handling
is the Anthropic-adapter FUTURE (we have none — plain text on NIM/qwen4). It has
NOTHING to teach about memory lifecycle (no store at all) — claude-code's autoDream
+ opencode's home-memory are the lifecycle references (see their notes).
