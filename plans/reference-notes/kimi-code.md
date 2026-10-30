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

## Design rules worth copying

- Actor-service turn loop: the loop is a service, not a function —
  matches our mailbox discipline.
- Fold-then-group transcript: events are facts; turns are projections.
- Reminders are re-injected, never trusted to persist in context.
- Contract-first store packages (same as deepseek-harness).
