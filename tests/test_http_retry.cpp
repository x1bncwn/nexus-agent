// Unit tests for the pure HTTP retry driver. The driver controls rotate-vs-
// sleep-vs-terminate behavior on 429/5xx, the bug fixed for the qt-irc bot.
#include "../src/core/http_retry.h"

#include "../src/core/api_key_rotator.h"

#include <chrono>
#include <cstdio>
#include <deque>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                                          \
  do {                                                                                       \
    if (!(cond)) {                                                                           \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
      ++g_failures;                                                                          \
    }                                                                                        \
  } while (0)

#define CHECK_EQ(a, b)                                                                       \
  do {                                                                                       \
    auto _a = (a);                                                                           \
    auto _b = (b);                                                                           \
    if (!(_a == _b)) {                                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s != %s (%s vs %s)\n", __FILE__, __LINE__, #a, #b, \
                   "see-code", "see-code");                                                  \
      ++g_failures;                                                                          \
    }                                                                                        \
  } while (0)

namespace {

// Build a rotator provider pool from string-literal apiKeys. The rotator
// drops providers with empty apiUrl, so each synthesized provider gets a
// non-empty "u" to survive. Tests only care about the apiKey field since
// the driver's contract rotates on Provider identity (currentIndex_), not
// key bytes — so the test scripts assert on provider.apiKey.
static std::vector<nexus::Provider> mkProviders(std::initializer_list<const char*> keys) {
  std::vector<nexus::Provider> out;
  out.reserve(keys.size());
  for (auto* k : keys) {
    nexus::Provider p;
    p.apiUrl = "u";
    p.apiKey = k ? k : "";
    p.model = "m";
    out.push_back(std::move(p));
  }
  return out;
}

// Convenience: the rotator's current provider's apiKey (the field the old
// tests asserted via r.currentKey()).
static std::string currentKeyStr(const nexus::ApiKeyRotator& r) {
  return r.currentProvider().apiKey;
}

using nexus::HttpAttemptResult;
using nexus::HttpAttemptOutcome;

// Records sleeps so the test can assert "did NOT sleep on rotation" vs "did
// sleep when the pool was exhausted".
struct FakeClock {
  std::vector<std::chrono::milliseconds> sleeps;
  void reset() { sleeps.clear(); }
  std::function<void(std::chrono::milliseconds)> sleeper() {
    return [this](std::chrono::milliseconds d) { sleeps.push_back(d); };
  }
  bool neverSlept() const { return sleeps.empty(); }
  std::chrono::milliseconds totalSlept() const {
    std::chrono::milliseconds t(0);
    for (auto s : sleeps) t += s;
    return t;
  }
};

// A scripted sequence of HTTP responses. State is held via shared_ptr so the
// `std::function` copy inside driveHttpRetry mutates the SAME state the test
// inspects. Scripts key on the provider's apiKey (string) since that's the
// stable field the test harness controls via mkProviders().
struct ScriptedPerformer {
  struct State {
    std::deque<std::pair<std::string, HttpAttemptResult>> responses; // (expectedKey, result)
    std::vector<std::string> keysSeen;
    std::size_t calls = 0;
  };
  std::shared_ptr<State> state = std::make_shared<State>();

  ScriptedPerformer() = default;
  // Init from a brace-list of {expectedKey, HttpAttemptResult}.
  ScriptedPerformer(std::initializer_list<std::pair<std::string, HttpAttemptResult>> init) {
    for (auto& e : init) state->responses.push_back(e);
  }

  HttpAttemptResult operator()(const nexus::Provider& provider) {
    const std::string key = provider.apiKey;
    state->keysSeen.push_back(key);
    ++state->calls;
    if (state->responses.empty()) {
      return {HttpAttemptOutcome::NonRetryableError, 0, "", "exhausted-script"};
    }
    auto [expectedKey, res] = state->responses.front();
    state->responses.pop_front();
    if (!expectedKey.empty()) CHECK_EQ(key, expectedKey);
    return res;
  }

  std::vector<std::string> const& keysSeen() const { return state->keysSeen; }
  std::size_t calls() const { return state->calls; }
};

HttpAttemptResult r429(const std::string& retryAfter = "") {
  return {HttpAttemptOutcome::RateLimited429, 429, retryAfter, ""};
}
HttpAttemptResult r200(const std::string& body = "ok") {
  return {HttpAttemptOutcome::Success, 200, "", body};
}
HttpAttemptResult r500() {
  return {HttpAttemptOutcome::Retryable5xx, 500, "", ""};
}
HttpAttemptResult r400() {
  return {HttpAttemptOutcome::NonRetryableError, 400, "", "bad"};
}

} // namespace

static void test_success_no_rotation_no_sleep() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  FakeClock clk;
  ScriptedPerformer p{{{"a", r200("ok")}}};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper());
  CHECK_EQ(out.outcome, HttpAttemptOutcome::Success);
  CHECK_EQ(out.httpCode, 200);
  CHECK((p.keysSeen() == std::vector<std::string>{"a"}));
  CHECK(clk.neverSlept());
  CHECK_EQ(currentKeyStr(r), std::string("a"));
}

