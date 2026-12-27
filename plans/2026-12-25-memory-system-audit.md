# Memory-system audit (2026-12-25) — current state + gap register

An audit of the memory system as it stands TODAY (the phase-4 redesign of
2026-11-16 has landed: KV + record store + LSH sketch index + the capture
distiller thread + the seed snapshot). It supersedes
`plans/memory-system-gap-analysis.md` (2026-10-25) — that document described
the PRE-redesign state; its gaps #1/#2 (compaction persistence), #3 (scope
split), #4 (no automatic capture) and #5 (KV hygiene, partially) have since
been addressed. Every claim below was verified against the named file/line on
2026-12-25.

## The system as built (inventory)

| Piece | Where | What |
|---|---|---|
| KV store (`agent_memory`) | `src/core/context_manager.cpp` (schema :133; set/get/list/delete :840-911) | the operator's EXPLICIT facts; default scope `"main"` |
| Record store (`memory_record`) | `context_manager.cpp` :432-533; schema :144-164 | content-addressed (`ev_`+sha256), frozen payload, revision chain via `prev_digest`, provenance/confidence/status |
| Banded index (`memory_band`) | `context_manager.cpp` :711-759; `memory_sketch.h` | 8 bands × 4 rows, CRC32 token-hash sketch, splitmix64 signs, seed 23 (Ghidra port); merge threshold 0.75, select threshold 0.15 (:402-418) |
| Budgeted injection | `ContextManager::buildMemoryBlock` :628-709, called from `llama_client.cpp` :3041-3057 | 16384-token budget (`kMemoryInjectionTokenBudget`), query = the turn's prompt; KV section (session scope then `"main"`, 32 rows each, internal keys filtered) + similarity-selected records; children opt out (`setMemoryInjection(false)`, `subagent.cpp` :639) |
| Capture distiller | `src/core/memory_capture.{h,cpp}` | dedicated thread, 5s poll; trigger = ≥5K tokens growth AND ≥3 tool calls; watermark = last `memory/distill` event's `coversSeq` (the log IS the watermark); all-or-nothing output gate; writes records to scope `"main"` with provenance `"distill"`; failure backoff 60s |
| Role pool | `provider_pool.h`, `llama_client.cpp` :1326-1366 | the distiller's call dispatches to `"role": "distill"` providers; no provider = honest refusal, span stays undistilled |
| Seed snapshot | `seed_snapshot.h`, `subagent.cpp` :134-174 | the child handoff: similarity-selected records (cap 64 entries / 16KB) + checkpoint, sha256-committed |
| Legacy migration | `context_manager.cpp` :778-819, called at `agent.cpp` :80 | one-time, idempotent, additive (KV rows stay) |
| Tests | `test_memory_sketch`, `test_memory_store`, `test_memory_capture`, `test_provider_pool`, `test_seed_snapshot`, `test_tools` (remember), `test_subagent` (seed/no-memory-block) | good coverage of the pure layers + the store + injection |

What the OLD gap analysis flagged as missing is now present: persisted
compaction boundaries (the `compactions` table), the scope split (the reader
reads BOTH session scope and `"main"`), an automatic capture path, a record
store with provenance/merge, and a token-bounded injection.

## The gaps, ranked

### G1 — The record store has NO lifecycle: nothing ever deletes or condenses (HIGH)

