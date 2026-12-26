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

## Memory system — memdir / autoDream / extraction (investigated 2026-12-25)

claude-code runs TWO memory systems: the human-curated CLAUDE.md hierarchy
(`src/utils/claudemd.ts:1-10` — Managed > User > Project > Local, reverse
priority load) and **auto-memory "memdir"** — an LLM-written, file-based
store at `~/.claude/projects/<sanitized-git-root>/memory/`
(`src/memdir/paths.ts:207-235`; worktrees SHARE one dir via the canonical
git root, `paths.ts:198-205`). The memdir findings are the portable ones:

**Structure — index/content separation is the scaling trick.** `MEMORY.md`
is an INDEX, not a memory (`src/memdir/memdir.ts:227`): hard-capped at 200
lines / 25,000 bytes (`memdir.ts:34-38`), truncate-on-read appends a warning
that INSTRUCTS THE MODEL to reorganize (`memdir.ts:94-97`). Topic files are
unbounded but recalled at most 5/turn, 4KB each, 60KB/session cumulative
(`src/utils/attachments.ts:269,277,288`) — caps bound INJECTION, never
storage. Frontmatter per file: name/description/type
(`src/memdir/memoryTypes.ts:261-271`); a closed 4-type taxonomy
(user/feedback/project/reference, `memoryTypes.ts:14-19`) with an explicit
"do NOT save what is derivable from the project state" rule
(`memoryTypes.ts:4-7`).

**Lifecycle — the LLM executes it; code only schedules it.** NO
deterministic code deletes or rewrites memory content (verified negative:
no TTL/expiry/eviction anywhere in `src/memdir/`, `src/services/autoDream/`,
`src/services/extractMemories/`). `autoDream` fires a forked consolidation
agent behind cheap deterministic gates — time (>= 24h) + activity
(>= 5 sessions) + a lock whose MTIME IS the lastConsolidatedAt timestamp
(`src/services/autoDream/autoDream.ts:63-66`,
`consolidationLock.ts:1,18-19` — PID body, 1h PID-reuse guard, rollback on
fork failure so the trigger retries). The 4-phase prompt
(`consolidationPrompt.ts:15-64`): gather signal → merge drifted facts /
convert relative dates to absolute / DELETE contradicted facts → prune +
re-index the MEMORY.md under its caps. "Forget" is also model-executed on
demand: "If they ask you to forget something, find and remove the relevant
entry" (`memdir.ts:243`).

**Extraction — the write path's actor discipline.** `extractMemories` runs
a forked agent at turn end (`src/query/stopHooks.ts:141-153`): incremental
UUID cursor advancing ONLY on success (`extractMemories.ts:429-435`);
MUTUAL EXCLUSION with the main agent (if the agent wrote memories this turn,
the fork skips the range — `extractMemories.ts:112-148`); coalescing (an
in-progress run stashes the newest context, one trailing run after —
`:556-563`); hard `maxTurns: 5` (`:426`); a sandbox allowing Read/Grep/Glob
anywhere, Bash only if read-only, Write/Edit ONLY inside the memdir
(`:171-222`); and a PRE-INJECTED MANIFEST of existing memory headers —
"Check this list before writing — update an existing file rather than
creating a duplicate" (`prompts.ts:30-33`). Dedup is a WRITE-time contract,
not a post-hoc merge. Writes surface to the user as a `memory_saved`
transcript row (`src/utils/messages.ts:4460-4471`) — automated memory work
stays observable.

