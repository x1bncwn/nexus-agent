# The provider-pool lease (why every subagent landed on the same NIM key)

**Status:** implemented 2026-12-17 (Task 6 of the live-run-defects plan).
Full clean gate 80/80 GREEN (`build-cat`, includes the new
`provider_reservation` ctest). The 19 tracked plugin binaries are
byte-identical to the build tree (no plugin source changed).

## The live symptom

The operator's 2026-12-15 run: all six child lanes reported
`stream stalled (no data for 240s); all providers exhausted` while the
parent kept working. Six children, three keys — the stall should have
rotated, and it did not.

## The root cause (proved against the operator's DB, read-only)

**Each subagent child builds its OWN `LlamaClient`**
(`src/tools/subagent.cpp` `beginChild`) → each owns its OWN
`ApiKeyRotator` → **every rotator starts at pool index 0**. The rotator's
"advance to the next provider" contract was per-REQUEST on one client; it
was never per-WORKER across clients.

The read-only query (`sqlite3 "file:nexus-agent.db?mode=ro"` over
`session_events`, the `request/context` events per child session) proved
it: all six children `s-20261215-195700-sub-1..6` sent their requests to
**`nim-pool-2` simultaneously**. Six concurrent streams on one NIM key →
the 240 s `stall_timeout_s` budget elapsed with no visible data → the
rotate walked to `nim-pool-3`/`-4` only after every child had already
burned its budget on the same endpoint → "all providers exhausted" is the
honest report of a pool that was never actually shared.

**Pool correction (2026-12-17):** the chat pool is **3** providers —
`nim-pool-2/3/4` (the SAME `https://integrate.api.nvidia.com/v1` URL,
different keys). `nim-distill` is `role=distill` and is not part of the
assistant rotation. An earlier note said four; the config says three.

## The design: one process-wide lease per pool

- **`nexus::ProviderPoolLease`** (`src/core/api_key_rotator.{h,cpp}`): a
  held-set + hand-out cursor. `acquire(preferred)` hands out a FREE index
  (the caller's `preferred` when free — a 429 rotation's choice — else the
  next free from the cursor, which moves PAST the handed-out index so two
  workers never start on the same provider) or `kNoProvider` when the pool
  is saturated (the caller WAITS — the pool is the concurrency bound).
- **`sharedPoolLease(pool)`**: a process-wide registry keyed by the
  ordered (endpoint, key) pairs of the pool. **The MODEL is excluded from
  the key** — a model override must not fork the lease or the index
  mapping between clients breaks. Every `ApiKeyRotator` built from the
  same pool holds the SAME `shared_ptr<ProviderPoolLease>` → the
  reservation is shared across the parent AND all children.
- **The rotator delegates**: `acquireProviderIndex` /
  `releaseProviderIndex` / `isProviderHeld` forward to the lease;
  `setCurrentIndex` re-points the rotator's own view (the sync path's
  provider pick).

## The hold is WIRE-SCOPED

The provider is held only while the flight is on the wire: acquired at
`armAttempt`, released in the completion-pull right after
`curl_multi_remove_handle` — BEFORE the tool round, the nudge, the
backoff, the provider wait. Rationale: the lease governs ENDPOINT
OCCUPANCY; holding across a multi-minute tool execution would idle a
provider for no one's benefit. It is also REQUIRED for correctness: the
sync compaction summarizer runs on the dispatch-loop thread and must be
able to reach a provider while workers hold theirs.

Release points: both completion-pull paths, the pre-wait drain, the
backoff-sweep error paths, `handleAppdataExpiry`'s drain, `~LlamaClient`,
and both `processAsyncBatch` clear/shutdown points. **A client that dies
must never strand a provider in the lease.**

## Arm semantics

