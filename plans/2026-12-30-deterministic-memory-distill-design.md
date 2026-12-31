# The Deterministic Memory Distill — design (2026-12-30)

**Status: ON WAX — starting point. The operator expects revision; this doc is
the shape everything else argues from.**

Supersedes the LLM distill/condense portions of
`plans/2026-11-11-memory-system-redesign-spec.md` (§4a distiller, the condense
pass) and the distill-execution tasks of
`plans/2026-12-25-memory-system-gaps-plan.md`. The store, the sketch, the
seed, the watermark, the guards, the recall — all unchanged.

---

## Intent and why

The memory pipeline's two LLM calls — the distill extraction and the condense
decider — ride remote models, and the live run proved them flaky
(2026-12-30 incident, session s-20261226-144305):

- nemotron-3.5-lightning answered the distill contract with **prose** instead
  of the JSON array;
- its reply landed **outside `message.content`** (the reasoning channel) while
  `content` came back empty — `doRawGenerate` reads `content` only;
- transport failures (`http=0`) dropped spans;
- every failure mode ends the same way: the schema gate drops the span, the
  watermark logic retries, and memory is silently **lost or garbled**.

Garbled or missing memory reaches the main model through recall injection and
the seed handoff — the class of "errors and garbled output confusing the main
model" (operator). The `doRawGenerate` gaps (content-only read; no
`finish_reason` check — DEFECT_AUDIT H2) sit directly under it.

**The ruling that shapes this doc: no remote model anywhere in the memory
path.** A deterministic extractor cannot be flaky. The trade accepted:
**high precision over high recall** — capture what we are sure about, emit
nothing on ambiguity. Better a missing fact than a polluted store.

## Goals

1. Distill and condense with **zero remote models** — deterministic C++.
2. **Automatic capture** from the full history — no tool call the agent must
   remember to make.
3. Distill = **extraction, not generation**: the facts are written by the
   work itself (tool calls, prose, thinking); the extractor selects them.
4. The main agent's memory rides the **REA seed** (`nexus-seed-v1`) — the
   canonical, committed, capped fact set subagents already receive.
5. **Reuse everything that exists.** The build list is three pieces, not a
   subsystem.

## Non-goals

