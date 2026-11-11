# claude-code reference notes

What this is: the leaked Claude Code CLI source (Bun runtime, React + Ink
UI, ~1900 files) at ~/claude/claude-code. Survey 2026-10-24 via direct reads
of src/history.ts, src/context.ts, src/QueryEngine.ts.

## Already ported into nexus-agent

- Message pipeline / structured events — their assistant/tool/reasoning
  part flow is the ancestor of our AgentEvent + MbPart model (same lineage
  as the opencode port).
- Per-run transcript persistence — our transcript_events table + resume
  replay is the C++ realization of their durable-message design; our
  per-run logs mirror their session-file discipline.
- Pending-inputs / steer queue — their QueuedMessageContext maps to our
  queuedPrompts FIFO + Ctrl+S steer.

## Portable, not yet ported

### Prompt history with paste store — src/history.ts

- addToHistory feeds a pending buffer; immediateFlushHistory appends JSONL
  under a lockfile (stale 10s, 3 retries); flushPromptHistory never blocks
  the prompt path and backs off (500ms sleep, 5 retries max).
- Paste content: inline under MAX_PASTED_CONTENT_LENGTH (1024 chars), else
  hashPastedText + fire-and-forget storePastedText; reads resolve via
  retrievePastedText inside logEntryToHistoryEntry. Placeholder refs
  ("Pasted text #N +M lines") are spliced at original offsets in reverse
  order so placeholder-like text inside pastes is never confused
  (expandPastedTextRefs).
- getHistory: current-session entries FIRST, then other sessions, within a
  MAX_HISTORY_ITEMS (100) window — concurrent sessions never interleave
  Up-arrow history.
- removeLastFromHistory: pops the pending buffer; if the flush already won
  the race, the timestamp goes into skippedTimestamps and every reader
  filters it (auto-restore-on-interrupt never double-lists).
- Cleanup-registry hook drains the in-flight flush plus one final flush at
  process exit.

### Context assembly — src/context.ts

- getGitStatus (memoized): ONE snapshot per conversation — branch, default
  branch, git user, status truncated at MAX_STATUS_CHARS (2000) with an
  honest truncation note, log --oneline -n 5. nexus-agent injects NO
  git-status context today — a direct, cheap win.
- getUserContext (memoized): memory-file walk (CLAUDE.md discovery) plus
  today's local date; env kill-switches (CLAUDE_CODE_DISABLE_CLAUDE_MDS;
  --bare skips discovery but honors explicit --add-dir).
- setSystemPromptInjection clears BOTH memoized caches immediately on
  mutation — cache coherence on injection change.

### Query lifecycle — src/QueryEngine.ts

- QueryEngine class: one engine per conversation; submitMessage() starts a
  turn on persistent state (mutableMessages, abortController, totalUsage,
  readFileState).
- Turn-scoped discoveredSkillNames / loadedNestedMemoryPaths sets: persist
  within a turn, cleared each submit — no unbounded growth across turns.
- HISTORY_SNIP feature-gated compaction: snipCompact + snipProjection
  modules. The REPL keeps FULL history for scrollback and projects the
  snipped view on demand; the engine truncates to bound memory in headless
  sessions. Same split as our transcript_events (UI fidelity) vs
  conversation_history (engine truth).
- snipReplay is injected by the caller so feature-gated strings stay
  inside gated modules.
- handleOrphanedPermission — permission prompts whose tool call vanished.

## Auto-compaction trigger placement (investigated 2026-11-11)

Found while debugging *"auto-compaction never fires"* in nexus-agent
(`plans/2026-11-11-compaction-trigger-investigation.md`).

- The check sits at the **top of the query-loop iteration**, one line above
  the API call (`src/query.ts:453-468`) — the loop re-enters the same point
  after appending assistant messages + tool results (`src/query.ts:1714-1727`),
  so the budget is re-evaluated on every request of the turn.
- Threshold (`src/services/compact/autoCompact.ts:160-239`): the window is
  reduced by `min(maxOutputTokensForModel, 20_000)` for the summary output,
  and `AUTOCOMPACT_BUFFER_TOKENS` (13 000) is subtracted
  (`autoCompact.ts:28-49, 72-91`).
- Token count (`src/utils/tokens.ts:201-261`): **measured provider usage**
  (input + output + cache) plus an estimate for the messages appended since
  the measurement — the canonical function for any context-size decision.
- Three guards sit in the same per-iteration position: the proactive
  autocompact, a blocking "prompt too long" limit when autocompact is off
  (`src/query.ts:636-648`), and a reactive compact-and-retry on a real 413
  (`src/query.ts:1120-1166`).
- Firing keeps the transcript intact for scrollback and only cuts the API
  request at the compaction boundary (`src/services/compact/compact.ts:330-338`,
  `src/utils/messages.ts:4631-4656`).

Portable rule for nexus-agent: the budget check belongs **immediately before
each request is issued**, and the compaction boundary should cut the request
without destroying the durable transcript.

## Design rules worth copying

1. Feature-gate via dead-code elimination — feature('X') ? require : null;
   gated STRINGS live inside gated modules so the core stays testable with
   features off.
2. Memoize per-conversation context; clear on mutation — cheap coherence
   instead of recompute-per-request or stale-forever.
3. Pending-buffer + bounded-retry + exit-drain writes — history never
   blocks the UI path, never hot-loops on failure, never lost at shutdown.
4. Race-aware undo — when a removal can lose the race with a flush, record
   a skip-key instead of pretending the buffer is authoritative.
5. Windowed, session-first reads — cross-session pollution is an ordering
   decision, not an afterthought.
6. Lazy resolve in pickers — list reads show display+timestamp only; heavy
   content resolves on selection.
7. UI/engine projection split — the UI keeps everything the user saw; the
   engine keeps only what fits its budget; a projection bridges them.

## Direct todo items for nexus-agent

- Git-status snapshot block in the system context (branch + truncated
  status + recent commits) — port getGitStatus's shape into our prompt
  compose.
- Prompt-history file with session-first ordering + remove-last-on-
  interrupt (our Up-arrow story is weaker than theirs).
