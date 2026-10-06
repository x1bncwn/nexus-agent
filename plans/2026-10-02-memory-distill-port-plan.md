# Memory-distill port plan (qt-irc-test → nexus-agent)

Date: 2026-10-02
Status: DRAFT — implementation not started
Source design: qt-irc-test memory_writer / memory_seed (2026-07-27 v1) + condense pass (2026-08-23)
Integration map: subagent-verified against this tree; every file:line below re-confirmed by grep

## What we're porting

qt-irc-test auto-distills durable facts out of conversation history into a deduplicated memory table, then periodically condenses the whole table via an LLM action-list pass guarded by a fail-closed backup. nexus-agent today has only the manual `remember` KV tool — nothing distills history automatically.

Two layers from the source system:
1. **Distill** — pick the oldest un-distilled session → pull history → LLM extracts facts as a JSON array `[{"fact","source_hint"}]` → validate → classify NEW / BYTE-IDENTICAL / VARIANT → write with content-dedup. Sessions are marked distilled even at fact_count=0 so failures never re-loop.
2. **Condense** — once distillation is caught up, an LLM pass over the whole fact table returns explicit actions (delete/update/add). Guards: unknown ids ignored; deletes+updates > 50% of the batch rejects the ENTIRE pass (hallucination cap); a successful DB backup must precede any destructive action; newest 5 snapshots retained.

## Integration map (verified, file:line)

| Seam | Location | Notes |
|---|---|---|
| agent_memory KV schema | `context_manager.cpp:48–54` | `(session_scope, key, value, updated_at)`, PK `(session_scope,key)` — upsert-by-key, WRONG shape for content-dedup; do not contort |
| KV API | `context_manager.h:98–110` | setMemory/listMemories/getMemory/deleteMemory; MemoryEntry `.h:90–94` |
| sessions table | `context_manager.cpp:40–44` | `(session_id, created_at, last_used)`; listSessions `.h:114`, touchSession `.h:123` |
| System-prompt injection | `agent.cpp:375–410` (decl `agent.h:127`) | reads `listMemories(sessionId_, 32)`, `# Session memories` bullets, ALWAYS setSystemPrompt (purges stale block); call sites `agent.cpp:75, :330, :344` |
| Control-verb dispatch | `prompt_request.h:20–24`; engine inline `llama_client.cpp:2872`; ladder `Agent::onControlPayload` `agent.cpp:512` (fetchModels :513, init :525, compact :540, shutdown :640s, unknown→Error :644) | `compact` is the best template (guards unresolved window :556, refuses to guess); verb runs ON the worker thread — safe for ContextManager + generateRaw; enqueue helper near `agent.h:166` |
| One-shot LLM call | `generateRaw` `llama_client.h:105`, `llama_client.cpp:2515`; `doRawGenerate` `:2580–2634` | no response_format, no tools, kRawSystem, TLS verify ON, performWithRotation; prose-guard at `:2554–2568` (that guard is for COMPACTION — distill wants JSON, so we parse+validate in C++ instead) |
| DB backup | `backupDatabase` `context_manager.h:67`, `context_manager.cpp:155–173` | sqlite online-backup, snapshot-consistent; **no production callers today** — the condense pass becomes the first; false return must veto (AGENTS.md rule) |
| Idle/trigger edges | mailbox idle wait in `processAsyncBatch`; BusyChanged from `Agent::run` turn sink `agent.cpp:654–656`; shutdown verb before jobs teardown `agent.cpp:640` | NO timers/polling per architecture rules — triggers must be operator verbs now, existing edges later |

## Schema design (the only real gap)

New dedicated table — do NOT reuse the KV:

```sql
CREATE TABLE IF NOT EXISTS memory_facts (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  fact TEXT NOT NULL,
  fact_norm TEXT NOT NULL,          -- lowercase, whitespace-collapsed: the dedup key
  source_hint TEXT,
  origin_session TEXT,
  msg_date INTEGER,                  -- epoch ms of the source message
  created_at INTEGER NOT NULL
);
CREATE UNIQUE INDEX IF NOT EXISTS idx_memory_facts_norm ON memory_facts(fact_norm);

CREATE TABLE IF NOT EXISTS distill_ledger (
  session_id TEXT PRIMARY KEY,
  distilled_at INTEGER NOT NULL,
  fact_count INTEGER NOT NULL DEFAULT 0
);
```

