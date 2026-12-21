#ifndef NEXUS_API_KEY_ROTATOR_H
#define NEXUS_API_KEY_ROTATOR_H

#include <chrono>
#include <cstddef>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "provider.h"

namespace nexus {

// ================================================================
// THE PROCESS-WIDE LEASE (the operator's rule, 2026-12-17)
// ================================================================
//
// A provider is HELD for the worker that took it, until that worker
// releases it. The NEXT worker never gets the same provider while it is
// held — two concurrent workers never share one endpoint/key.
//
// WHY (the live evidence, read from the operator's own DB): the agent and
// its SIX subagent children each build their OWN LlamaClient + rotator
// from the SAME config, so every child started on pool index 0 — ALL SIX
// hit "nim-pool-2" (the three-provider chat pool's first entry) at once.
// The endpoint's concurrency limit answered 429, every child walked the
// pool on its own, and the turn died with "stream stalled (no data for
// 240s); all providers exhausted".
//
// THE LEASE IS PROCESS-WIDE: every rotator built from the SAME pool shares
// ONE lease, so a child NEVER takes the provider another worker is using.
// The pool is therefore the CONCURRENCY BOUND: a worker that finds every
// provider held WAITS (kNoProvider) until one is released.
class ProviderPoolLease {
 public:
  /// The "no provider available" sentinel (every provider is held).
  static constexpr std::size_t kNoProvider = static_cast<std::size_t>(-1);

  /// Build a lease over a pool of `poolSize` providers.
  explicit ProviderPoolLease(std::size_t poolSize);

  /// Take a provider for a worker that is about to run.
  ///
  /// @param preferred the index the caller wants (a rotated provider after a
  ///        429) — taken when it is FREE; otherwise the next FREE provider
  ///        from the hand-out cursor.
  /// @return the held index, or kNoProvider when every provider is held.
  ///         The caller must then WAIT for a release (the pool is the
  ///         concurrency bound).
  ///
  /// THE ONE-PROVIDER POOL: there is no "next provider index" to advance to
  /// — the workers keep the old shared behavior ✓ (the parallel subagent
  /// waves stay parallel ✓).
  ///
  /// Thread-safe: the lease's mutex guards the held set and the cursor.
  std::size_t acquire(std::size_t preferred = kNoProvider);

  /// Release a held provider (the worker's request left the wire).
  /// A no-op for an index that is not held.
  void release(std::size_t index);

  /// Whether the provider at `index` is currently held by a worker.
  bool isHeld(std::size_t index) const;

  /// How many providers are currently held.
  std::size_t heldCount() const;

  /// The pool size this lease covers.
  std::size_t poolSize() const;

 private:
  mutable std::mutex mutex_;
  std::vector<char> held_;
  // The hand-out cursor: the next provider a worker gets when it does not
  // insist on a specific one. It advances past every hand-out, so the
  // workers take the pool in order (the operator: "it should advance to
  // next provider index").
  std::size_t cursor_ = 0;
};

/// The PROCESS-WIDE lease for `pool` — shared by every rotator built from
/// the same pool (the agent, its subagent children, the sync calls).
///
/// The pool's identity is its ordered (endpoint, key) pairs: the MODEL is
/// excluded on purpose — the same endpoint with a different model is the
/// same endpoint for concurrency purposes, and the index mapping must stay
/// valid across a model override.
std::shared_ptr<ProviderPoolLease> sharedPoolLease(const std::vector<Provider>& pool);

// Pure, thread-safe logic for rotating through a pool of LLM providers on
// transient (especially 429) failures, and for deciding how long to wait
// before reusing an exhausted pool. Kept free of any curl/HTTP concerns so
// it can be exercised by unit tests directly.
//
// Each pool entry is a fully-configured `Provider` (endpoint + key + the
// provider-specific knobs that affect request shaping — see provider.h).
// Rotation advances through the pool; a 429 advances immediately (no
// sleep), and the pool-exhausted condition triggers a sleep honoring
// `Retry-After` before resuming.
//
// Lifecycle:
//   - the pool may be empty (single-provider configs; rotator is a no-op).
//   - On a 429, call onRateLimited(). If it returns true, the request should
//     be retried immediately using the new provider at currentIndex(). If
//     it returns false, ALL providers have been tried since the last reset;
//     the caller should sleep for currentRetryAfter() and may then retry
//     (rotation resumes).
//   - On any non-429 terminal outcome, call reset() to clear the bookkeeping.
//   - On a SUCCESSFUL response, call advanceForNextRequest() so the next
//     logical request starts on the next provider — free round-robin load
//     balancing across providers when none are 429ing. This is independent
//     of reset()/triedSinceReset_: it just bumps currentIndex_.
class ApiKeyRotator {
public:
  // Parses an HTTP `Retry-After` header value per RFC 7231. Accepts either:
  //   - delta-seconds (non-negative integer), or
  //   - HTTP-date in IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT").
  // Returns nullopt if the value is absent/blank/invalid. Caps the result at
  // maxSeconds to prevent pathological header values from blocking forever.
  static std::optional<std::chrono::seconds> parseRetryAfter(const std::string& headerValue,
                                                             std::chrono::seconds maxSeconds = std::chrono::seconds(120));

