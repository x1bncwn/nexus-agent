// Pins the RATE-LIMITER's request-cost estimate (2026-11-19 — the live
// defect).
//
// THE LIVE DEFECT: the sync path's pre-check charged the request's FULL
// `max_tokens` CAP as if it were always spent:
//     estimated = prompt/4 + 500 + cfg.maxTokens
// With the operator's config (max_tokens = 262144 — the context window) the
// estimate was 262766 tokens against a 200000-token-per-minute budget, so
// EVERY sync call was refused — the subagent's child engine was dead
// (the live NIM run: "child engine failed: Error: Rate limit exceeded",
// three retries, no child answer).
//
// A CAP is not a RESERVATION (the same rule the operator applied to the
// distiller's max_tokens): the pre-check charges the INPUT plus a bounded
// OUTPUT ALLOWANCE, and the ACTUAL usage is recorded separately
// (recordUsage) — the bucket still guards the quota.
#include "../src/core/llm_rate_limiter.h"

#include <cstdio>
#include <string>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

int main() {
  // 1. THE CAP DOES NOT EXPLODE THE ESTIMATE ✓ — the operator's config ✓
  //    (max_tokens = 262144 ✓) must estimate BELOW the limiter's budget ✓
  //    (200000/min ✓) ✓ — otherwise every sync call is refused ✓.
  {
    const int est = nexus::estimateRequestTokens(
        "Read these three files and report the build commands.", 262144);
    CHECK(est > 0);
    CHECK(est < 200000);
    CHECK(est < 262144);   // the cap itself is never the estimate ✓
  }

  // 2. THE INPUT STILL COUNTS ✓ — a huge prompt costs more ✓ than a small
  //    one ✓ (the guard must not go blind ✓).
  {
    const std::string small(400, 'x');    // ~100 tokens
    const std::string large(40000, 'x');  // ~10000 tokens
    const int estSmall = nexus::estimateRequestTokens(small, 8192);
    const int estLarge = nexus::estimateRequestTokens(large, 8192);
    CHECK(estLarge > estSmall);
    CHECK(estLarge - estSmall > 5000);
  }

  // 3. THE OUTPUT ALLOWANCE IS BOUNDED ✓ — the estimate never exceeds the
  //    input + the allowance ✓ (the cap is a ceiling ✓, never a bill ✓).
  {
    const int est = nexus::estimateRequestTokens("hello", 262144);
    CHECK(est <= 1000 + nexus::kRateLimitOutputAllowance);
  }

  // 4. THE LIMITER ACCEPTS WHAT THE ESTIMATE CHARGES ✓ — the estimate fits
  //    the fresh bucket ✓ (the sync call is not refused ✓).
  {
    nexus::LLMRateLimiter limiter;
    const int est = nexus::estimateRequestTokens("a normal prompt", 262144);
    const auto status = limiter.checkRateLimit(est);
    CHECK(status.allowed);
  }

  if (failures == 0) std::printf("rate_limit_estimate: all passed\n");
  return failures == 0 ? 0 : 1;
}