- **Normal arms pass `kNoProvider`** — the lease's process-wide cursor
  decides. This is the true round-robin the operator asked for ("it
  should advance to next provider index", "per worker wait till
  completion to rotate, this should not be the same for next agent").
- **429/stall rotation re-arms pass the rotated provider**
  (`req.perRequestRotator->currentKeyIndex()`) as the PREFERRED hint — the
  429'd provider must not be retried; the lease takes it when it is free.
- **Acquire/release go through the REQUEST'S OWN rotator**
  (`req.perRequestRotator`), never `keyRotator_` — a config reload
  mid-turn cannot make the release land in a different lease.

## The wait must re-check the pool (250 ms)

A request parked at `AwaitingProvider` waits for a RELEASE. The holder
may live in ANOTHER client (a child's own dispatch loop) — its socket is
not in THIS multi, so no curl socket can wake the waiter. The wait budget
is capped to 250 ms when any request is parked at `AwaitingProvider`
(the same safety cadence the subagent wave pump uses). NOT a busy-spin —
the loop sleeps in the wait. This is a "kick me again" case under the
2026-12-10 re-arm rule: it parks INSIDE `AwaitingProvider` (a real
phase), never outside one, and `stepInflight` returns false for it (the
pump's block-3 re-kick drives it).

## The one-provider exception

A pool of ONE keeps the old shared (unreserved) behavior: the rule is
about ADVANCING to the next provider index, and a single-provider pool
has no next index — reserving it would serialize the parallel subagent
waves against themselves. Discovered when `test_subagent` went RED
(5 failures — the overlap pins) under the first reservation build. The
exception is pinned by `test_single_provider_pool_is_not_reserved`.

## The sync path does NOT take the lease

`doRawGenerate` (the compaction summarizer) runs ON the dispatch-loop
thread — the thread that must service the other workers' sockets. Waiting
for a free provider there would DEADLOCK (the holders could never land).
The summary rides the pool the plain way (one extra request on an
endpoint that may also carry a worker's flight). Documented at
`compactedHistorySummary` in `src/core/llama_client.cpp`.

## RED → GREEN evidence

- **`tests/test_provider_reservation.cpp`** (end-to-end, NEW): two
  `LlamaClient`s over a 2-provider pool, two loopback servers that PARK
  replies. GREEN asserts provider-a served 1 AND provider-b served 1.
  RED verified by temporarily swapping `sharedPoolLease` for an
  unshared per-client lease → **A=1, B=0** (both flights on one provider,
  exactly the live defect) — then removed. Wired into BOTH the target and
  the `tests` DEPENDS custom target (a clean build leaves a test that is
  only `add_test`-ed "Not Run" — this bit twice).
- **`tests/test_api_key_rotator.cpp`** extended: distinct providers,
  release-for-next-worker, preferred-taken/skipped, held-observable,
  **cross-client sharing** (2 rotators from the same pool hand out
  different indices — this was RED before the lease), different-pool
  independence, cursor round-robin, the one-provider exception.
- Clean gate: **80/80 passed, 0 failed**.

## The test's own bug, found by the flaky gate (2026-12-19)

The first gate runs after the cosmetic edits caught
`provider_reservation` SEGFAULTING ~1 run in 5 (1/12 under gdb). NOT the
reservation — **the test's worker-spawn pattern**:

- The test handed each spawned child its Tid through a LOOP-LOCAL gate
  (`std::mutex` + `std::condition_variable` + `workerHasTid` declared in
  the `for` body): the child waited on the gate, the parent set the flag
  and notified right after `spawn()` returned, and the loop iteration then
  **DESTROYED the gate** — while the child could still be between
  "woken by the notify" and "re-acquired the mutex".
- The child then locked REUSED STACK MEMORY. Observed under gdb: the
  worker parked forever in `pthread_mutex_lock` on a MAIN-STACK address
  (the dead gate's slot), and main crashed inside `free()` — the child's
  writes into the reused frame corrupted a spilled heap pointer. Flaky by
  construction (a window of microseconds); -O0 under gdb never opened it
  (20/20 clean), -O2 opened it ~1/5.
- **THE FIX (the MessageQueue contract, operator-corrected): the child
  never depends on the spawner's return value — that belongs to the
  PARENT (send/stop). The child asks the SINGLETON for its own Tid:
  `concurrency::thisTid()`** (the mailbox already exists — spawn's bound
  lambda creates it BEFORE the parent is released, so a parent `send()`
  can never be lost). The gate is deleted outright.
- Verified: 40/40 standalone + 10/10 ctest + 25/25 gdb clean (the unfixed
  binary crashed 3× in ~50 equivalent runs). The production pattern
  (`Agent::start`/`Agent::run` — the child reads `inferenceTid_` through
  the captured `this`) is unaffected; this was test-only.

## Known acceptable limitation

The 429 re-kick loses its preferred provider across an
`AwaitingProvider` park (the pump's re-kick passes `kNoProvider`).
Accepted: the lease's cursor has already moved past the 429'd provider,
and the retry budget bounds the damage.

## The operator's immediate knob (no code)

`subagent.max_parallel` in `config.json` (now defaulting to 8, the
operator's 2026-12-13 ruling). With 3 providers, >3 concurrent children
will legitimately queue at the lease — that is the pool being the
concurrency bound, not a defect. Set 3 (or 4 with one worker held back)
to match the pool.
