# The OpenRouter 429: no Retry-After by design — honor X-RateLimit-Reset

**Status:** implemented 2026-12-22 (the operator's live-agent stall
report; session `s-20261222-094932`, log `nexus-agent-1797950972.log`:
83× 429 from `openrouter.ai`, every one `retry_after=0s`).

## The investigation (bounded live probe, the operator's own account)

The operator: "its connected through openrouter and hits 429 but there is
no Retry-After time value shown, we need to see if its sending one."

A bounded probe (12 tiny requests, stop at the first 429 — it came on the
FIRST one) against the live model `~z-ai/glm-latest:free`:

```
HTTP/1.1 429 Too Many Requests
X-RateLimit-Limit: 50
X-RateLimit-Remaining: 0
X-RateLimit-Reset: 1797984000000      ← epoch ms, ~9h out (the UTC rollover)
(no Retry-After header)
body: "Rate limit exceeded: free-models-per-day. Add 10 credits…"
```

**The answer: OpenRouter does NOT send `Retry-After` on these.** Their
docs make it a policy table: per-IP burst limits → yes; free-model/daily
key-management limits → **no** (X-RateLimit-Reset yes); new-account → no;
provider inference limits → "only when every provider tried sent one".
The live agent hit the **free-model daily quota** (50/day, `Remaining: 0`)
— the class that never carries Retry-After. Our capture was correctly
wired (the curl `HEADERFUNCTION` + `HEADERDATA`, case-insensitive);
`retry_after=0s` was the truth, not a parse failure.

## The gap: we ignored X-RateLimit-Reset

The docs' decision order: (1) Retry-After if present; (2) **else
X-RateLimit-Reset (epoch ms) — wait until then**; (3) else exponential
backoff with jitter. The engine implemented (1) and (3) — and skipped
(2): a daily-quota 429 fell to the 2 s..60 s curve, the request hammered
the whole 9-hour window, and the attempts backstop (16) ended it with the
generic "try again in a moment" — no hint of WHY or when.

## The fix (`src/core/http_retry.h`, `llama_client.{h,cpp}`)

- **`RetryHeaderCapture`** — the header callback now captures BOTH
  `Retry-After` and `X-RateLimit-Reset` (one userptr struct; the sync path
  fills the same capture via `buildAndStartAttempt`).
- **`parseRateLimitResetMs` / `resetWaitMs`** (pure, pinned in
  `tests/test_http_retry.cpp`): epoch-ms parse; the wait = reset − now,
  clamped to `[0, kRetryWaitCapMs]` (120 s — the same ceiling
  `parseRetryAfter` enforces, so a pathological value cannot park for
  hours). A reset in the past → 0 (retry now); garbage → nullopt (the
  curve).
- **The cooldown site** honors the docs' order: Retry-After first, THEN
  the reset wait (server-directed — it does NOT advance the backoff
  index; the attempts backstop still bounds the loop), THEN
  `backoffFor429`.
- **The log** gained ` reset_in=Ns` on every retryable line (compact).
- **The honest envelope** now carries the reset when known: "… the
  rate-limit window resets in 8h52m" — for a DAILY quota that beats
  "try again in a moment" by a mile.

## Consequences for the operator's live run

- The daily quota (50 free requests/day) is exhausted until the UTC
  rollover — no retry can succeed before it. Add 10 credits (or wait for
  the rollover) — the error message now says exactly that.
- With the fix, a per-minute rate-limit reset (seconds-to-minutes) is
  honored precisely instead of curve-pacing.
