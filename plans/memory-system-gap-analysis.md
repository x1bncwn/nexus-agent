# Memory-system gap analysis (2026-10-25) — what nexus-agent is MISSING vs the field

The inventory BEFORE considering enhancements. Sources: the reference-notes
docs (plans/reference-notes/) + the compaction study of 2026-10-25 + code
verification on our side. Every claim below was checked against the named
files.

## What nexus-agent HAS today

- `agent_memory` KV (context_manager.cpp:72) — `remember` tool writes
  (default scope "main"), injected into the system prompt via
  `refreshMemorySystemBlock` (agent.cpp: `listMemories(sessionId_, 32)`).
- Auto-compaction: `planCompaction` (80%-of-window / headroom trigger) at
  request-build; the summary + kept-recent tail ship on the triggering
  request. Works, trigger-only.
- `transcript_events` (session replay — UI fidelity, not model memory).
- Usage KV (provider-reported token counts — accurate, ours alone).

## THE GAPS, ranked by severity

### 1. Compaction state dies with the process (SEVERE)
`compactionCache_` is an in-memory `std::map` member (llama_client.h:478).
A completed compaction — auto OR forced — is LOST on restart/resume:
the next boot re-ships the FULL history from SQLite, and the next trigger
re-summarizes the same rows (paying the LLM round-trip AGAIN).
Every reference persists it: opencode as a `compaction` message row read
back at `gte(seq, compaction.seq)` (history.ts:111-118); claude-code as a
`compact_boundary` marker + `isCompactSummary` message in the JSONL
(compact.ts:614-624); kimi as a durable `ContextApplyCompaction` event;
dsh as a journal `compaction/summary` + checkpoint surface message.
We are the only one whose compacted context evaporates.

### 2. Forced /compact is a no-op (SEVERE — found live 2026-10-25)
The verb computes and caches the summary but request-build never reads
the cache below the trigger: every subsequent request still ships the
full history. The operator's live run compacted 872 rows and nothing
changed — no gauge movement, no context change, no honest feedback.
(Both #1 and #2 are the unfinished halves of the same feature; fixes
were mid-flight when this analysis was ordered.)

### 3. The memory writer/reader scopes disagree (HIGH — verified bug-class)
`remember` defaults to scope `"main"` (tool_remember.cpp:31) but the
system-prompt block reads scope `sessionId_` (agent.cpp
refreshMemorySystemBlock). A model calling plain `remember` on a named
session writes to `"main"` — which that session NEVER sees. The facts
exist in the DB and are silently invisible. (Cross-session recall does
work when scopes happen to coincide, e.g. the constructor-time compose.)

### 4. No capture without the model's cooperation (HIGH)
`remember` is model-initiated only. If the model never calls it, a
session's durable facts are never recorded. References:
- claude-code SessionMemory — a background forked subagent distills the
  RUNNING session every ≥5K token growth + 3 tool calls, watermarked by
  lastSummarizedMessageId (sessionMemory.ts:160-170);
- qt-irc-test distills FINISHED sessions via the ledger worker
  (getNextUndistilledSession → strict-schema facts);
- claude-code AutoMem/memdir — a memory subagent maintains a markdown
  memory dir with a capped MEMORY.md entrypoint (memdir.ts:34-38).
We have neither automatic path. qt-irc-test's full design (the writer
source tags, the distill ledger, the NEW/BYTE-IDENTICAL/VARIANT
classify, the periodic condense with id-guarded actions and
backup-veto) is in plans/reference-notes/qt-irc-test.md — the port
source, still unported.

### 5. No memory hygiene at all (MEDIUM)
agent_memory rows: no provenance (source tag — operator/model/periodic),
no dedup key (qt-irc-test's content_norm UNIQUE), no age/review, no
condense pass. The system-prompt block has a 32-ROW cap but NO byte
bound (claude-code caps 200 lines / 25KB) — one giant `remember` value
can eat the prompt. Rows render without updated_at or origin.

### 6. The compaction summarizer call re-prefills everything (MEDIUM — cost)
Our `compactedHistorySummary` calls `generateRaw` with a standalone
prompt (llama_client.cpp:2703) — a fresh prefill of the whole overflow.
dsh builds the summarize request as a PREFIX-IDENTICAL request (same
system + tools + covered rows + instruction as the final user message)
so the provider's warm KV cache is reused (summarizer.ts:25-31);
opencode does the same for the same reason (compaction.ts:260-263). On
a 1.1MB history this is the difference between a cache-hit and a full
re-tokenization per compaction.

### 7. Re-compaction stacks instead of consolidating (LOW-MEDIUM)
opencode RE-SUMMARIZES [previous checkpoint + everything since] into
ONE consolidated checkpoint ("Update the existing checkpoint…",
compaction.ts:163) with a "summary must be smaller than the shadowed
content" guard (dsh region.ts:418-421). Ours (post-fix) concatenates
cumulative summaries; without the guard a bad summarizer can grow the
prefix instead of shrinking it.

### 8. What we are NOT missing (checked, for honesty)
- opencode and kimi-code have NO cross-session memory at all — our KV
  + remember flow is ahead of both.
- Session-resume replay fidelity (transcript_events) is ours alone.
- dsh/deepseek-recipe/DeepInfer: no agent-memory machinery to port.

## The one-line summary

Our memory is a model-cooperative KV with a trigger-only compaction whose
state evaporates on restart; the field's minimum bar is a PERSISTED
compaction boundary applied at request-build (all four references) plus
at least one automatic capture path (claude-code, qt-irc-test) — we have
neither, and the writer/reader scope split means even manual capture is
partially invisible.

## Verification trail

- nexus: context_manager.cpp:69-77 (schema), tool_remember.cpp:28-31
  (scope default), agent.cpp refreshMemorySystemBlock (reader scope,
  32-row cap, no byte cap), llama_client.h:473-478 (in-memory cache),
  llama_client.cpp:2667-2721 (summarizer, standalone generateRaw).
- references: as cited inline (opencode compaction.ts/history.ts/
  to-llm-message.ts; claude-code compact.ts/autoCompact.ts/
  sessionMemory.ts/memdir.ts; kimi-code fullCompactionService.ts/
  contextMemoryService.ts; dsh summarizer.ts/region.ts/types.ts).
- qt-irc-test port-source detail: plans/reference-notes/qt-irc-test.md.
