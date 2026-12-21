// Minimal standalone test runner for nexus::ApiKeyRotator.
// Asserts the pure rotation/retry-after logic used by the 429 handling in
// LlamaClient. No external test framework — prints PASS/FAIL per case and
// returns nonzero on any failure.
#include "../src/core/api_key_rotator.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

// Synthesize a vector<Provider> from string-literal apiKeys so the rotator's
// Provider-aware constructor accepts brace lists. Each provider defaults to
// empty apiUrl — setKeys drops those, leaving only the apiKey labelled.
// Tests don't care about apiUrl/model since the rotator's public contract
// rotates on Provider identity (currentIndex_), not key bytes.
static std::vector<nexus::Provider> mkProviders(std::initializer_list<const char*> keys,
                                              const char* url = "u") {
  std::vector<nexus::Provider> out;
  out.reserve(keys.size());
  for (auto* k : keys) {
    nexus::Provider p;
    p.apiUrl = url; // non-empty so setKeys keeps it
    p.apiKey = k ? k : "";
    p.model = "m";
    out.push_back(std::move(p));
  }
  return out;
}

// Convenience: fetch the current provider's apiKey (the field the old tests
// cared about via r.currentKey()).
static std::string currentKeyStr(const nexus::ApiKeyRotator& r) {
  return r.currentProvider().apiKey;
}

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
      std::fprintf(stderr, "FAIL %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b);           \
      ++g_failures;                                                                          \
    }                                                                                        \
  } while (0)

static void test_empty_rotator_is_a_noop() {
  nexus::ApiKeyRotator r;
  CHECK(r.empty());
  CHECK_EQ(r.size(), 0u);
  CHECK_EQ(currentKeyStr(r), std::string(""));
  // onRateLimited with no keys -> pool "exhausted" immediately (0 keys tried,
  // nothing to rotate to).
  bool retryNow = r.onRateLimited();
  CHECK(!retryNow);
  CHECK_EQ(r.currentRetryAfter().count(), 5); // fallback default
}

static void test_single_key_pool_does_not_rotate_immediately() {
  nexus::ApiKeyRotator r(mkProviders({"only-key"}));
  CHECK_EQ(r.size(), 1u);
  CHECK_EQ(currentKeyStr(r), std::string("only-key"));
  // With a single key, onRateLimited must report exhaustion (cannot rotate to
  // a different key) so the caller sleeps before retrying the same key.
  bool retryNow = r.onRateLimited(std::chrono::seconds(7));
  CHECK(!retryNow);
  CHECK_EQ(currentKeyStr(r), std::string("only-key")); // index unchanged
  CHECK_EQ(r.currentRetryAfter().count(), 7);         // honored the hint
}

static void test_rotates_to_next_key_without_sleeping() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c"}));
  CHECK_EQ(currentKeyStr(r), std::string("a"));
  bool retryNow = r.onRateLimited();
  CHECK(retryNow);              // pool NOT exhausted -> retry now
  CHECK_EQ(currentKeyStr(r), std::string("b"));
  retryNow = r.onRateLimited();
  CHECK(retryNow);
  CHECK_EQ(currentKeyStr(r), std::string("c"));
}

static void test_wraps_around_when_pool_exhausted() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  CHECK(r.onRateLimited());     // a -> b, retry now
  CHECK_EQ(currentKeyStr(r), std::string("b"));
  bool retryNow = r.onRateLimited(std::chrono::seconds(3)); // b exhausted too
  CHECK(!retryNow);            // both tried -> sleep, then resume
  CHECK_EQ(currentKeyStr(r), std::string("a")); // wrapped
  CHECK_EQ(r.currentRetryAfter().count(), 3);
}

