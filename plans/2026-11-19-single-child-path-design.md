# The single child path — design (2026-11-19)

Status: proposed. Direction ruled by the operator (2026-11-19): **"we should
unify into a single path."** Approach A chosen by the operator. Builder
check completed; the operator's remaining decision (the child's context
channels) is recorded in §4.

## Intent

Every subagent child must drive **the same engine as the parent**: the async
curl-multi state machine over the typed session log (`session_events` → the
fold → the projection). Today the sequential child
(`SubagentRunner::run()` → `LlamaClient::generate()`) drives the legacy sync
engine, which reads and writes the deprecated `conversation_history` table.

The seed handoff (spec §6) is a typed `user/message` event in the child's
log. The sync engine never reads the log, so **the sequential child never
receives the parent's durable facts**. Live proof (2026-11-19): the child's
request shape was `msgs=2 roles=[system,user] seed=absent` — the child
answered only by running its own tools. The parallel and background children
(async engine) do receive the seed.

## Why now

- The plans already specify one engine: P3's design — children drive the
  same async machinery, "N == 1 → identical to today's `run()`"; the
  compaction audit §2.6 — "unify the sync and async gate paths"; the
  curl-multi design — "ONE engine".
- Every behavioral fix (the per-request compaction gate, the transport
  guards, the native pairing) must land twice while two engines exist. The
  sync engine already lacks the per-request gate (audit 2.6, deferred as M5).
- Phase 3's plan claims `conversation_history` is no longer written. That is
  false while the sync engine lives — it writes the table on every turn.

## Goals

- **G1 — One child engine.** Single foreground, parallel wave, and
  background children all drive the async engine (`beginTurn` + the
  external-drive pump).
- **G2 — The seed rides.** Every child's first request carries the seed
  when the parent has durable facts or a checkpoint (typed log → fold →
  projection). An empty parent legitimately ships no seed (`seed=absent`) —
  the seed text is empty by contract (`seedPromptText`), and no empty seed
  event is written.
- **G3 — The table leaves the engine path.** No child reads or writes
  `conversation_history`; it remains a read-only archive.
- **G4 — Structured, no scraping.** The request-shape log reports the seed's
  identity (format / facts / digest / checkpoint) from structured projection
  fields — never by matching message text.
- **G5 — The sync engine is deleted.** `LlamaClient::generate()` and its
  test dependence go; the coverage that still matters moves to the async
  path.
- **G6 — Proven.** The clean gate is green, and a live single-child run
  shows the seed in the child's request. The live proof's precondition: the
  parent carries facts (this store has 17 operator + 12 distilled records).

## Non-goals

- The `subagent` tool plugin remains (manual-envelope providers execute
  tools through it). After this change it delegates to the same wave
  machinery.
- The engine shim's `>= 2` same-round grouping stays as-is. It is an
  optimization; both dispatch routes are the same engine after this change.
- `generateRaw()` / `doRawGenerate()` (the distiller, the compaction
  summary) are untouched.
- Wave semantics (bounded parallelism, cancel, depth, token budgets) are
  unchanged.
- No migration, backfill, or seed-format changes.

## Anti-goals

- A second engine reappearing (any new sync turn loop).
- Inferring structure from message text anywhere on this path.
- Changing the seed's snapshot format, caps, digest, or ledger (spec §6).
- Touching `conversation_history` rows (read-only archive).

## Constraints

- The operator's live app runs on this tree; nothing is committed.
- Pumping happens on the parent's worker thread — the same thread the
  parallel wave already uses. No new threads, no mailbox admission.
- A child session always starts fresh (`prepChildSession`); its turns live
  in the typed log, so the fold path always applies to children. There is
  **no legacy-row fallback** — `conversation_history` is an archive; a
  session with no events ships the system prompt + the task.
- The child's tool manifest (`tools/child-tools.json`), lane wiring, and
  permission forwarding are unchanged.
- Doxygen comments; 2-space indentation; the house style.

## Approaches

**A — `run()` delegates to the wave machinery (N = 1). CHOSEN.**
`run()` builds the same `ChildRequest` the parallel wave uses and returns
the wave's result. One child engine everywhere; the seed rides the typed
log; the deprecated table leaves the child path; ~100 lines of duplicated
child-client construction die; then the dead sync engine is deleted.

**B — Teach the sync engine the log. REJECTED.**
It would have to read the fold *and* write its turns as typed events, or its
own history vanishes. That is a port that keeps two engines — against the
point of the work.

## The design

### 1. `run()` is a wave of one

`SubagentRunner::run()` keeps its input validation (context store, active
session, non-empty prompt) and builds a
`ChildRequest{description, prompt, model}`. It calls
`runParallel({req}, cancel)` with a local, never-set
`std::atomic<bool>`, and returns the first result's body. `runParallel`
already gates depth, builds the child (`beginChild`), drives it
(`pumpActiveTurn`), decodes the result, and emits the Settled event — one
implementation for all three child paths.

Diagnostics: `ChildRequest` gains an `origin` field (empty → `"parallel"`;
`run()` sets `"run"`), used for `prepChildSession`'s log tag so the child
session log still names the dispatch that created it.

