# Memory-system redesign — the typed session log, the surface, and the agent-shaped compaction (2026-11-11)

Status: **design approved** (operator, 2026-11-11). This is the spec; each
phase gets its own implementation plan (writing-plans), starting with Phase 1.

## The problem

Two problems, one root.

**The live defect.** Auto-compaction never fires. The trigger is evaluated
ONLY where the message array is assembled — once per turn
(`src/core/llama_client.cpp:3937` — the `if (!req.perRequestRotator)` block
that spans the assembly). Every in-turn request (the tool round at `:5137`,
the length-continue at `:4575`) appends to the live `req.messages` and
re-issues **without re-checking**. The log proves it: one
`[request-build] req=… history_msgs=211` (the assembly) and then EIGHT
in-turn requests with no check, the estimate growing 201107 → 226105 tokens
and the provider's own count reaching 321418 against a 262144 window. The
turn never ended. The reactive 400-salvage (`:3824`) is the only other guard
and it never ran (the provider accepted the requests).

**The structural gap.** The memory system was ported from qt-irc-test — an
IRC bot — and never altered for the agent it now drives. The evidence:

| what | our state | the references |
|---|---|---|
| the durable record | `conversation_history` (id, session_id, role, content, tool_call_id, ts) — flat rows, no kinds | dsh: an append-only typed EVENT LOG; claude-code/opencode: a typed message union |
| the model's context | read straight out of the flat table | dsh: a SURFACE fold over the log; the request is a projection |
| the tool round | the results folded into ONE user message; the assistant's tool_calls are LOST at persist time (the row stores the extracted text) | dsh: the assistant message carries the tool-call blocks; the result is a `role=tool` message with its id |
| the compaction boundary | a separate `compactions` table; the rows it covers are excluded by id | dsh: a replacement node on the surface (one log); claude-code/opencode: a boundary marker row read back from the same log |
| the pruner | identifies tool results by STRING MATCHING (`find("\"tool_calls\"")`, `rfind("Tool result")`) | dsh: the node KIND |
| the verbatim tail | `kKeepRecentVerbatim = 32` ROWS — a message-count knob in a file that claims "never message count" | dsh: a token-PRICED tail (`retainRatio` 0.16) |
| the summarizer | a standalone `generateRaw` — it re-prefills everything, so the provider's warm prefix cache is wasted | dsh/opencode: a prefix-identical replay (the instruction LAST) |
| the durable memory | a flat `agent_memory` KV (scope, key, value) | REA: content-addressed records (provenance, confidence, revisions); Ghidra: a weighted token-hash sketch + a band index for similarity + near-duplicate merging |
| the capture | none — only the model can write memory (`remember`) | claude-code: a background forked agent distilling the running session; qt-irc-test: a finished-session ledger worker |
| the subagent handoff | `copyHistoryToSession` — a RAW HISTORY COPY | REA: a canonical, hash-committed snapshot of the parent's distilled facts |

**What is already agent-shaped and stays**: the durable `compactions` table
+ `trimCovered()` (the opencode boundary-read model), the consolidating
update, the shrink guard, the persist gate, the provider-measured baseline
(the 2026-10-31 work), the two-scope memory read + the byte cap, the forced
`/compact` verb, and the paint log.

**One correction to the earlier analysis** (2026-11-11): the "the cut can
orphan a `tool_calls` array" hazard does NOT exist in today's model — the
persisted assistant rows store the extracted readable text, and the folded
tool results are `role=user` rows, so no provider-visible pairing can be
split. It becomes a REAL hazard the moment the projection emits native
pairing — which is why the new model makes the pairing structural rather
than incidental.

## The decisions (operator, 2026-11-11)

1. **The durable record** = dsh's typed event log + surface.
2. **The UI transcript** = the paint log stays a separate log
   (`transcript_events` is untouched; the resume replay does not change).
3. **The vocabulary** = dsh's full set (the surface's 5 types + the log-only
   lifecycle + the compaction bracket).
4. **The legacy data** = the legacy sessions are BACKFILLED into the log
   (the old rows are read, never modified).
5. **The order** = the live defect is fixed first, on today's model; then
   the log lands.