// THE ROUND-RESET CONTRACT (2026-12-21): a cooldown SLEPT a full retry
// round — the engine's backoff re-arm (stepAwaitingRetryBackoff) resets
// the rotator so the NEXT round can rotate again instead of parking on
// cooldown forever. The operator's live incident: the overnight DNS outage
// burned the rotations through the transport path; the morning 504s could
// not rotate — the first one landed "cooldown" on a pool whose other
// providers were fine (stale tried-since-reset). Pin the exact shape the
// engine relies on: exhaustion → reset() → rotation works again, and the
// cursor resumes PAST the last-failed provider (no immediate re-hit).
static void test_reset_reopens_the_round_after_exhaustion() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c"}));
  // Walk the whole pool: two rotations, then exhaustion (the third call
  // wraps the cursor back to the pool's head and returns false).
  CHECK(r.onRateLimited(std::nullopt) == true);   // a → b
  CHECK(r.onRateLimited(std::nullopt) == true);   // b → c
  CHECK(r.onRateLimited(std::nullopt) == false);  // pool exhausted
  CHECK_EQ(currentKeyStr(r), std::string("a"));   // the wrap: c → a
  // THE ENGINE'S RE-ARM (stepAwaitingRetryBackoff): reset reopens the
  // round — the re-arm reads the cursor (a: the wrapped position, NOT
  // stuck at the last-failed c) and the new round rotates normally.
  r.reset();
  CHECK_EQ(currentKeyStr(r), std::string("a"));
  CHECK(r.onRateLimited(std::nullopt) == true);   // rotates again: a → b
  CHECK_EQ(currentKeyStr(r), std::string("b"));
}

static void test_reset_clears_bookkeeping() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c"}));
  r.onRateLimited();      // a -> b
  r.onRateLimited();      // b -> c
  CHECK_EQ(currentKeyStr(r), std::string("c"));
  r.reset();
  // After reset, the next 429 should rotate again rather than declare
  // exhaustion.
  bool retryNow = r.onRateLimited();
  CHECK(retryNow);
  CHECK_EQ(currentKeyStr(r), std::string("a"));
}

static void test_blanks_dropped_from_pool() {
  // Empty apiKey is permitted by setKeys (some local endpoints need no auth),
  // but empty apiUrl drops the whole provider. So we mixed the cases here:
  //   {"real"} only has a non-empty apiUrl -> survives.
  //   {"", "", ""} apiKeys are "" so they all survive in the pool too if
  //   given a non-empty apiUrl. The old test asserted blank keys are dropped;
  //   that behaviour was changed when we moved to Provider. The relevant
  //   invariant now is: blank apiUrl -> dropped.
  nexus::ApiKeyRotator r(mkProviders({"", "", "real", ""}));
  // All four had non-empty apiUrl -> all kept; the blank apiKeys are still
  // distinct pool members.
  CHECK_EQ(r.size(), 4u);
  CHECK_EQ(currentKeyStr(r), std::string(""));
}

static void test_set_keys_replaces_and_resets() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  r.onRateLimited();
  r.setKeys(mkProviders({"x", "y", "z"}));
  CHECK_EQ(r.size(), 3u);
  CHECK_EQ(currentKeyStr(r), std::string("x"));
  // setKeys must reset: the next 429 rotates, doesn't declare exhaustion.
  CHECK(r.onRateLimited());
  CHECK_EQ(currentKeyStr(r), std::string("y"));
}

static void test_advance_for_next_request_round_robins() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c"}));
  CHECK_EQ(currentKeyStr(r), std::string("a"));
  r.advanceForNextRequest();
  CHECK_EQ(currentKeyStr(r), std::string("b"));
  r.advanceForNextRequest();
  CHECK_EQ(currentKeyStr(r), std::string("c"));
  r.advanceForNextRequest();
  CHECK_EQ(currentKeyStr(r), std::string("a")); // wrapped
}

static void test_advance_for_next_request_is_noop_for_small_pool() {
  nexus::ApiKeyRotator r;
  // 0 keys: advance doesn't crash, currentIndex_ stays at 0.
  r.advanceForNextRequest();
  CHECK_EQ(r.currentKeyIndex(), 0u);
  nexus::ApiKeyRotator r1(mkProviders({"single"}));
  r1.advanceForNextRequest();
  CHECK_EQ(currentKeyStr(r1), std::string("single")); // unchanged
}

static void test_advance_for_next_request_does_not_clear_bookkeeping() {
  // advanceForNextRequest is independent of triedSinceReset_. A successful
  // response bumps currentIndex_ but the next onRateLimited still rotates
  // correctly from the new index.
  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c"}));
  r.advanceForNextRequest(); // a -> b (as if a request just succeeded)
  CHECK_EQ(currentKeyStr(r), std::string("b"));
  // From "b", onRateLimited should rotate to "c" (one tried, not exhausted).
  CHECK(r.onRateLimited());
  CHECK_EQ(currentKeyStr(r), std::string("c"));
}

static void test_parse_retry_after_delta_seconds() {
  auto v = nexus::ApiKeyRotator::parseRetryAfter("42");
  CHECK(v.has_value());
  CHECK_EQ(v->count(), 42);
}