**Recall — staleness is handled at READ time.** Every recalled record is
stamped with its age ("Memory (saved N days ago)" or a staleness caveat —
`attachments.ts:2327-2332`, `memoryAge.ts:33-42`); the prompt demands
verify-before-recommend ("'The memory says X exists' is not the same as 'X
exists now'" — `memoryTypes.ts:245-255`). Relevance selection is an LLM
side-query over headers (up to 5 files, 256 max_tokens —
`src/memdir/findRelevantMemories.ts:18-24,98-122`), non-blocking, started
once per user turn.

**Takeaways for nexus-agent's record-store lifecycle** (folded into
`plans/2026-12-25-memory-system-gaps-plan.md`): deterministic gates schedule
an LLM-executed condense; caps live on the read side; the distiller gets a
manifest pre-injection; recall carries age + verify-before-trust; the
backup-veto + >50%-destructive-cap survive as OUR safety net (our DB is the
memory's source of truth; their files are regenerable).

## Reasoning persistence — the persist→filter→compact→strip lifecycle (investigated 2026-12-25)

Claude Code persists every thinking block as first-class transcript content,
re-sends it with SURGICAL filtering, and treats old reasoning as cache fodder.
The portable lesson is the LIFECYCLE, not the Anthropic signature machinery.

**Persistence.** `AssistantMessage.message` is the full Anthropic `BetaMessage`;
its `content` array holds `thinking`/`redacted_thinking` blocks
(`src/types/message.ts:72-76`, `src/utils/messages.ts:95-101`). Streaming
accumulates thinking (`src/services/api/claude.ts:2030-2037` content_block_start,
`:2148-2160` thinking_delta, `:2127-2146` signature_delta); each completed block
is yielded as its own AssistantMessage (`:2192-2210`). The write path does NOT
filter thinking — `isLoggableMessage` (`src/utils/sessionStorage.ts:4351-4367`)
filters only progress + non-ant attachments; `insertMessageChain` writes the whole
message (`:1039-1065`), serialized as JSONL (`:2572-2579`,
`~/.claude/projects/<project>/<sessionId>.jsonl`).

**Resume/replay — re-sent with surgical filtering.** Resume load does not drop
thinking (`src/utils/conversationRecovery.ts:552-561`); `normalizeMessagesForAPI`
filters exactly: ORPHANED thinking-only messages (no same-message.id sibling with
real content — `src/utils/messages.ts:5037-5044`), TRAILING thinking on the last
assistant message (`:2307-2322` — order matters: strip trailing first, THEN
whitespace-only; the code documents the multi-pass fragility `:2313-2320`), and
whitespace-only assistants. The rules-of-thinking are law in-code
(`src/query.ts:156-158`: a thinking block must be in a query with
max_thinking_length > 0; it may not be the last message; it is preserved for the
assistant trajectory's duration). Intra-turn echo: every assistant message
(thinking-only included) is pushed and re-sent next round (`src/query.ts:826-827,
1716`).

**Strip — invalid signatures only (exception handling, not the norm).**
Signatures are model- and credential-bound: model fallback strips them
(`src/query.ts:924-928` — replaying protected thinking to an unprotected fallback
400s), credential change strips them (`src/utils/messages.ts:5060-5064` — invalid
after /login), streaming-fallback tombstones carry invalid signatures
(`src/query.ts:713-715`).

**Compaction — the summarizer SEES thinking.** The summarizer input includes
thinking blocks (`src/services/compact/compact.ts:1292-1305` — only images/
re-injectable attachments stripped); kept (unsummarized) messages deliberately
preserve their thinking siblings (`sessionMemoryCompact.ts:288-311`, avoiding
"thinking block is lost (no message to merge with)" `:227-228`). Post-compaction,
pre-boundary thinking is NOT re-sent (boundary slice, `src/query.ts:365`) but
survives on disk (the boundary entry is `parentUuid: null`,
`sessionStorage.ts:1040`); the summary points the model back at the transcript
file (`compact/prompt.ts:349-351`).

**API echo + cache fodder.** Thinking blocks are sent back (interleaved-thinking
beta, `src/constants/betas.ts:4-5`); a server-side `clear_thinking_20251015`
context edit keeps ALL prior thinking turns by default but a >1h-idle latch
(confirmed cache miss) keeps only the last (`src/services/compact/apiMicrocompact.ts:53-56,
77-87`, `src/bootstrap/state.ts:238-242`). The redact-thinking beta returns opaque
`redacted_thinking` stubs (`betas.ts:20`, `betas.ts:264-276`).

**NOT FOUND:** reasoning persisted into a memory/knowledge store — Session Memory
(markdown notes) has no thinking handling; `history.jsonl` is user-prompt history
only.

**Takeaway for nexus-agent:** the durable value of persistence is intra-trajectory
echo correctness + resume fidelity + display — NOT eternal replay. Our reasoning
is plain text (no signatures), so the model/credential scoping is moot, but the
lifecycle contract (persist → filter orphaned/trailing at request time →
compaction-aware keep → per-provider gate) is the portable lesson — and exactly
what `plans/2026-12-26-assistant-parts-reasoning-plan.md` implemented.