The 2026-10-26 condense port (`plans/2026-10-26-memory-distill-port.md` Task
3: `/condense` verb, watermark, destructive-action guard, backup veto) was
PLANNED but NOT PORTED — a grep for `DELETE FROM memory_record`,
`deleteRecord`, `condense` across `src/` returns zero hits (the only DELETEs
are the legacy KV's `deleteMemory` and `eraseSessionEvents`). Consequences:

- `memory_record` + `memory_band` grow monotonically for the DB's lifetime;
  a superseded revision stays in the band index forever.
- The distiller can only ever APPEND facts (the revision chain merges
  near-duplicates by similarity, but a CHANGED fact that falls below the 0.75
  merge threshold becomes a NEW record — the old wrong fact stays a head and
  keeps riding injections).
- Nothing prunes stale/confidence-weighted/resolved records. The injection's
  budget bounds what a REQUEST sees, not what the STORE accumulates (and the
  banded lookup scores a growing candidate set per request).

The store also has no per-scope cap, no eviction, and no operator-facing
review surface (no `/memory` list/forget command; `remember list` covers the
KV only, not records).

### G2 — The distiller's sync call can abort in-flight worker transfers via the shared cancel flag (HIGH, race)

`MemoryCapture::pass()` calls `LlamaClient::generateRaw` → `doRawGenerate` →
`performWithRotation` (llama_client.cpp :968). That path sets
`CURLOPT_TIMEOUT 300` (:989) but NO progress callback — the XFERINFO cancel
hook lives only in the ASYNC builder (`buildAndStartAttempt`, :768-775).
Meanwhile `Agent::stop()` (:832-839) calls `llama_->cancelCurrent()` to abort
the distiller's in-flight HTTP so the join does not wait out the timeout —
but the distiller's call cannot observe the flag, so the join actually waits
out the transfer: up to ~300s per attempt, and worse across attempts —
`driveHttpRetry` runs up to 10 attempts with 2s→60s sleeps, so a dead or
slow distill endpoint can hold the join for minutes past a single request.
The flag itself is correctly scoped: it is consulted ONLY through the
callback installed on the async path's own easy handles, so the sync raw
call is neither aborted BY nor harmful TO the worker's transfers — the
defect is purely that the documented "the cancel aborts the distiller's
in-flight request" guarantee does not hold for this call path.

> **CORRECTION (2026-12-26, G1 Task 9 — re-verified against the code, now
> PINNED):** the claim above is **WRONG** — the sync raw path DOES carry the
> cancel hook. `doRawGenerate` (:1438) → `performWithRotation` (:978) →
> `buildAndStartAttempt` (:1037) — and `buildAndStartAttempt` installs
> `CURLOPT_XFERINFOFUNCTION` **unconditionally** (:778-785: the callback
> returns 1 on `isCancelRequested()` → curl aborts with
> `CURLE_ABORTED_BY_CALLBACK`). The audit called `buildAndStartAttempt`
> "the ASYNC builder" and MISSED its call site on the raw path — it is the
> SHARED attempt builder. And `isTransientCurlResult` (:138-152) does NOT
> list `CURLE_ABORTED_BY_CALLBACK` → the abort is FATAL, not retried →
> `Agent::stop`'s `cancelCurrent()` aborts the distiller's in-flight call
> promptly → **the join IS prompt**. The guarantee holds; what was missing
> was the pin — `tests/test_raw_cancel.cpp` now guards it (a loopback
> accept-and-stall server + `generateRaw` on a thread + `cancelCurrent` + a
> bounded grace; a regression that removes the hook from the sync path or
> reclassifies the abort as transient turns the test red).

### G3 — The capture thread ignores the worker's cancel semantics and races the log's seq cache (MEDIUM)

`MemoryCapture::appendWatermark` writes through `ContextManager::appendEvent`
— the SAME typed log the worker writes. `appendEvent`'s cached
`nextSeq_`/conflict-retry path (context_manager.cpp :1149-1183) documents a
"2-writer posture" where BOTH writers are the same ContextManager instance
(its `dbMutex_` serializes rows), so the backstop works; but the capture's
write is not fenced to any session/turn boundary: a watermark event can land
between the worker's `user/message` event and its tool events, splitting a
span across two distill windows. Benign today (the watermark only moves
forward over whole-event seqs), but any future assumption of "the capture
never interleaves with the worker's writes" would be false. Worth a comment
at minimum; the cleaner fix is routing capture writes through the worker's
mailbox or a dedicated (non-surface) table.

Also: the capture's 5s `wakeCv_.wait_for` poll is a real timer — every
5 seconds it does at least one bounded `getEvents` read per live session.
Acceptable per the zero-CPU-idle rule (it parks in the wait), but the poll
cadence is NOT configurable (no config knob for the trigger either — see G5).

### G4 — Injection recall is similarity-only with a low floor; recency and confidence are weak (MEDIUM)

`selectRecords` (context_manager.cpp :588-626) ranks by sketch-cosine with a
0.15 threshold and no recency or confidence term; `buildMemoryBlock` then
re-sorts merged main+session records by CONFIDENCE only (:678-683) — the
similarity ordering computed a moment earlier is thrown away. A query whose
tokens happen to collide with many records (band bucket collisions are
common at 8×4) can fill the budget with 0.15-similarity facts while a
recent, high-confidence, relevant fact with a reworded phrasing is
out-ranked. (The budget walk itself is sound: a too-big candidate is skipped
with `continue`, not `break` — a smaller one may still fit.) The
KV section's 32-rows-per-scope cap is applied BEFORE the internal-key filter,
so a scope crowded with `usage.*`/`subagent.*`/`seed.*` rows can push real
facts past the row cap unseen (the filter runs inside `addRow`, after the
LIMIT-32 SELECT — verified at :651-667 + :861-866).

Related wart: `selectRecords`' budget check counts `fact.size() +
payload.size()` for the CANDIDATE (:619-620) but `buildMemoryBlock` re-estimates
the line itself (:691) — double budgeting, inconsistent estimates; the
payload is never actually injected, so the record budget is charged for text
that never ships.

### G5 — Capture trigger is not configurable; no manual "distill now" (MEDIUM-LOW)

`CaptureTrigger{5000, 3}` is a hard-coded default; `setTrigger` exists
(memory_capture.cpp :72) but has ZERO callers in `src/` — the config seam
(`inference.memory_capture` bool only, config.cpp :291) exposes the on/off
switch but not the knobs, and there is no `/distill`-style verb to force a
pass over the current session. An operator who wants denser or sparser
capture must rebuild.

### G6 — The distiller's raw call has no role-pool FALLBACK and no budget of its own beyond the shared 300s (LOW-MEDIUM)

`generateRaw` with a named role refuses when the pool is empty (correct,
honest) — but that means a misconfigured operator gets SILENT memory loss:
the span is retried every 60s forever, logged WARN-only, with no Info row
surfaced to the UI and no fallback to the chat pool. There is also no way to
cap the distiller's call separately (it inherits `kMaxAttempts=10` and the
15s-fallback/60s-cap backoff — a dead distill endpoint can tie up ~7+
minutes of wall time per span before the 60s capture backoff even arms).

### G7 — `remember`'s dual-write can diverge: the record's payload/value vs the KV value (LOW)

`tool_remember.cpp` :40 writes the record fact as `key + ": " + value` but
the record's PAYLOAD as the bare `value` — while `migrateLegacyMemories`
(:813-815) writes the SAME fact text but the payload as `r.value` too, so
the two channels agree on fact text; however a record written by `remember`
with scope `"main"` and the SAME content in two sessions collapses to one
record id (content-addressed) whose `scope` column is whichever wrote FIRST
— `listRecords("main")` then misses a fact the model believes is session-
scoped, and `buildMemoryBlock`'s session-record section can double-list or
miss depending on write order. The KV row, by contrast, is per-scope. There
is also no record-level forget: `remember clear` deletes the KV row ONLY —
the record (and its band rows) lives on. The divergence is masked in the
injection (operator-provenance records are skipped in the record section at
:689) but NOT in the store: a cleared fact still rides similarity-selected
requests, and the band index keeps growing for it (G1).

### G8 — Sketch index details worth noting (LOW)

- The band index has no index on `memory_band.memory_id` (schema :159-164
  keys `(band,bucket,memory_id)`) — fine for the bucket lookups it does, but
  there is no path that finds a record's bands (needed for any future
  delete/condense — see G1).
- `sketchSimilarity` treats the vectors as weighted sets; two records that
  differ only by a negation ("use X" vs "never use X") share nearly every
  token hash and score high — the merge chain will happily "revise" a fact
  into its own opposite. The distiller's contract has no polarity guard.
- `encodeSketch`/`decodeSketch` are raw `memcpy` of `uint32_t` pairs —
  endianness-dependent storage. Harmless within one machine/DB, but a DB
  copied across architectures silently loses every sketch (the lookup then
  returns nothing — degraded, not corrupt).

### G9 — Observability gaps (LOW)

- The capture logs to the per-run log only; no Info row ever reaches the
  UI when a span is distilled, refused, or dropped by the gate (compare
  compaction, which has `setInfoSink`). The operator cannot see that memory
  capture is alive without grepping the log.
- `doRawGenerate`'s failure logs use the tag `"memory-seed"` (llama_client.cpp
  :1484, 1491, 1498, 1506, 1513) — a leftover from the seed-worker era; the
  compaction summarizer's failures are logged under the same misleading tag.
- No metric/counter for store size, injection hit rate, or how often the
  gate rejects a body.

### G10 — Subagent children never contribute to memory (LOW, by design but undocumented)

Children get the seed snapshot and `setMemoryInjection(false)`, and the
child-tools set has NO `remember` (verified: `tools/child-tools.json` has no
remember entry) — so a child's hard-won facts die with the child unless the
parent relays them. Fine as a ruling, but nothing in the docs says the
parent is EXPECTED to relay child discoveries; the capture thread only reads
the PARENT session's log, and the child's events land in the child's own
session scope, which the capture never visits (the watermark is per-session
and the capture follows only the UI session).

## Suggested order of work (not started — no code changes in this audit)

1. G1: a condense/delete path (the 2026-10-26 plan's Task 3 design is the
   port source: id-guarded actions, >50% destructive reject, backup veto —
   the veto rule already exists in `backupDatabase`).
2. G2: give the raw-call path a per-call cancel token (or set an XFERINFO
   callback bound to the capture's own flag) so shutdown joins promptly and
   worker transfers are never aborted by a background thread's flag.
3. G4: fold recency/confidence into the record ranking; filter internal keys
   BEFORE the row cap; charge the injection budget once.
4. G5+G6: config knobs for the trigger + a role-pool fallback policy + an
   Info row on every capture outcome.
5. G7+G9+G10: the remember dual-write reconciliation, the log-tag fix, and
   a documented parent-relay expectation for child discoveries.

## Verification trail

- `src/tools/plugins/tool_remember.cpp` :21-63 (dual write, clear=KV-only)
- `src/core/context_manager.cpp` :133-164 (schema), :420-428 (internal-key
  filter), :432-533 (rememberRecord), :535-626 (list/head/select),
  :628-709 (buildMemoryBlock), :778-819 (migration), :1149-1183 (appendEvent)
- `src/core/memory_capture.{h,cpp}` (whole files — trigger, watermark, gate,
  role dispatch, backoff, join contract)
- `src/core/llama_client.cpp` :768-775 (XFERINFO cancel — async only),
  :968-1169 (performWithRotation — no cancel hook, 300s timeout),
  :1326-1521 (generateRaw/doRawGenerate — role pool, "memory-seed" tags),
  :3041-3057 (the injection site)
- `src/agent.cpp` :80 (migration), :189-197 (capture construction),
  :617-623/:640-643 (setSession/startWithSession), :798-807 (start),
  :809-839 (stop — cancel+join order)
- `src/agent.h` :316-344 (member order: ctx_/llama_ before capture_ —
  destruction order is safe; the race in G2 is cancel semantics, not UAF)
- `src/core/provider_pool.h` (whole file), `src/core/http_retry.h` :1-60
  (backoff shape), `src/tools/subagent.cpp` :120-174 (seed), :595-640 (child
  client wiring), `src/core/seed_snapshot.h` :1-50
- `tools/tools.json` :135-169 (remember schema), `tools/child-tools.json`
  (no remember — grep count 0)
- Prior analysis: `plans/memory-system-gap-analysis.md` (2026-10-25,
  pre-redesign), `plans/2026-10-26-memory-distill-port.md` (the unported
  condense design), `plans/2026-11-16-*` phase-4 plans +
  `.superpowers/sdd/2026-11-16-phase4-capture-and-seed-plan/progress.md`.