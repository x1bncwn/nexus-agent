// Pure token-accounting helpers, shared by the LLM client and unit-tested
// directly (header-only, no curl/SQLite). Mirrors kimi-code's `extractUsage`:
// the *uncached* input (`prompt_tokens - cached_tokens`) is the real per-turn
// conversation growth — a tool loop that re-sends a growing, mostly-cached
// history reports a large `prompt_tokens` but only a small delta.
//
// Providers report the cached prefix either as a top-level `cached_tokens`
// (Moonshot-style) or under `prompt_tokens_details.cached_tokens`
// (OpenAI/NIM-style). Both are honored, top-level wins.
#ifndef NEXUS_TOKEN_ACCOUNTING_H_
#define NEXUS_TOKEN_ACCOUNTING_H_

#include <json/json.h>

namespace nexus {

struct TokenAccounting {
  long long uncachedInput = 0;  // prompt_tokens - cached_tokens (>= 0)
  long long output = 0;         // completion_tokens
  long long cacheRead = 0;      // cached_tokens
};

/// Extract the uncached-input / output / cache-read split from an
/// OpenAI-compatible `usage` object.
inline TokenAccounting accountUsage(const Json::Value& usage) {
  TokenAccounting a;
  const long long in = usage.get("prompt_tokens", 0).asLargestInt();
  const long long out = usage.get("completion_tokens", 0).asLargestInt();

  long long cached = usage.get("cached_tokens", 0).asLargestInt();
  if (cached == 0) {
    cached = usage.get("prompt_tokens_details", Json::Value())
                 .get("cached_tokens", 0)
                 .asLargestInt();
  }
  if (cached > in) cached = in;  // clamp: never negative uncached input

  a.uncachedInput = in - cached;
  a.output = out;
  a.cacheRead = cached;
  return a;
}

}  // namespace nexus

#endif  // NEXUS_TOKEN_ACCOUNTING_H_