- Migration-safe: both are CREATE IF NOT EXISTS; no ALTERs against existing tables.
- `agent_memory` KV stays untouched — `remember` keeps its shape; distilled facts are a parallel store.
- VARIANT rule (from the source system's dedup-spam fix): delete the old row FIRST, then insert the variant — never insert-before-delete against the norm index.
- Facts are GLOBAL, not session-scoped: distill exists to surface durable facts across sessions; the KV remains the session-scoped store.

## Phase plan (clean-build gate between every phase; tests added with the logic)

### Phase 1 — schema + accessors
- ContextManager: CREATE IF NOT EXISTS for both tables next to `context_manager.cpp:48`; accessors: `addFact` → {Inserted, DuplicateNorm}; `listFacts(limit)` (global); `deleteFactById(id)`; `updateFactById(id, newFact)` (recompute norm, reject collision); `oldestUndistilledSession()` (sessions LEFT JOIN distill_ledger ORDER BY last_used); `markDistilled(sessionId, factCount)`; `knownFactsDigest(limit)` for the do-not-restate prompt section
- Tests (`tests/test_context_manager.cpp` extend): norm dedup, variant replace ordering, ledger marking at 0, oldest-undistilled ordering

### Phase 2 — distill core (pure logic + one generateRaw call)
- `buildDistillPrompt(history, knownFactsDigest)`: role/instruction + transcript + do-not-restate section (suppresses paraphrase-dup spam)
- LLM call via `generateRaw` (`llama_client.cpp:2515`) — reply parsed + validated in C++, two layers: (1) structural JSON-array parse, (2) strict schema — every element exactly `{fact: string, source_hint: string}`, all-or-nothing (the envelope-validator idiom)
- `classifyDistillFacts` → per-fact NEW / BYTE-IDENTICAL / VARIANT (norm matches existing)
- Non-JSON reply → 0 facts, session still marked distilled (no re-loop)
- Tests with canned LLM replies (valid / malformed / empty / variant-heavy) — no network; the parse+classify layer takes a string

### Phase 3 — control verb + injection
- `distill` verb in the `onControlPayload` ladder (`agent.cpp:512ff`, template: compact :540); enqueue helper near `agent.h:166`; runs on the worker thread
- `/distill [session]` slash row in the main.cpp command table — manual first, no surprise LLM spend
- `refreshMemorySystemBlock` (`agent.cpp:375–410`) gains a `# Distilled facts` section from `listFacts`, composed after the KV block; the always-setSystemPrompt purge behavior is preserved
- Info row on completion: `distilled <session>: N new, D dup, V variant`

### Phase 4 — condense pass
- `/condense` verb + slash row (manual-only for now — no timers per the architecture rules)
- Prompt: fact table rendered with ids → LLM returns actions `[{action: delete|update|add, id?, fact?}]`
- Guards (source rules verbatim): unknown row ids ignored; deletes+updates > 50% of batch → entire pass rejected; `backupDatabase(dbPath + ".bak")` must return true BEFORE any destructive action — false vetoes the pass (first production caller, per the `.h:64–67` contract); snapshots keep newest 5
- Tests for action-application logic: canned action lists, guard percentages, id validation

### Phase 5 — optional, gated on operator review
- Auto-trigger: post-turn opportunistic distill enqueue when the ledger lags (rides the BusyChanged false edge; needs operator sign-off for turn-end LLM spend)
- Bounded shutdown-time distill (verb ladder before jobs teardown, `agent.cpp:640` area — must not hang stop())
- knownFacts growth cap / fact aging

## Design decisions (recorded)
1. Dedicated `memory_facts` table — the agent_memory PK `(session_scope,key)` is upsert-by-key, wrong shape for content-dedup; mirrors the source system's content_norm partial-UNIQUE.
2. Facts are global — distill exists for cross-session durable facts; session-scoped scratch stays in the KV.
3. JSON validated in C++ after generateRaw (structural + strict schema) — NOT response_format-forced; faithful to the source system and avoids surgery on doRawGenerate's compaction prose-guard path (`:2580–2634`).
4. Distill is a Control verb on the worker thread — no new threads (actor rule); `compact` is the template.
5. `backupDatabase` becomes its first production caller — fail-closed, per the AGENTS.md security rule.
6. No timers/polling — operator slash commands now; any auto-trigger rides existing edges only (Phase 5).

## Open questions for the operator
- Fact scope: fully global, or per-project (cwd-scoped)? The source system is per-IRC-host; the analog here might be per-project root.
- Auto-trigger policy (Phase 5): never / post-turn-when-lagging / at-session-close?
- Condense cadence: manual-only for now?
