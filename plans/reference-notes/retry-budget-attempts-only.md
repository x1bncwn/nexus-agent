# The retry budget is attempts-only (the wall clock was the wrong instrument)

**Status:** implemented 2026-12-21 (the operator's live findings, session
`s-20261220-165849`, log `nexus-agent-1797819615.log`). Full clean gate
pending at the time of writing — see the ledger.

## The incident (2026-12-21 07:03–07:08, the operator's live run)

```
07:03:47  504 (empty body) → retryable, disposition=cooldown
07:08:58  504 (empty body) → retryable → RETRY BUDGET EXHAUSTED
          (attempts=2 over 311s); the request was abandoned
```

The 300 s wall-clock retry budget (added 2026-11-20 for the 93-minute
incident) counted each attempt's WIRE TIME. NVIDIA's gateway holds a hung
request ~5 minutes before answering 504 with an empty body — so TWO
attempts consumed the entire budget and the engine abandoned a live
stepped-backoff retry that had climbed exactly ONE 2 s step. The operator:
"its supposed to be a stepped backoff retry, not a hard limit";
"we arent trying to interrupt live agents work".

## The reshape: attempts-only (`src/core/http_retry.h`)

- `asyncRetryBudgetExhausted(attempts)` — the wall clock is GONE
  (`kAsyncRetryBudget` deleted; the cooldown's remaining-budget clamp with
  it). The 16-attempt backstop is the only limit.
- Why the backstop alone still catches the ORIGINAL pathology: the
  2026-11-19 incident was 19 retryable responses on one reqId — caught at
  16. A fast origin spins ATTEMPTS (the backstop), not the clock.
- `NEXUS_TEST_RETRY_ATTEMPTS` — the test seam (the
  `NEXUS_TEST_SHELL_TIMEOUT_S` pattern), read PER CHECK so an engine test
  sets a small cap before driving the engine with no call-ordering care.

## The second defect the incident exposed: stale pool exhaustion

The operator's run had lost DNS overnight (suspend/wake — "Could not
resolve hostname" at 00:07 and 03:38). Each CURL error drove the
transient-transport path → `onRateLimited()` → 5 rotations →
`triedSinceReset_` hit the 3-provider ceiling. The MORNING 504s then got
`disposition=cooldown` on their FIRST call — the rotator's exhaustion
state was hours stale and the (healthy) other providers were never tried.

**Fix:** the backoff re-arm (`stepAwaitingRetryBackoff`) calls
`perRequestRotator->reset()` — a cooldown slept a full retry ROUND, so the
round reopens (the cursor survives the reset: it moved past the
last-failed provider at the exhaustion wrap). Pinned by
`test_reset_reopens_the_round_after_exhaustion`.

## The third defect: the error close stranded the steer

The operator steered ("c'mon man, get it together") while the turn's
request was in flight; the request died with the budget error; the error
close ended the turn with the steer UNCONSUMED — it sat in the queue until
the operator's NEXT prompt ("CONTINUE") drained it at that turn's
boundary. The sibling close sites (async-cancel, clean final,
finalStepNoTools, abort) all drain-and-re-arm ("NEVER CLOSE ON AN
UNCONSUMED STEER") — the ERROR closes were the last gaps.

**Fix:** `LlamaClient::keepOpenForSteers(req, errorText)` — called at ALL
five response-cycle error closes (the budget exhaustion, the CURL
no-response close, the hard-bail HTTP error, the empty-choices parse
failure, the tool-loop body cap): the error becomes the ASSISTANT ECHO in
the context, the pending steers become the next user messages
(`drainSteers` persists them to the typed log and echoes them to the UI),
and the request re-arms ONCE (BuildingBody, fresh nudge budget). Bounded
by construction: the drain empties the queue, so a re-armed attempt that
fails the same way closes with the queue empty — one extra attempt, never
a loop.

Left WITHOUT the drain, on purpose:
- the `bad_alloc`/exception unwinds (an allocation failure must not
  allocate more);
- the pre-flight init failures (no providers configured, curl_easy_init) —
  the turn breaks before any provider interaction; a re-arm would hit the
  same wall (the drain there would waste one cycle and still close).

**Pin:** `tests/test_steer_error_close.cpp` — a fake server answers 504
three times (the gateway shape) then the 200 answer; the steer is queued
behind a barrier while attempt 1 is in flight; `NEXUS_TEST_RETRY_ATTEMPTS=3`
reaches the error close in ~2 s. RED verified with the drain disabled
(probe): 3 requests, the steer stranded, the error as the final reply.
GREEN: 4 requests, the re-armed body carries the steer AND the error echo,
the reply sink fires the answer, the busy edge closes.

## The stall that wasn't (explained: a concurrent session)

The first ~24 runs of `test_steer_error_close` produced TWO stalls (logs
`nexus-agent-1797884530.log`, `nexus-agent-1797886002.log`): the engine
parked at the cooldown (or the re-arm) and the backoff sweep NEVER fired —
no attempt 3, no budget warning, the lane never drained, the wait slept
until the test's teardown (52 s). Every static path re-arms.

**Explained, not an engine bug:** a LIVE AGENT SESSION was editing
`src/core/llama_client.cpp` CONCURRENTLY (the audit's P1-3 setModel
restructure — exactly lines 535-576), rebuilding the same binaries while
the test looped. The concurrent edits also produced the phantom
`sDefaultCatalogResolver` compile error (their mid-rename state) and the
"stale binary" behavior. After their work settled: 30+ consecutive clean
runs. The instrumented probes (sweep / wait-budget / lease-held-count)
are REMOVED from the shipped tree; the lease diagnostics they needed
(`ApiKeyRotator::leaseHeldCount()/leasePoolSize()`) are KEPT. The failing
logs are preserved as the record of the overlap.