  ApiKeyRotator() = default;
  explicit ApiKeyRotator(std::vector<Provider> providers);
  // Seed at `startIndex` (wrapped): the ASYNC engine's per-request rotator
  // starts where the GLOBAL rotator currently points, so consecutive
  // prompts round-robin across the pool (the qt-irc contract that the
  // sync path honors via advanceForNextRequest).
  ApiKeyRotator(std::vector<Provider> providers, std::size_t startIndex);

  // Reload the entire provider pool. Resets rotation bookkeeping. The active
  // provider moves to index 0. Providers with an empty apiUrl are dropped
  // (a provider with no URL is unusable; an empty key is permitted because
  // some local endpoints genuinely need no auth).
  void setKeys(std::vector<Provider> providers);

  std::vector<Provider> keys() const;
  std::size_t size() const;
  // Current rotation position (the next-request seed for per-request
  // rotators).
  std::size_t currentIndex() const;
  bool empty() const;

  // Index of the provider the caller should currently use. For an empty
  // pool returns 0 (and currentProvider() returns a default-constructed
  // Provider with empty apiUrl/apiKey/model).
  std::size_t currentKeyIndex() const;
  Provider currentProvider() const;

  // To be called when the current provider got a 429.
  //   retryAfterHint: the parsed Retry-After header (if any) for the
  //   *current* provider, used to seed the wait when the pool is exhausted.
  // Returns true if the caller should retry IMMEDIATELY using the next
  // provider (pool not yet exhausted since last reset). Returns false if
  // every provider has now been tried since the last reset — in which case
  // the caller should sleep for currentRetryAfter() (capped) before retrying.
  bool onRateLimited(std::optional<std::chrono::seconds> retryAfterHint = std::nullopt);

  // How long the caller should sleep after onRateLimited() returns false.
  // Falls back to fallback if no Retry-After was seen since the last reset.
  std::chrono::seconds currentRetryAfter(std::chrono::seconds fallback = std::chrono::seconds(5)) const;

  // Clear rotation bookkeeping (call after a successful response, a terminal
  // non-429 error, or before starting a fresh logical request). Does NOT
  // reset currentIndex_ — the "where do I start next time" pointer is
  // sticky across requests (see advanceForNextRequest).
  void reset();

  // Bump currentIndex_ by one (mod pool size) for the NEXT logical request,
  // so successful requests round-robin across the pool. Does not touch
  // triedSinceReset_ or lastRetryAfter_. No-op if pool has <2 providers.
  // Call this once after performWithRotation returns a successful result.
  void advanceForNextRequest();

  // ================================================================
  // THE RESERVATION (the operator's rule, 2026-12-17)
  // ================================================================
  //
  // A provider is HELD for the worker that took it, until that worker
  // releases it. The NEXT worker never gets the same provider while it is
  // held — two concurrent workers never share one endpoint/key.
  //
  // The hold lives in the PROCESS-WIDE lease (see ProviderPoolLease) — every
  // rotator built from the same pool shares it, so the agent's children
  // (each with their own rotator) never collide on one provider.

  /// The "no provider available" sentinel (every provider is held).
  static constexpr std::size_t kNoProvider = ProviderPoolLease::kNoProvider;

  /// Take a provider for a worker that is about to run.
  ///
  /// @param preferred the index the caller wants (the per-request rotator's
  ///        current position) — taken when it is FREE; otherwise the next
  ///        FREE provider from the hand-out cursor.
  /// @return the held index, or kNoProvider when every provider is held.
  ///         The caller must then WAIT for a release (the pool is the
  ///         concurrency bound).
  ///
  /// Thread-safe: the lease's mutex guards the held set and the cursor.
  std::size_t acquireProviderIndex(std::size_t preferred = kNoProvider);

  /// Release a held provider (the worker's request left the wire).
  /// A no-op for an index that is not held.
  void releaseProviderIndex(std::size_t index);

  /// Whether the provider at `index` is currently held by a worker.
  bool isProviderHeld(std::size_t index) const;

  /// Diagnostics: the shared lease's live occupancy (how many providers are
  /// held right now) and the pool's size. Worker-thread diagnostics and the
  /// tests' flake probes.
  std::size_t leaseHeldCount() const;
  std::size_t leasePoolSize() const;

  /// The process-wide lease this rotator draws from (the pool's shared
  /// reservation). A caller that holds a provider releases it through THIS
  /// lease — never through a rotator whose pool may have been reloaded.
  std::shared_ptr<ProviderPoolLease> lease() const { return lease_; }

  /// Re-point this rotator at `index` (the global pool handed the worker a
  /// different provider than the rotator wanted). Out-of-range → ignored.
  void setCurrentIndex(std::size_t index);

private:
  void rotateLocked();

  mutable std::mutex mutex_;
  std::vector<Provider> keys_;
  std::size_t currentIndex_ = 0;
  // Number of 429s seen since the last reset(). When this reaches keys_.size()
  // (or 1 when keys_ is empty), the pool is considered exhausted.
  std::size_t triedSinceReset_ = 0;
  std::optional<std::chrono::seconds> lastRetryAfter_;
  // THE PROCESS-WIDE LEASE over this pool (the reservation).
  std::shared_ptr<ProviderPoolLease> lease_;
};

} // namespace nexus

#endif // NEXUS_API_KEY_ROTATOR_H