static void test_rotates_on_429_without_sleeping() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  FakeClock clk;
  ScriptedPerformer p{{{"a", r429()}, {"b", r200("ok")}}};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper());
  CHECK_EQ(out.outcome, HttpAttemptOutcome::Success);
  CHECK((p.keysSeen() == std::vector<std::string>{"a", "b"}));
  CHECK(clk.neverSlept()); // <-- the bug fixed in this PR
  CHECK_EQ(currentKeyStr(r), std::string("b"));
}

static void test_all_keys_429_then_sleep_then_retry_all_keys() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  FakeClock clk;
  // 1st pass: a -> 429 (rotate, no sleep), b -> 429 (exhausted -> sleep)
  // 2nd pass: a -> 429 (rotate, no sleep), b -> 429 (exhausted -> sleep)
  // Out of attempts.
  ScriptedPerformer p{{
      {"a", r429("5")}, {"b", r429("5")},
      {"a", r429("5")}, {"b", r429("5")},
  }};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper(), /*maxAttempts=*/4);
  CHECK_EQ(out.outcome, HttpAttemptOutcome::RateLimited429);
  CHECK_EQ(out.httpCode, 429);
  // Two exhaustion cycles -> exactly two sleeps of 5s each.
  CHECK_EQ(clk.sleeps.size(), 2u);
  CHECK_EQ(clk.sleeps[0], std::chrono::milliseconds(5000));
  CHECK_EQ(clk.sleeps[1], std::chrono::milliseconds(5000));
  CHECK_EQ(p.keysSeen(), (std::vector<std::string>{"a", "b", "a", "b"}));
}

static void test_single_key_429_sleeps_every_time() {
  nexus::ApiKeyRotator r(mkProviders({"only"}));
  FakeClock clk;
  ScriptedPerformer p{{{"only", r429("3")}, {"only", r200("after-wait")}}};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper(), /*maxAttempts=*/4);
  CHECK_EQ(out.outcome, HttpAttemptOutcome::Success);
  // Single key cannot rotate -> each 429 requires a sleep.
  CHECK_EQ(clk.sleeps.size(), 1u);
  CHECK_EQ(clk.sleeps[0], std::chrono::milliseconds(3000));
  CHECK_EQ(p.keysSeen(), (std::vector<std::string>{"only", "only"}));
}

static void test_5xx_uses_backoff_no_rotation() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  FakeClock clk;
  ScriptedPerformer p{{{"a", r500()}, {"a", r500()}, {"a", r200("ok")}}};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper(), /*maxAttempts=*/4);
  CHECK_EQ(out.outcome, HttpAttemptOutcome::Success);
  CHECK_EQ(currentKeyStr(r), std::string("a")); // no rotation
  // Exponential backoff: 1s then 2s (must not be 0).
  CHECK_EQ(clk.sleeps.size(), 2u);
  CHECK(clk.sleeps[0] > std::chrono::milliseconds(0));
  CHECK(clk.sleeps[1] > clk.sleeps[0]);
}

static void test_5xx_does_not_rotate_keys() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  FakeClock clk;
  // Five 5xx in a row should exhaust maxAttempts on key "a" without ever
  // touching key "b".
  ScriptedPerformer p{{{"a", r500()}, {"a", r500()}, {"a", r500()}, {"a", r500()}}};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper(), /*maxAttempts=*/4);
  CHECK_EQ(out.outcome, HttpAttemptOutcome::Retryable5xx);
  for (const auto& k : p.keysSeen()) CHECK_EQ(k, std::string("a"));
}