static void test_parse_retry_after_caps_large_values() {
  auto v = nexus::ApiKeyRotator::parseRetryAfter("99999", std::chrono::seconds(120));
  CHECK(v.has_value());
  CHECK_EQ(v->count(), 120);
}

static void test_parse_retry_after_http_date() {
  // A fixed RFC 7231 IMF-fixdate in the past should yield 0 (or negative clamped
  // to 0). Use a date 10s in the future relative to the system clock by
  // formatting gmtime; here we just sanity-check a well-formed past date
  // parses to something finite and non-negative.
  auto v = nexus::ApiKeyRotator::parseRetryAfter("Sun, 06 Nov 1994 08:49:37 GMT");
  CHECK(v.has_value());
  CHECK(v->count() >= 0);
}

static void test_parse_retry_after_invalid_returns_nullopt() {
  CHECK(!nexus::ApiKeyRotator::parseRetryAfter("").has_value());
  CHECK(!nexus::ApiKeyRotator::parseRetryAfter("not-a-date-or-number").has_value());
  CHECK(!nexus::ApiKeyRotator::parseRetryAfter("-5").has_value());
}

static void test_retry_after_hint_records_latest_for_exhaustion_wait() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  r.onRateLimited(std::chrono::seconds(20)); // a -> b (hint recorded)
  bool retryNow = r.onRateLimited(std::chrono::seconds(8)); // b exhausted
  CHECK(!retryNow);
  // The most recent hint should win.
  CHECK_EQ(r.currentRetryAfter().count(), 8);
}

static void test_retry_after_fallback_when_no_hint_seen() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  r.onRateLimited(); // no hint
  bool retryNow = r.onRateLimited(); // b exhausted, still no hint
  CHECK(!retryNow);
  CHECK_EQ(r.currentRetryAfter(std::chrono::seconds(5)).count(), 5);
}



// Per-request seeding (2026-09-28): the async engine constructs a
// per-request rotator at the GLOBAL's current index — consecutive prompts
// round-robin even when every request succeeds (no 429 pressure).
static void test_start_index_seeds_per_prompt_round_robin() {
  auto mk3 = [&] {
    std::vector<nexus::Provider> out;
    const char* urls[3] = {"u0", "u1", "u2"};
    for (int i = 0; i < 3; ++i) {
      nexus::Provider p;
      p.apiUrl = urls[i];
      p.name = std::string("provider-") + std::to_string(i);
      out.push_back(std::move(p));
    }
    return out;
  };
  nexus::ApiKeyRotator global(mk3());
  CHECK(global.currentProvider().name == "provider-0");

  // Prompt 1: per-request rotator seeded at global's index (0).
  nexus::ApiKeyRotator req1(global.keys(), global.currentIndex());
  CHECK(req1.currentProvider().name == "provider-0");
  // Prompt 1 succeeded -> global advances.
  global.advanceForNextRequest();

  // Prompt 2: seeded at index 1.
  nexus::ApiKeyRotator req2(global.keys(), global.currentIndex());
  CHECK(req2.currentProvider().name == "provider-1");
  global.advanceForNextRequest();

  // Prompt 3: index 2; then wraps.
  nexus::ApiKeyRotator req3(global.keys(), global.currentIndex());
  CHECK(req3.currentProvider().name == "provider-2");
  global.advanceForNextRequest();

  nexus::ApiKeyRotator req4(global.keys(), global.currentIndex());
  CHECK(req4.currentProvider().name == "provider-0");

  // startIndex wraps modulo pool size.
  nexus::ApiKeyRotator wrapped(global.keys(), 5);
  CHECK(wrapped.currentProvider().name == "provider-2");
}


// THE RESERVATION CONTRACT (the operator's rule, 2026-12-17): a provider is
// HELD for its holder until it is released — the next request gets a
// DIFFERENT provider. Two concurrent workers must never share one provider
// (the live evidence: eight parallel children over a four-provider pool →
// "stream stalled ... all providers exhausted").
static void test_acquire_hands_out_distinct_providers() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c", "d"}));
  const std::size_t i0 = r.acquireProviderIndex();
  const std::size_t i1 = r.acquireProviderIndex();
  const std::size_t i2 = r.acquireProviderIndex();
  const std::size_t i3 = r.acquireProviderIndex();
  CHECK(i0 != nexus::ApiKeyRotator::kNoProvider);
  CHECK(i1 != nexus::ApiKeyRotator::kNoProvider);
  CHECK(i2 != nexus::ApiKeyRotator::kNoProvider);
  CHECK(i3 != nexus::ApiKeyRotator::kNoProvider);
  // All four are DISTINCT — no two workers share a provider.
  CHECK(i0 != i1 && i0 != i2 && i0 != i3);
  CHECK(i1 != i2 && i1 != i3);
  CHECK(i2 != i3);
  // Every provider is held → the pool is exhausted → the next worker WAITS.
  CHECK_EQ(r.acquireProviderIndex(), nexus::ApiKeyRotator::kNoProvider);
}

