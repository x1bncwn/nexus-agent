#ifndef NEXUS_HTTP_RETRY_H
#define NEXUS_HTTP_RETRY_H

#include "api_key_rotator.h"

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <optional>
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
  // The X-RateLimit-Reset header value (epoch ms; empty when the server
  // did not send it — the OpenRouter finding, 2026-12-22). Captured by the
  // engine's header callback; the sync retry driver does not consume it yet
  // (driveHttpRetry waits on Retry-After only).
  std::string rateLimitResetMs;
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

// THE ASYNC ENGINE'S RETRY BUDGET (2026-11-20; ATTEMPTS-ONLY since the
// operator's 2026-12-21 ruling: "its supposed to be a stepped backoff
// retry, not a hard limit" — "we arent trying to interrupt live agents
// work"). The async engine does not run driveHttpRetry (that driver owns
// the sync path): on 429/5xx it rotates through the pool and parks on the
// stepped backoff curve, and without a bound it retried forever — the live
// 2026-11-19 run kept one child request retrying for 93 minutes (19
// retryable responses) while the parent's turn waited on it.
//
// The ORIGINAL budget was a 300 s WALL CLOCK plus an attempt backstop. The
// wall clock counted each attempt's WIRE TIME, and that was the wrong
// instrument: a gateway that answers 504 after ~5 minutes on the wire
// burned the whole budget in TWO attempts and abandoned a live
// stepped-backoff retry (the operator's 2026-12-21 incident: "2 attempts
// over 336s; the request was abandoned" — the backoff had climbed exactly
// one 2 s step). The budget is therefore the ATTEMPT BACKSTOP only: the
// 93-minute incident was 19 retryable responses — caught at 16 — and wire
// time never kills a retry again. The backoff curve's own caps (60 s for
// the 429 shape, 30 s for the 5xx shape) bound the sleeps.
inline constexpr int kAsyncRetryAttempts = 16;

/// THE TEST SEAM (the NEXUS_TEST_SHELL_TIMEOUT_S pattern): an engine test
/// that must reach the retry-budget error close quickly sets a smaller
/// attempt cap. Read PER CHECK (no latching — a test binary sets the env
/// before driving the engine and needs no call-ordering care).
inline int asyncRetryAttempts() {
  if (const char* env = std::getenv("NEXUS_TEST_RETRY_ATTEMPTS")) {
    char* end = nullptr;
    const long v = std::strtol(env, &end, 10);
    if (end != nullptr && *end == '\0' && v > 0) return static_cast<int>(v);
  }
  return kAsyncRetryAttempts;
}

/// TRUE when the request's 429/5xx retries must stop: the attempt backstop
/// is reached. There is NO wall clock — the attempts are the only verdict.
inline bool asyncRetryBudgetExhausted(int attempts) {
  return attempts >= asyncRetryAttempts();
}

// The TRANSIENT-TRANSPORT retry budget (the async engine's curl-error
// path — llama_client.cpp's stepInflight): the production default is 10,
// the SAME bound the sync driver's kMaxAttempts carries (the log's
// "attempt N/10"). THE TEST SEAM (the NEXUS_TEST_RETRY_ATTEMPTS key ✓,
// the asyncRetryAttempts pattern ✓): an engine test that drives a DEAD
// endpoint must not burn the full backoffFor5xx curve (1+2+4+8+16+30×4
// ≈ 181s of sleeps — the subagent failure-isolation pin cost ~190s per
// run until this seam). Read PER CHECK (no latching ✓); garbage or
// non-positive → the production default ✓.
inline int transportRetryAttempts() {
  if (const char* env = std::getenv("NEXUS_TEST_RETRY_ATTEMPTS")) {
    char* end = nullptr;
    const long v = std::strtol(env, &end, 10);
    if (end != nullptr && *end == '\0' && v > 0) return static_cast<int>(v);
  }
  return 10;
}