6. **The wire shape** = native pairing (the assistant's `tool_calls` + the
   `role=tool` results).
7. **The capture** = a dedicated distiller thread, joined on shutdown.

The operator's compaction ruling (2026-11-11, after the live run): the
trigger and the tail follow **opencode** (the agent), not the harness
shapes — fire at **85%** (a 15% free buffer, 16k minimum; NO reserved
output subtraction, NO halving), keep the newest **15k tokens** verbatim
beside the summary, and check before EVERY request.

The reference for the BEHAVIOR is dsh / kimi-code / claude-code / opencode.
qt-irc-test is the LINEAGE reference only: its compaction policy is a bot's
(its own header: *"never fires per tool-exchange"*). The operator's ruling:
*"we should only use qt-irc-test as reference of the codebase we ported this
agent harness and etc from, and future design, its compaction and etc are
not designed for an agent."*

## The architecture

```
   the durable log                the surface                 the request
  session_events (typed)  ──▶  the fold (in-memory)  ──▶  the messages
  append-only, per session      the model-visible view      (the provider's)
        │                             │                        │
        │                             ├── the compaction: a REPLACEMENT over a span
        │                             │   (the log keeps the shadowed rows)
        └── the human transcript? NO — the paint log stays (transcript_events)
```

### 1. The log

```sql
CREATE TABLE session_events (
  session_id TEXT NOT NULL,
  seq        INTEGER NOT NULL,   -- 0,1,2,... contiguous per session (dsh's SessionSeq)
  type       TEXT NOT NULL,      -- the vocabulary below
  data       TEXT NOT NULL,      -- JSON: the kind-specific payload
  ts         INTEGER NOT NULL,   -- epoch ms
  PRIMARY KEY (session_id, seq)
);
```