static void test_release_frees_the_provider_for_the_next_worker() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  const std::size_t i0 = r.acquireProviderIndex();
  const std::size_t i1 = r.acquireProviderIndex();
  CHECK(i0 != nexus::ApiKeyRotator::kNoProvider);
  CHECK(i1 != nexus::ApiKeyRotator::kNoProvider);
  CHECK(i0 != i1);
  CHECK_EQ(r.acquireProviderIndex(), nexus::ApiKeyRotator::kNoProvider);
  // The holder completes → the provider is free again.
  r.releaseProviderIndex(i0);
  const std::size_t i2 = r.acquireProviderIndex();
  CHECK_EQ(i2, i0);
  // Releasing an index nobody holds is a no-op.
  r.releaseProviderIndex(999);
  r.releaseProviderIndex(i1);
  CHECK_EQ(r.acquireProviderIndex(), i1);
}

static void test_preferred_provider_is_taken_when_free() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c"}));
  const std::size_t got = r.acquireProviderIndex(2);
  CHECK_EQ(got, 2);
}

static void test_preferred_provider_that_is_held_is_skipped() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c"}));
  const std::size_t held = r.acquireProviderIndex(1);
  CHECK_EQ(held, 1);
  // The preferred index is held by another worker → the next FREE one.
  const std::size_t got = r.acquireProviderIndex(1);
  CHECK(got != nexus::ApiKeyRotator::kNoProvider);
  CHECK(got != held);
}

static void test_held_state_is_observable() {
  nexus::ApiKeyRotator r(mkProviders({"a", "b"}));
  CHECK(!r.isProviderHeld(0));
  const std::size_t i0 = r.acquireProviderIndex();
  CHECK(r.isProviderHeld(i0));
  r.releaseProviderIndex(i0);
  CHECK(!r.isProviderHeld(i0));
}

// THE CROSS-CLIENT RESERVATION (the operator's rule, 2026-12-17).
//
// THE LIVE EVIDENCE (the operator's own DB, read-only): the agent and its
// SIX subagent children each build their OWN LlamaClient + rotator from the
// SAME config — so every child started on pool index 0 and ALL SIX hit
// "nim-pool-2" (the three-provider chat pool's first entry) at once. The
// endpoint's concurrency limit answered 429, every child walked the pool,
// and the turn died with "stream stalled ... all providers exhausted".
//
// THE FIX: the reservation is PROCESS-WIDE — every rotator built from the
// same pool shares ONE lease, so a child NEVER takes the provider another
// worker is using.

static void test_rotators_from_the_same_pool_share_the_reservation() {
  const auto pool = mkProviders({"a", "b", "c"});
  nexus::ApiKeyRotator parent(pool);   // the agent's client
  nexus::ApiKeyRotator child(pool);    // a subagent child's OWN client
  const std::size_t p0 = parent.acquireProviderIndex();
  const std::size_t p1 = child.acquireProviderIndex();
  CHECK(p0 != nexus::ApiKeyRotator::kNoProvider);
  CHECK(p1 != nexus::ApiKeyRotator::kNoProvider);
  // THE REGRESSION PIN: the child must NOT take the provider the parent
  // holds. Before the shared lease both rotators started at index 0.
  CHECK(p0 != p1);
}

static void test_rotators_from_different_pools_do_not_share() {
  nexus::ApiKeyRotator a(mkProviders({"a", "b"}));
  nexus::ApiKeyRotator b(mkProviders({"x", "y"}));
  CHECK_EQ(a.acquireProviderIndex(), 0);
  // A DIFFERENT pool (different endpoints) has its own lease → index 0 is
  // free for it.
  CHECK_EQ(b.acquireProviderIndex(), 0);
}