static void test_non_retryable_stops_immediately() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  FakeClock clk;
  ScriptedPerformer p{{{"a", r400()}}};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper(), /*maxAttempts=*/4);
  CHECK_EQ(out.outcome, HttpAttemptOutcome::NonRetryableError);
  CHECK_EQ(out.httpCode, 400);
  CHECK_EQ(p.calls(), 1u);
  CHECK(clk.neverSlept());
}

static void test_max_attempts_globally_caps_retries() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c"}));
  FakeClock clk;
  // Rotate forever on 429; without the cap we'd loop as long as keys exist.
  ScriptedPerformer p{{
      {"a", r429()}, {"b", r429()}, {"c", r429()},
      {"a", r429()}, {"b", r429()}, {"c", r429()},
  }};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper(), /*maxAttempts=*/3);
  CHECK_EQ(out.outcome, HttpAttemptOutcome::RateLimited429);
  CHECK_EQ(p.calls(), 3u);
}

static void test_retry_after_header_honored_when_exhausted() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  FakeClock clk;
  ScriptedPerformer p{{{"a", r429("12")}, {"b", r429("12")}, {"a", r200("ok")}}};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper(), /*maxAttempts=*/5);
  CHECK_EQ(out.outcome, HttpAttemptOutcome::Success);
  CHECK_EQ(clk.sleeps.size(), 1u);
  CHECK_EQ(clk.sleeps[0], std::chrono::milliseconds(12000));
}

// No-Retry-After 429 now uses stepped backoff (backoffFor429) NOT a flat
// fallback. The old test asserted an exact 7000ms flat fallback — that path
// was removed when driveHttpRetry's fallbackRetryAfter parameter became a
// no-op (see http_retry.cpp: the pool-exhausted branch now steps through
// backoffFor429(fourXxPoolExhaustedRetries++) just like the async path).
//
// Because backoffFor429 applies ±20% jitter, we can't assert exact ms
// values; we assert:
//   - there was exactly one sleep (pool-exhausted path entered once)
//   - the sleep is the first step of the curve (base 2000ms × jitter[0.8..1.2])
//     so bounded in [1600, 2400]ms — clamped floor of 500ms never triggers here
//   - the fallbackRetryAfter parameter is truly a no-op (passes 7000ms but
//     the resulting sleep is NOT 7000ms — proves it's not consulted)
static void test_no_retry_after_uses_stepped_backoff() {
  nexus::ApiKeyRotator r(mkProviders({"a"}));
  FakeClock clk;
  ScriptedPerformer p{{{"a", r429()}, {"a", r200("ok")}}};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper(), /*maxAttempts=*/5,
                                 /*fallbackRetryAfter=*/std::chrono::milliseconds(7000));
  CHECK_EQ(out.outcome, HttpAttemptOutcome::Success);
  CHECK_EQ(clk.sleeps.size(), 1u);
  // backoffFor429(0): base 2000ms, ±20% jitter → [1600, 2400]ms.
  CHECK(clk.sleeps[0] >= std::chrono::milliseconds(1600));
  CHECK(clk.sleeps[0] <= std::chrono::milliseconds(2400));
  // The 7000ms fallback parameter MUST be a no-op — if it were consulted we'd
  // see exactly 7000ms. This assertion guards against accidental regression
  // where someone re-wires the parameter.
  CHECK(clk.sleeps[0] != std::chrono::milliseconds(7000));
}