Result shape: the wave's body — `Subagent '<desc>' completed. <desc> · N tok
in / M tok out\n\n<payload>` — becomes the single shape. The token line is
the documented P3 contract.

The `!ok` mapping: `run()` returns `{}` and sets `error` to the failed
result's body with a leading `"Error: "` stripped. The plugin's existing
`"Error: " + err` then yields exactly today's visible text for every
failure class (depth refusals, prep failures, bare `CURL error …` engine
faults) — no double prefix, and the UI's `"Error"`-prefix classification
keeps working.

### 2. The seed's structured descriptor

`prepChildSession` builds the seed event's payload with jsoncpp (the same
object it already writes), adding a structured member:

```json
{"role":"user","message":{"content":"<seed text>"},
 "seed":{"format":"nexus-seed-v1","facts":N,"checkpoint":true,
         "digest":"<sha256>"}}
```

`ProjectedMessage` gains `seedFormat`, `seedFacts`, `seedHasCheckpoint`,
`seedDigest`; `projectSurface` lifts them from `payload["seed"]` with
jsoncpp — structured data, never text matching. Pinned by
`tests/test_session_projection.cpp`.

### 3. The request-shape log reads the projection

`requestShapeSummary` takes the **shipped** `req.messages` (msgs count +
roles — the fold plus the appended task) and the projection's structured
seed descriptor, and prints
`msgs=N roles=[…] seed=<format> facts=N checkpoint=yes digest=<first 12> memory=<bytes|none>`
(or `seed=absent`). The async request-build seam passes both. The sync
path's log line dies with `generate()`.

### 4. Children get the seed only — no memory block

Operator's decision (2026-11-19): a child's context is the **seed + the
task** (spec §6). The async engine's `buildMemoryBlock` injection is
suppressed for child sessions — the seed already selects the same `"main"`
distilled records with the child's task as the query, and the KV channel
would duplicate them.

Mechanism: `LlamaClient::setMemoryInjection(bool)` (default on) — the
runner turns it off on every child client. A structured flag; no DB lookup,
no session-name heuristic. The child's shape line therefore shows
`memory=none` by contract.

### 5. The system node is protected by type

The child's log order is `[seed(user), system]` (the seed event is written
before `beginTurn` writes the system event) — pre-existing for parallel and
background children, now extended to every child. `selectCompactionSpan`
currently assumes the system node is index 0 and never compacted; a child's
system node at index 1 could enter the span, and the replacement would
shadow it — violating the spec's invariant ("the system prompt is the FIRST
surface node and is never inside a replaced range"; the wire is unaffected
only because the builder always ships the composed system prompt).

Fix (refined during planning): correct the **order** — `prepChildSession`
writes the `system/message` event before the seed event — so the system
node is index 0 for every child and the selector's invariant holds
unchanged (no selector code change; `selectCompactionSpan` stays as it is).
Pinned by the child-session test (`tests/test_subagent.cpp`).

### 6. Delete the sync engine

Remove `LlamaClient::generate()` (`src/core/llama_client.cpp` 1910–3087),
its declaration, and any helper only it used — verified by a post-deletion
compile and a grep. `performWithRotation` stays: the raw one-shots
(`doRawGenerate`) use it.

Consequences recorded deliberately:
- The rate-limiter **pre-flight** dies with it (`checkRateLimit` was called
  only by the sync path; the async path records actual usage and handles
  429s — a pre-flight sleep would stall the whole curl-multi loop).
  `estimateRequestTokens` and `tests/test_rate_limit_estimate.cpp` go with
  it (dead). The limiter stays as bookkeeping (`recordUsage`,
  `handleRateLimitResponse`).
- The sync path's request-shape log line dies with it.

Tests: `test_nudge_recovery_executes_the_tool_call` moves to the async
engine (`beginTurn` + pump); the sync-vs-async parity case drops its sync
leg; `test_subagent`'s child coverage rides the wave.

### 7. Settled-event parity

`runParallel`'s Settled `ChildEvent` gains `description` and `background`
(the fields `run()` and `runBackground` already set), so a single child's
lane label never falls back to the session id.

### 8. Verification

- RED→GREEN first: the projection's seed fields; the request-shape
  summary's structured seed line; a `run()` case against the fake SSE
  server asserting the child's request dump carries the seed's user
  message and the child's system prompt carries no memory block.
- The selector pin: a surface with the system node at index 1 keeps it out
  of the span.
- The clean gate green (the full suite, new cases included).
- Live: one single subagent prompt against NIM. The child's
  `[request-shape]` line names `seed=nexus-seed-v1 facts=N digest=…`; the
  dumped request's messages carry the seed; the child's answer uses it.

## What's left to the builder

- Where `requestShapeSummary` lives (it can stay file-local in
  `llama_client.cpp`; the projection type is already available there).
- Whether `run()`'s local cancel atomic should be wired to a runner-level
  cancel state (there is none today; the parallel wave receives the
  engine's `cancelRequested_`).
- The exact test relocation mechanics.