static void test_release_by_one_client_frees_it_for_another() {
  const auto pool = mkProviders({"a", "b"});
  nexus::ApiKeyRotator parent(pool);
  nexus::ApiKeyRotator child(pool);
  const std::size_t p0 = parent.acquireProviderIndex();
  const std::size_t p1 = child.acquireProviderIndex();
  CHECK(p0 != nexus::ApiKeyRotator::kNoProvider);
  CHECK(p1 != nexus::ApiKeyRotator::kNoProvider);
  CHECK(p0 != p1);
  // The pool is saturated (2 providers, 2 holders).
  CHECK_EQ(child.acquireProviderIndex(), nexus::ApiKeyRotator::kNoProvider);
  // The parent's flight lands → the provider is free → the child takes it.
  parent.releaseProviderIndex(p0);
  const std::size_t p2 = child.acquireProviderIndex();
  CHECK_EQ(p2, p0);
}

static void test_the_shared_lease_hands_out_the_next_provider_index() {
  const auto pool = mkProviders({"a", "b", "c"});
  nexus::ApiKeyRotator parent(pool);
  nexus::ApiKeyRotator child(pool);
  // THE ROUND-ROBIN (the operator: "it should advance to next provider
  // index"): the hand-out cursor is process-wide, so the workers take the
  // pool in order — index 0, 1, 2 — not all index 0.
  CHECK_EQ(parent.acquireProviderIndex(), 0);
  CHECK_EQ(child.acquireProviderIndex(), 1);
  CHECK_EQ(parent.acquireProviderIndex(), 2);
}

// THE ONE-PROVIDER POOL: there is no "next provider index" to advance to —
// the workers keep the old shared behavior ✓ (the parallel subagent waves
// stay parallel ✓ — the overlap contract the subagent test pins ✓).
static void test_single_provider_pool_is_not_reserved() {
  nexus::ApiKeyRotator r(mkProviders({"only"}));
  const std::size_t i0 = r.acquireProviderIndex();
  CHECK_EQ(i0, 0);
  // The pool is NOT saturated — a second worker may use it ✓ (there is no
  // other provider to advance to ✓).
  const std::size_t i1 = r.acquireProviderIndex();
  CHECK_EQ(i1, 0);
  CHECK(!r.isProviderHeld(0));
}

static void test_set_current_index_repoints_the_rotator() {  nexus::ApiKeyRotator r(mkProviders({"a", "b", "c"}));
  r.setCurrentIndex(2);
  CHECK_EQ(r.currentProvider().apiKey, "c");
  // Out-of-range → ignored (the rotator keeps its position).
  r.setCurrentIndex(99);
  CHECK_EQ(r.currentProvider().apiKey, "c");
}


int main() {
  test_empty_rotator_is_a_noop();
  test_single_key_pool_does_not_rotate_immediately();
  test_rotates_to_next_key_without_sleeping();
  test_wraps_around_when_pool_exhausted();
  test_reset_clears_bookkeeping();
  test_reset_reopens_the_round_after_exhaustion();
  test_blanks_dropped_from_pool();
  test_set_keys_replaces_and_resets();
  test_advance_for_next_request_round_robins();
  test_start_index_seeds_per_prompt_round_robin();
  test_advance_for_next_request_is_noop_for_small_pool();
  test_advance_for_next_request_does_not_clear_bookkeeping();
  test_parse_retry_after_delta_seconds();
  test_parse_retry_after_caps_large_values();
  test_parse_retry_after_http_date();
  test_parse_retry_after_invalid_returns_nullopt();
  test_retry_after_hint_records_latest_for_exhaustion_wait();
  test_retry_after_fallback_when_no_hint_seen();
  test_acquire_hands_out_distinct_providers();
  test_release_frees_the_provider_for_the_next_worker();
  test_preferred_provider_is_taken_when_free();
  test_preferred_provider_that_is_held_is_skipped();
  test_held_state_is_observable();
  test_rotators_from_the_same_pool_share_the_reservation();
  test_rotators_from_different_pools_do_not_share();
  test_release_by_one_client_frees_it_for_another();
  test_the_shared_lease_hands_out_the_next_provider_index();
  test_single_provider_pool_is_not_reserved();
  test_set_current_index_repoints_the_rotator();

  if (g_failures == 0) {
    std::printf("ALL TESTS PASSED\n");
    return 0;
  }
  std::fprintf(stderr, "%d test(s) FAILED\n", g_failures);
  return 1;
}