- Maximizing recall. The ceiling is accepted; nuance recovery is a LATER
  layer (a local model over the same history/records — its own design, its own
  runtime decision; the named candidates are recorded at "Deferred layer — the
  three-tier model candidates" below).
- Any new ML runtime (ONNX, llama.cpp, Python sidecar). Not now, not here.
- Changes to capture, the record store, per-request recall, the condense
  guards/scheduling, the trigger, the watermark.
- The compaction summarizer (separate concern; it keeps its LLM path — the H2
  `finish_reason` fix remains open on its own track).
- The `remember` tool — the explicit operator/agent channel is orthogonal and
  stays.

## Anti-goals

- An agent-facing "save memory" tool call as the capture mechanism (considered
  and rejected: friction, reliance on the agent remembering).
- Any remote model in the memory path, in any form.
- The garbled-output class: malformed JSON, prose answers, dropped spans from
  schema-gate failures, empty-content replies.

## Constraints

- C++17, single binary, **no new external dependencies**.
- Actor model: the extractor runs on the EXISTING capture worker path — no new
  threads, no mailbox changes.
- The output shape is unchanged: `DistilledRecord {fact, confidence, status}`
  streams into the existing store path (content-address, revision chain,
  bands).
- Typed-parse discipline (`parseJsonObject` gate) for anything that still
  parses.
- Deterministic code NEVER deletes memory content on its own judgment — the
  existing guards remain the safety net (claude-code grounding, unchanged).

## Approaches considered

1. **Keep the LLM distiller, make it reliable** — strict `response_format`
   json_schema on the distill call (the contract is already a strict-schema
   target: `[{fact, confidence, status}]`), non-reasoning model,
   reasoning-tolerant raw path. *Trade:* reuses the tuned contract, but keeps
   a remote-model dependency — the exact thing proven flaky — and
   `response_format` support varies wildly per provider (`provider.h`). 
   *Rejected by ruling:* no remote models in the memory path.
2. **Local ML model** — ModernBERT extractive (needs a fine-tuning pipeline;
   "durable fact" is a custom label) or a small generative model with
   constrained decoding (GBNF/XGrammar; heavier; new runtime). *Trade:* wins
   nuance back, but a runtime dependency against the single-binary/low-resource
   posture. *Deferred:* the clean layering option for later — over the same
   history and records, never a remote one.
3. **Deterministic C++ extractor (PICKED).** *Trade:* a recall ceiling on
   paraphrase and cross-turn synthesis, in exchange for zero dependencies,
   never-flaky operation, and high precision. *Picked by the operator:*
   reliability over recall, for now.

## The design — three pieces

### 1. The deterministic extractor (replaces `generateRaw` + the schema gate)

- **Input:** the events since the watermark (the existing span logic).
  Sources: `tool/call` events (structured mining reads the typed `arguments`
  JSON directly — not re-parsed rendered text), user/assistant prose, and
  `[thinking]`. Tool RESULTS are NOT a source — they are the transient, not
  the durable (precision first).
- **Output:** the same `DistilledRecord` stream the store already consumes.
  Everything downstream (store, revision chain, bands, recall, seed) is
  untouched.
- **Three tiers, confidence keyed to source:**
  - **Structured mining (~0.9)** — the backbone. A coding agent's log is
    parseable structure: `shell(...)` argv IS the build/test/lint/run
    commands; read/write/edit/glob/grep paths ARE the layout. Normalized
    (deduped by command/path), emitted as facts. High precision by
    construction — no guessing.
  - **Explicit-prose signals (~0.7)** — signal-phrase classes for the
    contract's durable categories: decisions ("decided/because/the reason"),
    conventions ("always/never/the rule/convention/prefer"), gotchas
    ("footgun/gotcha/turned out/careful"), operator constraints. Extract the
    containing clause; fire ONLY on a confident match.
  - **Reasoning pass (~0.6)** — the same signal pass over `[thinking]` text:
    the contract itself says decisions and gotchas live there.
- **Status:** default `open`; set from an explicit signal only
  (blocked/resolved phrases), never inferred.
- **Provenance (MY CALL, builder check):** extractor-era records carry
  `provenance = "extract"`; the LLM era keeps `"distill"`. The garbled era
  stays identifiable in the store — the handle for any future audit, purge, or
  replacement by a local-model layer. (Keeping `"distill"` would make the
  LLM-era and extractor-era records identical and the migration story false.)
- **Ambiguity emits NOTHING.** There is no nudge, no correction retry, no
  drop-span-because-garbled — the failure class is structurally gone.
- The watermark advances only past a completed deterministic pass (it cannot
  fail the way an LLM call can).
- **The LLM distill path is DELETED, not knobbed**: `captureContract`,
  `buildDistillPrompt`, `parseDistillRecords`, the `generateRaw` distill call,
  the role-fallback policy (`memory_capture_role_fallback`), and the
  distill-role requirement become dead on this path. A future local model gets
  its own design — not a resurrected remote path. (The generic
  role-dispatched `generateRaw` infra stays; the memory path simply stops
  riding it.)

### 2. The deterministic condense decider (replaces the condense LLM call)

- **Input:** the existing manifest (records + age + status + sketch). NO
  activity digest — the extractor already authors new facts from recent
  activity; condense does not author (ruling 3).
- **Output:** a DELETE-ONLY action list under the guards that ALREADY exist —
  unknown-id drop, >50%-destructive whole-pass reject, `backupDatabase` veto,
  the kill switch, the 24h/≥16-records scheduling. Unchanged.
- **Rules (deterministic, DELETE-ONLY):**
  - **Merge:** sketch cosine similarity ≥ threshold (LOWER than the write-time
    chain's 0.75, to catch the pairs write-time chaining missed) → DELETE the
    older record. The newer record ALREADY EXISTS in the store (the extractor
    inserted it) — there is nothing to add. The revision chain is created at
    WRITE time only (`rememberRecord` links a near-duplicate on insert); there
    is NO post-hoc chain-link API (`prev_digest` is only ever SELECTed, in
    `isRecordHead`), so condense does not link — it deletes the stale side and
    leaves the newer head standing.
  - **Supersede:** same canonical subject (normalized topic collision) +
    recency → DELETE the superseded record. The newer already exists.
  - **No ADD, no UPDATE.** Condense authors nothing (ruling 3: "condense
    merges, it does not author"). Drifted facts are handled by the extractor
    (writes the new version; write-time chaining links it when sim ≥ 0.75) +
    condense merge (deletes the old side when chaining missed it). Rewriting a
    fact's wording is authoring — it does not happen here.
  - **Everything else: untouched.** No judgment calls, no deletes without a
    rule behind them.
- The store is UNCHANGED — no new API. *(The earlier "delete-old + add-new
  through the revision-chain path" wording was WRONG: the chain is write-time
  only; a deterministic condense cannot link two existing records after the
  fact. Corrected per the builder check — merge is delete-old.)*
- **Auditability is the BACKUP, not the chain (MY CALL, second builder
  check).** A delete-only merge does NOT set `newer.prevDigest = older.id` —
  that would need a new store primitive (`linkRevision`), a subsystem this
  design refuses. So a merge is auditable through the `backupDatabase` snapshot
  the guards already require (the deleted record is preserved there) and the
  action log — NOT through `prev_digest`. The write-time chain still links the
  near-duplicates it catches at insert (sim ≥ 0.75); condense only deletes the
  pairs that slipped past it, and those are a guarded, backed-up delete. If a
  future pass ever needs merge-as-chain, `linkRevision` is the seam — but not
  now, and not at the cost of "three pieces, not a subsystem."
- Thresholds are named constants with fixture tests (builder's tuning).

### 3. The seed wiring (`nexus-seed-v1` stops being subagent-only)

The mechanism EXISTS (`seed_snapshot.h`: `selectRecords` similarity selection
+ checkpoint → canonical bytes → sha256 commitment → `seedPromptText`). The
subagent path (`SubagentRunner::buildSeed`, 1024-token budget) is unchanged.

- **Main-agent path (NEW wiring):** the main seed is an ESTABLISHED-HEAD SET,
  query-INDEPENDENT — NOT `selectRecords` similarity (which returns empty for
  an empty query, and a fresh session has no opening context at all — taken
  literally, a query-driven seed ships NOTHING on the default boot, the exact
  case the continuity fix exists for). Selection: the store's HEAD records
  (not superseded), ranked by confidence × recency, capped by the main seed
  budget (a builder constant against `kMemoryInjectionTokenBudget`). It fires
  on BOTH a fresh start AND a resume. The digest records in the session KV,
  same auditability as the child handoff.
  *(MY CALL, builder check: this is a new READ-ONLY selection query over heads
  — the store's structure is untouched; the recall path already filters heads
  + ranks, so the machinery is adjacent. NOT a new store WRITE primitive.)*
- **The main seed carries FACT ENTRIES ONLY — no checkpoint (MY CALL, second
  builder check).** The subagent seed ships facts + the parent's checkpoint
  because the child has NO surface of its own — the checkpoint is its only
  window into the parent's compressed history. The main agent is the opposite:
  on resume its surface ALREADY ships the checkpoint (compaction commits it as
  a `user/message` replace node, `llama_client.cpp:2550-2570`, and the fold
  replays it), and a fresh session never has one. So a checkpoint in the main
  seed is either DUPLICATED (resume — the same text twice in every request) or
  ABSENT (fresh). The only argument for including it — a stable system-prompt
  copy surviving a FUTURE compaction that re-consolidates the surface copy away
  — is speculative, against a certain per-request token cost on a potentially
  large summary. Low-resource wins: facts only. `buildSeedSnapshot` takes the
  checkpoint as a parameter — the main path passes it empty; the subagent path
  is unchanged.
- **COMPLEMENTARY, not a replacement (operator ruling):** the seed at
  start/resume gives CONTINUITY (the direct fix for "the model thinks it's a
  fresh session"); the per-request `buildMemoryBlock` keeps TURN-RELEVANCE
  (similarity to the current query, token-budgeted). Both stay; the seed's
  guarantees become the form main-agent memory takes, the per-request
  selection stays the query-driven part.
- **Injection point (MY CALL, corrected per the builder check):** the seed
  text rides the system prompt as its own bounded, MARKED section, composed at
  start/resume. **The child dispatch path STRIPS that section.** Children are
  dispatched with the parent's COMPOSED system prompt
  (`setSystemPromptProvider` → `currentSystemPrompt()`), so without the strip
  every child would ship the parent's start-time seed PLUS its own
  task-selected seed — duplicated tokens in every child (a direct hit on the
  low-resource goal) and a change to child behavior. With the strip, the
  child's system prompt is EXACTLY today's (no seed section) — the truest
  reading of "subagent seed handoff unchanged." The strip is deterministic (a
  unique section header marks the bounds). Alternative considered: a committed
  synthetic first message — rejected, it would ride the compacted span and the
  transcript.

## What stays untouched (the inventory)

| Piece | State |
|---|---|
| `transcript_events` capture | automatic, unchanged |
| Trigger (growth + tool calls, `/distill`) | unchanged — now forces a deterministic pass |
| Ledger/watermark (`memory/distill` events) | unchanged |
| `memory_record` store (content-address, revision chain) | unchanged |
| LSH sketch + bands (`memory_sketch.h`) | unchanged |
| Per-request recall (`buildMemoryBlock`) | unchanged (complement) |
| Condense guards + scheduling | unchanged |
| `remember` tool (explicit KV + record dual-write) | unchanged |
| Subagent seed handoff | unchanged |

## What the bot contributed

Structurally: **nothing.** Every scaffold it pioneered is already in nexus —
ledger/watermark, guards, record store, seed snapshot. Its `MemorySeedWorker`
and `classifyDistillFacts` (normalize + UNIQUE dedup) remain prior art only;
the revision chain covers the same ground. The reference note
(`plans/reference-notes/qt-irc-test.md`) is updated to say so.

## Operator rulings (2026-12-30 conversation)

1. No remote model in the memory path — the distiller's flakiness is the
   ruling's cause.
2. Capture is automatic from the full history; no "save" tool call.
3. Distill is extraction, not generation; condense merges, it does not author.
4. High-precision over high-recall accepted (reliability over completeness).
5. The seed is COMPLEMENTARY to per-request recall (start/resume + per query).
6. The REA seed is already implemented — nothing to port from the bot for it;
   it is merely wired subagent-only today.
7. Ledger/watermark already exist in the agent — same for the guards.
8. This plan may be revised — it is the wax to start from, not a contract.

## Left to the builder

- The extraction pattern catalog: signal phrases per category, command/path
  normalization rules, the clause-extraction bounds.
- The confidence constants per tier; the merge similarity threshold; the topic
  canonicalization for supersede.
- The main-agent seed budget (the subagent's is 1024; the main agent's
  established-facts set may run larger against `kMemoryInjectionTokenBudget`).
- Test strategy: fixture-driven throughout — sample log spans → expected
  records; fixture manifests → expected condense actions; seed-wiring tests.
  **No live model anywhere in the suite.**
- Migration: existing LLM-distilled records STAY; new extractor-era records
  carry provenance `"extract"` (the LLM era keeps `"distill"`), so the garbled
  era is identifiable for any future audit/purge. No DB migration.

## Builder check (2026-12-30) — four load-bearing questions, all settled

A fresh reviewer read the doc and verified its claims against the tree
(`memory_capture.*`, `memory_condense.h`, `memory_sketch.h`, `seed_snapshot.h`,
`context_manager.*`, `subagent.cpp`, `agent.cpp`, `llama_client.cpp`). The
machinery the doc says "stays" all exists; the pieces it deletes are exactly
where it says. Four questions needed answers; each is settled inline above and
marked MY CALL:

1. **Main-agent seed query on a FRESH session** (a query-driven seed ships
   nothing — empty query → empty selection, and a fresh boot has no opening
   context). → Settled: the main seed is an **established-head set**
   (query-independent, heads ranked by confidence × recency), firing on fresh
   start AND resume; the per-request block stays query-driven.
2. **How condense "merge" executes** (the revision chain is WRITE-time only —
   no post-hoc link API — so "delete-old + add-new" was not executable). →
   Settled: condense is **DELETE-ONLY** (merge deletes the stale side; the
   newer record already exists; no adds, no updates — condense authors
   nothing). The store stays unchanged.
3. **Children inheriting the parent's seed section** (they ride the parent's
   composed system prompt → duplicate tokens + a changed child path). →
   Settled: the child dispatch **strips** the marked seed section, so the
   child's system prompt is exactly today's.
4. **Provenance of extractor-era records** (the migration story needs the
   garbled era distinguishable). → Settled: `"extract"` (LLM era keeps
   `"distill"`).

Everything else the reviewer raised was either explicitly delegated here or
resolvable from the doc's own enumeration (the prose tiers' source set; the
`MemoryCapture`→`LlamaClient` dependency drop; the stale distill-role startup
warning and the dead `memory_capture_role_fallback` key following the
existing "legacy key ignored with a warning" convention).

**A second reviewer** (dispatched fresh after a server restart orphaned the
first; it read the PRE-resolution doc) independently converged on Q1 and Q2 —
confirming the established-head seed and the delete-only condense — and raised
two more, both settled above as MY CALL: **the main seed carries fact entries
only** (the checkpoint would duplicate the resumed surface's replace-node, a
certain per-request cost against a speculative durability benefit), and
**merge auditability rides the backup, not `prev_digest`** (a delete-only
merge sets no chain link; `linkRevision` is the named future seam, refused
now).

## Deferred layer — the three-tier model candidates (recorded 2026-12-31)

CONDITIONAL, not committed: this layer activates only if the deterministic
distill/condense underperforms — the deterministic pipeline lands first as the
baseline to evaluate against. NVIDIA's guidance for the direction: a
**task-dependent multi-model approach** — a decision model, a small fast task
model, and a large main model. The three named candidates map onto the two
acknowledged deterministic weaknesses:

| Role | Candidate | Memory fit |
| --- | --- | --- |
| Decision | Nemotron 3.5 Decision 8B — structured judgments (choice / yes-no probability / rubric scores), NO text generation | **Condense judgment** — contradiction detection (the deterministic decider's acknowledged weakness; sketch similarity catches near-duplicates but cannot reason about contradiction), supersede/durability classification |
| Small fast task | Nemotron 3.5 Lightning 30B-A3B — small generative model | **Distill generation** — nuance recovery the extractor's recall ceiling misses (paraphrase, cross-turn synthesis); also the other lightweight generative subtasks |
| Large main | Nemotron 3.5 Super VL 120B-A12B | **Main agent loop** — the primary chat/tool model tier |

Cards:
- https://build.nvidia.com/nvidia/nemotron-3.5-decision-8b/modelcard
- https://build.nvidia.com/nvidia/nemotron-3.5-lightning-30b-a3b/modelcard
- https://build.nvidia.com/nvidia/nemotron-3.5-super-vl-120b-a12b/modelcard

Note on ruling 1 ("no remote model in the memory path"): that ruling targeted
the GENERATIVE distiller's flakiness class (prose-vs-JSON, replies landing
outside `content`). A decision model's output is structured by construction,
so hosted-vs-local is a genuine option for that leg rather than an inherited
prohibition; the generative leg would be re-evaluated on its own terms.
Decision-8B is locally servable too (~17GB BF16 / ~7GB NVFP4, 128K context,
Ampere+). Any activation gets its own design — this section records the
candidates and the shape, not an implementation plan.

## Coordination note

The memory G* work is being implemented concurrently in this tree by the live
agent. This doc supersedes the LLM-distill/condense DIRECTION of that work;
the pieces it lands that survive this design (store, bands, guards, scheduling,
review surface) are unaffected. Sequence the extractor work against the
in-flight WIP, not through it.