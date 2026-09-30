#ifndef NEXUS_API_KEY_ROTATOR_H
#define NEXUS_API_KEY_ROTATOR_H

#include <chrono>
#include <cstddef>
#include <ctime>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "provider.h"

namespace nexus {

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

private:
  void rotateLocked();

  mutable std::mutex mutex_;
  std::vector<Provider> keys_;
  std::size_t currentIndex_ = 0;
  // Number of 429s seen since the last reset(). When this reaches keys_.size()
  // (or 1 when keys_ is empty), the pool is considered exhausted.
  std::size_t triedSinceReset_ = 0;
  std::optional<std::chrono::seconds> lastRetryAfter_;
};

} // namespace nexus

#endif // NEXUS_API_KEY_ROTATOR_H
