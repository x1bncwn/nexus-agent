#ifndef NEXUS_HTTP_RETRY_H
#define NEXUS_HTTP_RETRY_H

#include "api_key_rotator.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>

namespace nexus {

// Outcome of a single HTTP attempt. The retry driver uses this to decide
// whether to stop, rotate+retry, or sleep+retry.
enum class HttpAttemptOutcome {
  Success,
  NonRetryableError, // e.g. 400/401/403; do not retry
  ContextExceeded,   // 400 with a context-length overflow body — pruner/
                     // compact once, then retry ONCE (deepseek-harness
                     // overflow recovery, 2026-09-22): recoverable past the
                     // generic "do not retry" because the response IS the
                     // contract for trimming inputs.
  Retryable5xx,      // 500/502/503/504; backoff, no key rotation
  RateLimited429,    // rotate key (or sleep if pool exhausted)
};

bool isContextLengthOverflow(long httpCode, const std::string& body);

struct HttpAttemptResult {
  HttpAttemptOutcome outcome;
  long httpCode = 0;
  std::string retryAfterHeader; // raw header value (may be empty)
  std::string body;
};

// Exponential backoff for 429s where the origin did NOT send Retry-After
// (NIM's typical behaviour — its 429 body is just
// {"status":429,"title":"Too Many Requests"} with no rate-limit hints; see
// LlamaClient probe 2026-08-10). Probe data: 60-request burst produced
// ~23% 429s and most recovered within seconds because NIM's limiter is a
// sliding-window concurrency cap, NOT a fixed cooldown. A flat 15s (the
// prior kFallbackRetryAfter) was both too conservative on the first retry
// (NIM's window likely already cleared) and under-decorrelating under
// kMaxInflight=4 (concurrent 429s would all wake together and collide again
// at the next sliding-window tick).
//
// Shape (raised 2026-08-10): 2s, 4s, 8s, 16s, 32s, then 60s cap. The prior
// 1s..30s curve let 4 concurrent requests burn all 4 keys from 4 accounts
// and re-collide at every sliding-window tick. Doubling the first-step wait
// lets NIM's window clear fully before the first retry, and the 60s ceiling
// gives deeper retries more headroom than the parallel 5xx backoff (30s).
// ±20% jitter decorrelates wake-ups so 4 concurrent requests that 429
// together wake at distinct offsets and don't re-collide at the next window
// tick. Exposed here so both the sync path (driveHttpRetry) and the async
// path (stepInflight's AwaitingRetryBackoff entry in llama_client.cpp) reuse
// one shape — single source of truth for the fallback backoff curve.
std::chrono::milliseconds backoffFor429(std::size_t attemptIndex);

// Exponential backoff for transient transport/5xx retries (1s, 2s, 4s, ...
// capped at 30s) — the retry driver's shape, exposed for the async
// engine's transient-transport backoff passes (single source of truth).
std::chrono::milliseconds backoffFor5xx(std::size_t attemptIndex);

// THE ASYNC ENGINE'S RETRY BUDGET (2026-11-20). The async engine does not
// run driveHttpRetry (that driver owns the sync path): once its provider
// pool is exhausted it parks the request on backoffFor429 and retries
// forever. The live 2026-11-19 run proved the cost — one child request
// retried the same reqId for 93 minutes (19 retryable responses) and the
// parent's turn waited on it. A retry budget is a WALL CLOCK (the failure
// was time, not attempts) plus an attempt backstop (a fast origin cannot
// spin the pool). Exhaustion is an honest error envelope, never silence.
inline constexpr std::chrono::seconds kAsyncRetryBudget{300};
inline constexpr int kAsyncRetryAttempts = 16;

/// TRUE when the request's 429/5xx retries must stop: the wall clock has
/// spent the budget or the attempt backstop is reached.
inline bool asyncRetryBudgetExhausted(
    int attempts, std::chrono::steady_clock::duration elapsed) {
  return attempts >= kAsyncRetryAttempts || elapsed >= kAsyncRetryBudget;
}

// Drives the retry policy for an HTTP request against an API that may rate
// limit (429) and where we have a pool of interchangeable providers. Pure
// logic — the caller supplies the `perform` callable (which actually issues
// the HTTP request against the current provider's endpoint + auth) and a
// way to sleep.
//
//   perform(provider) -> HttpAttemptResult
//   sleepFor(duration)
//
// Returns the final HttpAttemptResult (the last attempt's body/code). The
// caller is responsible for setting CURLOPT_URL + Authorization from the
// supplied Provider before each perform call.
//
// Policy (this is the bug fix):
//   - On 429 with a non-trivial provider pool: rotate to the next provider
//     and retry IMMEDIATELY (no sleep). Continue until either success or
//     every provider has been tried once since the last reset.
//   - When the pool is exhausted: sleep for Retry-After (capped), then
//     resume rotation. Cap total attempts at `maxAttempts` so we never loop
//     indefinitely waiting.
//   - On retryable 5xx: exponential backoff (1s, 2s, 4s, ...), no provider
//     rotation. Counts toward maxAttempts.
//   - On non-retryable error: stop immediately.
//   - On success: stop immediately. Caller must reset() the rotator and
//     call advanceForNextRequest() to round-robin the next request's
//     starting provider.
HttpAttemptResult driveHttpRetry(const std::function<HttpAttemptResult(const Provider& provider)>& perform,
                                  ApiKeyRotator& rotator,
                                  const std::function<void(std::chrono::milliseconds)>& sleepFor,
                                  std::size_t maxAttempts = 4,
                                  std::chrono::milliseconds fallbackRetryAfter = std::chrono::milliseconds(5000));

} // namespace nexus

#endif // NEXUS_HTTP_RETRY_H