// Repeated pool exhaustion (no Retry-After) must step UP the backoff curve.
// Verifies the fourXxPoolExhaustedRetries counter increments so consecutive
// entries don't flat-wait at step 0. Step 0 = 2000ms base × [0.8..1.2] =
// [1600, 2400]ms. Step 1 = 4000ms base × [0.8..1.2] = [3200, 4800]ms.
// Step 2 = 8000ms base × [0.8..1.2] = [6400, 9600]ms. The second sleep MUST
// be larger than the first — proves we're stepping, not flat-waiting at the
// step-0 value (which was NIM's failure mode when 4 concurrent requests all
// 429'd together: they'd wake together and collide).
static void test_no_retry_after_backoff_grows_across_exhaustions() {
  nexus::ApiKeyRotator r(mkProviders({"a"}));
  FakeClock clk;
  // Three pool-exhausted 429 cycles, each with no Retry-After. Single key →
  // every 429 enters the pool-exhausted path (no rotation possible).
  ScriptedPerformer p{{
      {"a", r429()}, {"a", r429()}, {"a", r429()},
      {"a", r200("ok")},
  }};
  auto out = nexus::driveHttpRetry(p, r, clk.sleeper(), /*maxAttempts=*/6);
  CHECK_EQ(out.outcome, HttpAttemptOutcome::Success);
  CHECK_EQ(clk.sleeps.size(), 3u);
  // Step 0: 2000ms × [0.8..1.2] = [1600, 2400]ms.
  CHECK(clk.sleeps[0] >= std::chrono::milliseconds(1600));
  CHECK(clk.sleeps[0] <= std::chrono::milliseconds(2400));
  // Step 1: 4000ms × [0.8..1.2] = [3200, 4800]ms.
  CHECK(clk.sleeps[1] >= std::chrono::milliseconds(3200));
  CHECK(clk.sleeps[1] <= std::chrono::milliseconds(4800));
  // Step 2: 8000ms × [0.8..1.2] = [6400, 9600]ms.
  CHECK(clk.sleeps[2] >= std::chrono::milliseconds(6400));
  CHECK(clk.sleeps[2] <= std::chrono::milliseconds(9600));
  // Monotonic growth — even with jitter, step N+1's floor (3200) clears
  // step N's ceiling (2400), so strict ordering holds regardless of roll.
  CHECK(clk.sleeps[1] > clk.sleeps[0]);
  CHECK(clk.sleeps[2] > clk.sleeps[1]);
}

// THE ASYNC RETRY BUDGET (2026-11-20, reshaped 2026-12-21 — the operator's
// ruling: "its supposed to be a stepped backoff retry, not a hard limit";
// "we arent trying to interrupt live agents work").
//
// The 2026-11-20 wall clock counted each attempt's WIRE TIME — a gateway
// that answers 504 after ~5 minutes on the wire burned the whole 300 s
// budget in TWO attempts and abandoned a live stepped-backoff retry (the
// operator's 2026-12-21 incident: "2 attempts over 336s; the request was
// abandoned" — the backoff had climbed exactly one 2 s step). The budget is
// therefore ATTEMPTS-ONLY now: the attempt backstop is the spin guard (the
// 93-minute 2026-11-19 incident was 19 retryable responses — caught at 16),
// and wire time never kills a retry.
static void test_async_retry_budget() {
  // THE LIVE INCIDENT SHAPE: 2 attempts over 336 s must NOT abandon.
  CHECK(!nexus::asyncRetryBudgetExhausted(2));
  // Elapsed time is not an input anymore — only the attempt count decides.
  CHECK(!nexus::asyncRetryBudgetExhausted(0));
  CHECK(!nexus::asyncRetryBudgetExhausted(1));
  CHECK(!nexus::asyncRetryBudgetExhausted(nexus::asyncRetryAttempts() - 1));
  // The attempt backstop is the ONLY limit.
  CHECK(nexus::asyncRetryBudgetExhausted(nexus::asyncRetryAttempts()));
  // The default backstop: 16 attempts (the 93-minute incident had 19).
  CHECK(nexus::asyncRetryAttempts() == 16);
}

// THE TEST SEAM (the NEXUS_TEST_SHELL_TIMEOUT_S pattern): the engine test
// that reaches the retry-budget error close sets a small attempt cap via
// the env — read PER CHECK, so a test binary that set it before driving the
// engine gets the small cap without any call-ordering hazard.
static void test_async_retry_attempts_env_seam() {
  ::unsetenv("NEXUS_TEST_RETRY_ATTEMPTS");
  CHECK(nexus::asyncRetryAttempts() == 16);
}

