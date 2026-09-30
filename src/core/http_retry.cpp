#include "http_retry.h"

#include <algorithm>
#include <random>

namespace nexus {

// Exponential backoff for 5xx + transient transport retries: 1s, 2s, 4s,
// ... capped at 30s. Exported (http_retry.h) — the async engine's
// transport backoff passes share the same curve.
std::chrono::milliseconds backoffFor5xx(std::size_t attemptIndex) {
  // attemptIndex is 0-based count of retries so far.
  long ms = 1000LL << attemptIndex;
  return std::chrono::milliseconds(std::min<long>(ms, 30000));
}

std::chrono::milliseconds backoffFor429(std::size_t attemptIndex) {
  // attemptIndex is 0-based count of pool-exhausted cooldown entries so far
  // (count of times we've entered AwaitingRetryBackoff OR the sync-loop
  // equivalent with no Retry-After hint available).
  //
  // Curve (raised 2026-08-10 after kMaxInflight=4 was observed burning all
  // 4 keys from 4 accounts — the prior 1s,2s,4s,8s,16s,30s-cap escalation
  // let 4 concurrent requests re-collide at every sliding-window tick of
  // NIM's limiter; by step 3 a request had spent 1+2+4+8=15s and 16 in-
  // flight attempts and STILL 429'd). New shape: 2s, 4s, 8s, 16s, 32s,
  // 60s cap — doubles the first-step wait (so the sliding window gets one
  // full clear before a re-attempt) and lifts the ceiling to 60s so deeper
  // retries don't bottom out at the same 30s as 5xx backoff. ±20% jitter
  // decorrelates the 4 concurrent in-flight requests so they wake at
  // distinct offsets and don't re-collide at the next window tick.
  long base = 2000LL << attemptIndex;
  long capped = std::min<long>(base, 60000);

  // Thread-local PRNG so we don't reseed per-call. std::random_device seeds
  // mt19937 once per thread; subsequent calls draw from the same engine (fast,
  // adequate decorrelation for kMaxInflight=4-scale concurrency).
  thread_local std::mt19937 rng{std::random_device{}()};
  std::uniform_real_distribution<double> jitter(0.8, 1.2);
  long jittered = static_cast<long>(capped * jitter(rng));
  // Clamp to [500ms, 60s] so a deep step × low jitter roll can't produce a
  // sub-500ms sleep (too short to actually back off anything) and the
  // jitter-up can't exceed the cap instants of time.
  jittered = std::max<long>(jittered, 500);
  jittered = std::min<long>(jittered, 60000);
  return std::chrono::milliseconds(jittered);
}

HttpAttemptResult driveHttpRetry(const std::function<HttpAttemptResult(const Provider& provider)>& perform,
                                  ApiKeyRotator& rotator,
                                  const std::function<void(std::chrono::milliseconds)>& sleepFor,
                                  std::size_t maxAttempts,
                                  std::chrono::milliseconds /*fallbackRetryAfter*/) {
  HttpAttemptResult last{HttpAttemptOutcome::NonRetryableError, 0, "", ""};
  std::size_t fiveXxRetries = 0;
  std::size_t fourXxPoolExhaustedRetries = 0;

  for (std::size_t attempt = 0; attempt < maxAttempts; ++attempt) {
    const Provider provider = rotator.currentProvider();
    last = perform(provider);

    switch (last.outcome) {
      case HttpAttemptOutcome::Success:
        // Caller is responsible for rotator.reset() on terminal outcomes we
        // don't manage here (we reset on rotation break below).
        return last;

      case HttpAttemptOutcome::NonRetryableError:
        return last;

      case HttpAttemptOutcome::ContextExceeded:
        // Return the outcome so the CALLER's one-shot compaction+retry runs
        // where the history lives (llama_client) — the retry loop proper
        // must not sleep-and-cycle this class (a second identical call
        // would just 400 again).
        return last;

      case HttpAttemptOutcome::Retryable5xx: {
        // No key rotation for server errors. Exponential backoff, then retry
        // the same key (unless this was the last attempt).
        if (attempt + 1 >= maxAttempts) return last;
        sleepFor(backoffFor5xx(fiveXxRetries++));
        continue;
      }

      case HttpAttemptOutcome::RateLimited429: {
        std::optional<std::chrono::seconds> hint;
        auto parsed = ApiKeyRotator::parseRetryAfter(last.retryAfterHeader);
        if (parsed) hint = parsed;

        bool retryNow = rotator.onRateLimited(hint);
        if (retryNow) {
          // Pool not exhausted: rotate to next key and retry IMMEDIATELY.
          continue;
        }
        // Pool exhausted (or single-key): sleep Retry-After if the origin sent
        // one, else step through backoffFor429 so multiple consecutive
        // pool-exhausted 429s don't flat-wait (12 concurrent requests all
        // sleeping 15s together would re-collide on wake). If this was the
        // last attempt, stop here so we never loop forever waiting.
        if (attempt + 1 >= maxAttempts) return last;

        std::chrono::milliseconds waitMs;
        if (hint) {
          auto waitSecs = rotator.currentRetryAfter(*hint);
          waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(waitSecs);
        } else {
          // No Retry-After header (NIM's typical behaviour): use the stepped
          // backoff. We index by fourXxPoolExhaustedRetries++ so each
          // consecutive pool-exhausted entry wakes progressively later — and
          // the ±20% jitter in backoffFor429 decorrelates wake-ups across
          // concurrent requests (kMaxInflight=4).
          waitMs = backoffFor429(fourXxPoolExhaustedRetries++);
        }
        sleepFor(waitMs);
        continue;
      }
    }
  }

  return last;
}

// Classify a 400 as ContextExceeded when the body smells like a context/
// input-length overflow (provider phrasing varies; cover NIM, OpenAI,
// Anthropic-shaped errors). Callers wire one salvage compaction into their
// retry loop (stepInflight + generate) — see llama_client.cpp.
bool isContextLengthOverflow(long httpCode, const std::string& body) {
  if (httpCode != 400) return false;
  std::string b = body;
  for (auto& c : b) c = (char)std::tolower((unsigned char)c);
  const bool hasContext = b.find("context") != std::string::npos;
  const bool hasLength = b.find("length") != std::string::npos ||
                         b.find("too long") != std::string::npos ||
                         b.find("too large") != std::string::npos ||
                         b.find("exceeded") != std::string::npos;
  return hasContext && hasLength;
}

} // namespace nexus