// ---------------------------------------------------------------------------
// THE RATE-LIMIT RESET (the operator's OpenRouter finding, 2026-12-22).
// ---------------------------------------------------------------------------
// A live 429 probe (bounded, loopback-free — the operator's own account)
// proved OpenRouter does NOT send Retry-After on free-model/daily limits
// (their docs: only per-IP burst limits and "every provider returned a hint"
// carry it) — it sends X-RateLimit-Reset (epoch MILLISECONDS) instead. The
// engine ignored it and hammered a 9-hour daily window with the 2s..60s
// curve. The docs' decision order, which this implements: Retry-After first
// (parseRetryAfter, capped), THEN X-RateLimit-Reset (below), THEN the
// stepped backoff curve.

/// The response headers a 429/5xx retry cares about. The curl header
/// callback fills BOTH (case-insensitive match); a header the server did
/// not send stays empty.
struct RetryHeaderCapture {
  std::string retryAfter;        ///< the Retry-After header value
  std::string rateLimitResetMs;  ///< the X-RateLimit-Reset value (epoch ms)
};

/// The cap on a server-directed wait (Retry-After AND X-RateLimit-Reset):
/// 120 s — the same ceiling parseRetryAfter enforces, so a pathological
/// header value cannot park a request for hours. A DAILY quota (the reset
/// hours out) is capped to this, retries against it, and the attempts
/// backstop ends the loop with the honest envelope — the log carries the
/// true reset time.
inline constexpr long long kRetryWaitCapMs{120'000};

/// CONNECTION HARDENING (item 5, work queue 2026-12-31): curl options for
/// resilience to connection loss and reconnection (WiFi -> 5G, IP change
/// mid-stream). Set on every easy handle via performWithRotation's static
/// setopts. These sit alongside the three runtime guards
/// (zombie-SSE LOW_SPEED, appdata watchdog, transient-transport rotate/retry)
/// — the guards detect and recover; these shorten detection time.

/// DNS cache TTL. curl defaults to 120 s; after an IP change a stale entry
/// makes every connect attempt fail until it expires. 60 s bounds the
/// connect-phase DNS/IP churn penalty to one minute.
inline constexpr long kConnectionDnsCacheTimeoutMs = 60000;

/// TCP keepalive: detect dead connections at the TCP layer instead of
/// waiting for application-level timeouts (60 s LOW_SPEED, 300 s overall).
/// Idle 60 s before the first probe, then probe every 5 s — a dead
/// connection is detected in ~15 s rather than minutes.
inline constexpr long kConnectionTcpKeepalive = 1L;
inline constexpr long kConnectionTcpKeepIdleSec = 60;
inline constexpr long kConnectionTcpKeepIntervalSec = 5;

/// Parse X-RateLimit-Reset (epoch MILLISECONDS — OpenRouter's shape:
/// "1797984000000"). Empty/garbage/negative → nullopt (the caller falls
/// to the backoff curve).
inline std::optional<long long> parseRateLimitResetMs(const std::string& v) {
  if (v.empty()) return std::nullopt;
  char* end = nullptr;
  const long long ms = std::strtoll(v.c_str(), &end, 10);
  if (end == nullptr || *end != '\0' || ms < 0) return std::nullopt;
  return ms;
}

/// The wait until an X-RateLimit-Reset, in milliseconds: reset - now,
/// clamped to [0, capMs] (a reset in the past → 0: retry now; a reset far
/// out is capped — the attempts backstop + the honest error bound a daily
/// quota, not an hours-long park). Garbage → nullopt.
/// @param nowEpochMs the current wall-clock epoch-ms (system_clock::now()).
inline std::optional<std::chrono::milliseconds> resetWaitMs(
    const std::string& resetMsValue, long long nowEpochMs, long long capMs) {
  const auto reset = parseRateLimitResetMs(resetMsValue);
  if (!reset) return std::nullopt;
  const long long diff = *reset - nowEpochMs;
  if (diff <= 0) return std::chrono::milliseconds(0);
  if (capMs > 0 && diff > capMs) return std::chrono::milliseconds(capMs);
  return std::chrono::milliseconds(diff);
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