// THE TRANSIENT-TRANSPORT SEAM (the SAME env key ✓): the production
// default is 10 (the sync driver's bound ✓); a test-set cap overrides;
// garbage or non-positive falls back to the default ✓.
static void test_transport_retry_attempts_seam() {
  ::unsetenv("NEXUS_TEST_RETRY_ATTEMPTS");
  CHECK(nexus::transportRetryAttempts() == 10);
  ::setenv("NEXUS_TEST_RETRY_ATTEMPTS", "2", 1);
  CHECK(nexus::transportRetryAttempts() == 2);
  ::setenv("NEXUS_TEST_RETRY_ATTEMPTS", "garbage", 1);
  CHECK(nexus::transportRetryAttempts() == 10);
  ::setenv("NEXUS_TEST_RETRY_ATTEMPTS", "-3", 1);
  CHECK(nexus::transportRetryAttempts() == 10);
  ::unsetenv("NEXUS_TEST_RETRY_ATTEMPTS");
}

// THE X-RATELIMIT-RESET HONORING (the operator's OpenRouter finding,
// 2026-12-22): a bounded live probe proved OpenRouter's free-model/daily
// 429s carry X-RateLimit-Reset (epoch ms) and NO Retry-After. The engine
// now honors the reset in the docs' order (Retry-After first, then the
// reset, then the curve).
static void test_rate_limit_reset_wait() {
  // THE PARSE: epoch-ms, or nullopt.
  CHECK(nexus::parseRateLimitResetMs("1797984000000") == 1797984000000LL);
  CHECK(!nexus::parseRateLimitResetMs(""));
  CHECK(!nexus::parseRateLimitResetMs("nope"));
  CHECK(!nexus::parseRateLimitResetMs("-5"));
  // The wait: reset 30s out → 30000ms.
  const long long now = 1797983970000LL;
  CHECK(nexus::resetWaitMs("1797984000000", now,
                           nexus::kRetryWaitCapMs) ==
        std::chrono::milliseconds(30000));
  // A reset FAR out is capped (a daily quota must not park for hours).
  CHECK(nexus::resetWaitMs("1797984900000", now,
                           nexus::kRetryWaitCapMs) ==
        std::chrono::milliseconds(nexus::kRetryWaitCapMs));
  // A reset in the PAST → 0 (retry now).
  CHECK(nexus::resetWaitMs("1797983900000", now,
                           nexus::kRetryWaitCapMs) ==
        std::chrono::milliseconds(0));
  // Garbage → nullopt (the caller falls to the backoff curve).
  CHECK(!nexus::resetWaitMs("nope", now, nexus::kRetryWaitCapMs));
  CHECK(!nexus::resetWaitMs("", now, nexus::kRetryWaitCapMs));
}

// CONNECTION HARDENING (item 5): the curl option constants that bound
// detection time after connection loss / IP change.
static void test_connection_hardening_constants() {
  // DNS cache TTL: 60 s (curl default is 120 s).
  CHECK(nexus::kConnectionDnsCacheTimeoutMs == 60000);
  // TCP keepalive: enabled.
  CHECK(nexus::kConnectionTcpKeepalive == 1L);
  // First probe after 60 s idle; re-probe every 5 s → ~15 s detection.
  CHECK(nexus::kConnectionTcpKeepIdleSec == 60);
  CHECK(nexus::kConnectionTcpKeepIntervalSec == 5);
}

int main() {
  ::unsetenv("NEXUS_TEST_RETRY_ATTEMPTS");  // the pins below want the default
  test_success_no_rotation_no_sleep();
  test_rotates_on_429_without_sleeping();
  test_all_keys_429_then_sleep_then_retry_all_keys();
  test_single_key_429_sleeps_every_time();
  test_5xx_uses_backoff_no_rotation();
  test_5xx_does_not_rotate_keys();
  test_non_retryable_stops_immediately();
  test_max_attempts_globally_caps_retries();
  test_retry_after_header_honored_when_exhausted();
  test_no_retry_after_uses_stepped_backoff();
  test_no_retry_after_backoff_grows_across_exhaustions();
  test_async_retry_budget();
  test_async_retry_attempts_env_seam();
  test_transport_retry_attempts_seam();
  test_rate_limit_reset_wait();
  test_connection_hardening_constants();

  if (g_failures == 0) {
    std::printf("ALL HTTP-RETRY TESTS PASSED\n");
    return 0;
  }
  std::fprintf(stderr, "%d http-retry test(s) FAILED\n", g_failures);
  return 1;
}