The vocabulary (dsh's `SessionEventMap`):

| family | types | payload shape |
|---|---|---|
| the surface | `system/message` | `{role:"system", message:{content:[blocks]}}` |
| | `developer/message` | `{role:"developer", message:{content:[blocks]}}` — **the settle notice rides here** (see below) |
| | `user/message` | `{role:"user", message:{content:[blocks]}}` |
| | `assistant/message` | `{turn, step, message:{content:[blocks]}, usage?, stream?}` — the blocks carry the `tool-call` entries |
| | `tool/result` | `{turn, step, message:{role:"tool", toolCallId, content:[blocks]}, error?, meta?}` |
| the lifecycle | `turn/start`, `turn/end` | `{turn, prompt?}` / `{turn, reason}` |
| | `step/start`, `step/end` | `{turn, step}` |
| | `tool/call` | `{turn, step, callId, name, arguments}` (log-only: the model's raw request) |
| | `assistant/attempt` | `{turn, step, ...}` — an attempt that committed no surface message (a retry) |
| | `request/header` | `{config, adapterDefaults?, tools?}` — the CANONICAL ENVELOPE |
| | `request/context` | `{provider, model, ...}` — the route |
| | `session/end-seed` | the fork boundary |
| the compaction | `compaction/start` | `{compactionId, sourceCommandId?}` — the LOCK (appended before the summarizer yields) |
| | `compaction/summary` | `{compactionId, summary, shadowedRange:{start,end}, shadowedSeqs, shadowedTokenCount, provider, model, usage?}` |
| | `compaction/end` | `{compactionId, ok, reason?}` — exactly one per attempt |

Invariants (dsh's, ported): the seqs are contiguous per session; a surface
event's `surfaceOp` is either `append` or `{op:"replace", startSeq, endSeq}`;
a replacement must cite every shadowed seq in `sourceEventSeqs`; the system
prompt is the FIRST surface node and is never inside a replaced range; a
replacement's endpoints must exist in the current surface.

### 2. The surface (the fold)

In-memory per session: the ordered list of surface node seqs + the two
generation counters (`replaceGeneration`, `contentGeneration`). The fold
turns the log into the model-visible view:

- a surface event with `surfaceOp: append` → push its seq;
- a surface event with `surfaceOp: replace` → splice the range out and push
  the replacement's seq (the shadowed rows stay in the log, forever);
- a log-only event → no surface change (but the token meter and the capture
  read it).

The derived messages = the surface's nodes, projected:

| surface node | the provider's message |
|---|---|
| `system/message` (node 0) | the system message — the STABLE PREFIX (never compacted, never pruned) |
| `developer/message` | a developer message |
| `user/message` | a user message |
| `assistant/message` | an assistant message, **with its `tool-call` blocks** |
| `tool/result` | a `role=tool` message with its `tool_call_id` |

### 3. The compaction

**Placement**: before EVERY request that ships a prompt, on the worker, in
the foreground, between steps. opencode's `runStep` is the shape: the
auto-compaction call sits at the TOP of the step loop, before every request
(`packages/core/src/session/runner/llm.ts:214`) — including the tool-round
continuations, which is exactly our defect (our trigger only runs in the
message assembly, once per turn). dsh's `agent/pre-step`, kimi's
`onWillBeginStep`, and claude-code's per-iteration check agree. No main
request is in flight at that moment; the compaction is a nested request in
the same curl-multi batch, so any other in-flight request keeps being
pumped.

**The order at each request**:
1. **The prune** (model-free): the oversized tool results are replaced by
   head + marker + tail (dsh's pruner: 8192 char threshold, 4096 head, 1024
   tail; the marker is `[... tool result middle pruned ...]`). The pruned
   content is applied to the REQUEST's copy — the log keeps the full result.
2. **The occupancy**: the provider's last measured prompt tokens (the anchor
   is matched by the canonical envelope: `request/header` must be
   byte-equal) + the signed surface delta since the anchor + the pruned
   rows' estimate. The delta counts the SYSTEM and the TOOL DEFINITIONS
   too (they ship in every request) — the 2026-11-11 live run showed the
   gauge's post-compaction reset landing at 36% while the provider counted
   the very same request at 71%, because the derived occupancy omitted the
   system prompt, the tool schemas, and the JSON-escaping overhead.
3. **The trigger**: opencode's shape (`packages/core/src/session/compaction.ts`):
   the ceiling = `window - max(floor(window × 0.15), 16000)` — the
   compaction fires at **85%** of the window (a 15% free buffer, 16k
   minimum). NO reserved-output subtraction, NO halving of the window
   (operator ruling 2026-11-11: *"compaction at 60% is retarded. 80-85%…
   no agent is halving the available context window"*). Our current trigger
   (0.8 ratio AND `budget - reserved - 65536`, reserved 16384) lands at
   68.75% — it is a harness shape, not an agent's.
4. **The summary** (only if the prune was not enough): the span selection
   keeps the newest `keep.tokens` (default **15000**, configurable)
   VERBATIM beside the summary — a token budget, not a row count and not
   a percentage (opencode's `keep`; dsh's `retainRatio` is the harness
   alternative). The summarizer is a nested request that replays
   `[the system node] + [the whole conversation, tail included]` with the
   instruction LAST and the SAME tools — the provider's warm prefix cache
   is reused (opencode's `summarize`; dsh's `buildSummarizationInput`).
   The summary request is capped at the same ceiling, with `summaryRoom =
   window - 16000` as its floor.
5. **The commit**: `compaction/start` → `compaction/summary` → a
   `user/message` event carrying the framed checkpoint with
   `surfaceOp: {op:"replace", startSeq, endSeq}` → `compaction/end`. The
   surface now shadows the span; the log keeps everything.

**The guards**: a summary that is not smaller than the span it shadows is
REFUSED (the previous shape ships); the consolidation re-summarizes the
previous checkpoint INTO the new one (never a stack); a summarizer failure
degrades to the previous shape — the compaction must NEVER fail a
user-facing turn.

**The compaction's own overflow**: the replayed region plus the system plus
the tools can exceed the window. The oldest replayed rows are shed; if it
still fails, the previous shape ships. The REACTIVE path (a provider
rejection) aims at 70%, then 50%, then 35% of the rejected request's size
(opencode's `SHRINK_STEPS`).

**The in-progress turn / the queued prompts / the steers**: the compaction
runs between steps, so the current step's nodes are at the tail (outside
the span). A steer is the newest user node (always in the verbatim tail).
The queued prompts are not in the context yet and inherit the compacted
shape at dispatch. The human transcript is untouched (the paint log).

### 4. The durable memory

The `agent_memory` KV becomes a record store (REA's shape):

- a record = a content-addressed id (`ev_<sha256>` of the semantic content),
  the fact text, the provenance (source: operator / model / distill), the
  confidence, the created/updated timestamps, the revision chain (the
  previous digest), the status (open / investigating / blocked / resolved),
  the supporting references, and a frozen payload (a stored record is never
  mutated in place — a change appends a revision);
- the injection stays byte/token-bounded (the 8192-byte cap becomes a token
  budget; the system prompt is outside the compacted span, so an unbounded
  memory block is an unbounded hole in the budget).

The migration of the existing `agent_memory` rows is additive (new columns
+ the ids + the sketches) and needs the operator's explicit instruction plus
a successful `backupDatabase` (a failed backup is a veto).

#### 4a. The LSH sketch — the compressed index (Ghidra)

The payload vs the index split (the 2026-10-29 plan's Task B): **the LLM
summary is the PAYLOAD; the sketch is the INDEX.** Retrieval is an indexed
lookup, never a scan.

- **The sketch**: a fixed-size weighted token-hash vector per record —
  CRC32 over the record's tokens, weighted by the token's salience, sorted
  and deduped (Ghidra's compressed form,
  `Framework/Generic/.../lsh/vector/LSHCosineVector.java:87-108`), with the
  signed-random-projection hash over that vector
  (`Framework/Generic/.../lsh/Partition.java:63-85`). Fixed size = a bounded
  storage cost per record, whatever the record's length.
- **The bands**: k×L bands with a **deterministic, hard-coded seed**
  (Ghidra uses `new Random(23)` —
  `Features/VersionTracking/.../correlator/program/LSHMultiHash.java:32-45`).
  A banded lookup retrieves candidates by BUCKET, not by scanning the store
  (`LSHMultiHash.java:109-131`).
- **The index table**: `memory_band(band INTEGER, bucket INTEGER,
  memory_id TEXT, PRIMARY KEY(band, bucket, memory_id))` — the band rows
  point at the records; the sketch column lives on the record itself.
- **The two uses**:
  1. **`remember` merges, it does not append.** A `set` computes the
     record's sketch, probes the band index for candidates, and — when a
     candidate's similarity clears the threshold — MERGES (the REA revision
     chain: the new content becomes the next revision of the same
     content-addressed record) instead of creating a near-duplicate. A
     disjoint text must never collapse onto an unrelated record (the
     no-false-collapse property is a test).
  2. **The selection is by SIMILARITY, not by recency.** The injection
     (the system-prompt block) and the SEED selection (the subagent
     handoff) pick the records most similar to the current turn/prompt,
     under the token budget.
- **Why this belongs to the compaction work**: the injected records live in
  the SYSTEM PROMPT — outside the compacted span in every reference — so an
  unbounded memory block is a hole no compaction can close. The sketch is
  what makes the injection bounded *and* relevant: a similarity-selected
  set under a token budget, and a store that merges instead of growing.
- **The files**: `src/core/memory_sketch.{h,cpp}` (CRC32 + the weighted
  vector + the band hashing, deterministic seed);
  `src/core/context_manager.{h,cpp}` (the `memory_band` table + the merge
  path + the sketch column); `src/tools/subagent.{h,cpp}` (the seed
  selection).
- **The tests**: `tests/test_memory_sketch.cpp` (the band's determinism, the
  near-duplicate detection, NO false collapse on disjoint texts, the sketch
  size bound) + the selection's budget behavior.

### 5. The capture (the distiller)

A dedicated thread, joined on shutdown (the jobs-registry contract: the
shutdown stops the thread and waits for it). It runs a specialized forked
agent — the same facility as the compaction agent — over the finished turns
of the running session, and writes the records above. The trigger: claude-code's
shape (every ≥5K tokens of growth + 3 tool calls), watermarked by the last
distilled `seq` — the log IS the watermark, so there is no second ledger to
keep in sync.

The fork's contract: the compaction agent inherits the parent's cache-key
surface (the system + the tools) and DENIES every tool call (it may only
produce text); the distiller gets a reduced tool set (read-only) and a
strict output contract (the records, schema-validated — qt-irc-test's
two-layer parse gate, which is a good contract even though its record shape
was the bot's).

### 6. The seed (the subagent handoff)

`copyHistoryToSession` (a raw history copy) is replaced by REA's snapshot: a
canonical, hash-committed set of the parent's distilled records + the
checkpoint summary — a format id (`nexus-seed-v1`), byte + entry caps, a
sha256 commitment recorded in the child's session, and a ledger of what was
consumed.

## The flows

**A turn.** `turn/start` → `request/header` (the envelope) → the surface's
messages are projected → the request ships → `step/start` → the response
commits `assistant/message` (+ `tool/call` events) → the tools run → each
result commits a `tool/result` → `step/end` → … → the final reply commits
`assistant/message` → `turn/end`.

**A tool round.** The assistant message carries its `tool-call` blocks; each
result is a `tool/result` event; the NEXT request's projection contains the
assistant message WITH the calls and the `role=tool` results — the native
pairing ✓.

**A settle notice.** A background job (or a background child) that finishes
UN-awaited reaches the model as a **`developer/message` event — NOT a user
message**: it is the environment speaking, not the operator, and the log
must be able to tell them apart (a `user/message` is operator input; the
`remember`/capture machinery keys off that distinction). The payload is
structured: `{kind:"job"|"child", id, body, spillPath?}` plus the
registry-rendered tail. The projection maps it to the provider's role:
`developer` where the endpoint accepts it, else the fallback (a marked
`user` message) — a per-provider data knob, not a code branch
(`provider.h`'s convention).

**The delivery rule (2026-11-11)**: a notice that arrives while a turn is
LIVE steers INTO that turn — the model sees it at the next step boundary,
before any prompt queued behind it (a queued turn may depend on the
result). An idle agent gets it as the next prompt. Interim transport (until
the log lands): the notice rides as a user-role message, because the
request builder has no other channel — the interim form is marked as such
in `src/core/settle_route.h`.

**The compaction.** As in §3. The bracket is the lock: exactly one
`compaction/end` per attempt, whatever happens.

**The backfill.** For each legacy session: read `conversation_history` (the
rows with id > the checkpoint's `covers_id`) + the `compactions` rows →
write the typed events (the checkpoint becomes a `user/message` replacement
over the covered span; the tool-result rows are classified by their folded
prefix). The `tool/call` events CANNOT be reconstructed (the old rows never
stored the raw calls) — they are omitted, not invented.

## The error handling

- The log write fails → the turn continues with the previous shape; the
  operator sees an honest Error row (no silent loss).
- The summarizer fails / returns junk / returns something too large → the
  previous shape ships; the refusal is logged.
- The compaction's own request overflows → shed the oldest replayed rows
  (≤3 retries) → then the previous shape ships.
- The backfill fails → the legacy sessions keep their old path; no partial
  state (the backfill writes into a fresh table, so a failure leaves the log
  empty for that session and the reader falls back).
- The distiller thread dies → the log shows no distilled records; the
  operator's turn is unaffected (the thread is not on the request path).

## The testing

| layer | the tests (pure logic; a temp SQLite file is allowed) |
|---|---|
| the fold | the append/replace semantics; a replacement shadows the range and cites every shadowed seq; the surface order survives a replacement (dsh: *"surface order is authoritative"*) |
| the projection | every node type → the provider's message; the native pairing (the assistant's calls + the `role=tool` results); the system node is first and never replaced |
| the occupancy | the anchor matches by the canonical envelope (a changed tool set invalidates it); the signed delta; the prune-then-measure order |
| the trigger | the per-request placement (the multi-round case: the occupancy crosses the budget BETWEEN rounds → the next request ships the compacted shape) — the seam the current suite has ZERO coverage for |
| the span selection | the token-priced tail (not 32 rows); never splitting a tool-call/result pair |
| the compaction | the bracket (one `compaction/end` per attempt); the replacement commits; the shrink guard; the consolidation |
| the backfill | the legacy rows → the typed events; the checkpoint's covered span; the omitted tool/call events |
| the memory records | the sketch's band determinism; the near-duplicate merge; the similarity selection; the injection's budget |
| the capture | the watermark (the last distilled seq); the schema gate on the distiller's output |
| the seed | the format id + the caps + the commitment digest; the consumed ledger |

## The phasing (each phase = its own implementation plan)

**Phase 1 — the live defect, on today's model.** The compaction gate runs
before EVERY request that ships a prompt (the tool round, the
length-continue, the sync tool loop); the occupancy is the measured baseline
+ the appended delta; the re-derivation keeps the turn's working memory.
Small, honest, and it survives Phase 2 (the gate's call site moves onto the
fold; only the occupancy's source changes).
→ **Implementation plan: `plans/2026-11-11-phase1-compaction-gate-plan.md`.**

**Phase 2 — the log.** The `session_events` table; the writers (the turn,
the step, the tool call/result, the assistant, the header); the fold; the
projection; the backfill; the readers move over (`conversation_history`
stops being written).

**Phase 3 — the compaction on the fold.** The bracket; the replacement; the
span selection (the priced tail + the pairing rule); the pruner (structural);
the prefix-identical summarizer; the native pairing in the projection.

**Phase 4 — the capture + the seed.** The record store + the LSH sketch (the
band index, the merge, the similarity selection); the budgeted injection;
the distiller thread; the seed snapshot.

## The risks

- **The projection change is the riskiest cut** (the native pairing + the
  surface fold + the backfill all touch what the model sees). The Phase 1
  fix is deliberately independent of it, so a failure there does not block
  the live defect.
- **The backfill cannot be perfect**: the old rows lost the tool calls, so
  the legacy sessions' events are coarser. The log's structure tolerates
  that (the `tool/call` events are log-only).
- **The distiller thread is the first new thread in the actor model** — it
  needs the documented lifetime + join contract the AGENTS.md requires
  (the jobs registry is the precedent), and SQLite becomes a 3-writer
  concurrency boundary (WAL + busy_timeout already cover 2).
- **The memory-record migration writes to the production DB** — the
  operator's explicit instruction + a successful backup first.
- **The KV-cache win depends on the provider**: NIM's prefix caching is
  what makes the replay cheap; on a provider without it, the replay is
  simply a normal call.

## The open questions (for the implementation plans)

1. The compaction agent's output contract: the repo already has an unused
   `prompts/compact.md` with a rich structured contract
   (`<current_focus>`, `<environment>`, `<completed_tasks>`,
   `<active_issues>`, `<code_state>`, `<important_context>`) — adopt it (read
   from disk, like `prompts/init.md`) or keep the current terse prose?
2. The distiller's record schema: REA's `ev_<sha256>` + the revision chain
   + the status vocabulary, or a reduced version (the id + the provenance +
   the text)?
3. The injector's selection: the similarity-selected records + the pinned
   `remember` facts, or the pinned facts only (the simplest change)?
4. The LSH sketch's parameters: the vector width, the band count k, the
   rows-per-band L, and the similarity threshold for the merge — Ghidra's
   defaults are for binaries, so they need re-deriving for prose records.

## The references

- `plans/2026-11-11-compaction-trigger-investigation.md` — the evidence and
  the root cause.
- `plans/reference-notes/deepseek-harness.md` — the event log, the surface,
  the fold, the compaction bracket, the token meter, the pruner.
- `plans/reference-notes/kimi-code.md` — the per-request hook, the
  compaction handoff.
- `plans/reference-notes/claude-code.md` — the compact agent, the boundary
  marker, the transcript/request split, the token measurement.
- `plans/reference-notes/qt-irc-test.md` — the LINEAGE reference (and the
  explicit note that its compaction policy is a bot's).
- `plans/reference-notes/rea.md` + `plans/reference-notes/ghidra.md` — the
  seed snapshot and the LSH sketch.
- `plans/memory-system-gap-analysis.md` — the 2026-10-25 gap list (items 1,
  2, 3 and 7 have since landed; 4, 5 and 6 are what Phases 3–4 close).
