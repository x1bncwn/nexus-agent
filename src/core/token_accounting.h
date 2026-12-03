// Pure token-accounting helpers, shared by the LLM client and unit-tested
// directly (header-only, no curl/SQLite). Mirrors kimi-code's `extractUsage`:
// the *uncached* input (`prompt_tokens - cached_tokens - cache_write`) is the
// real per-turn conversation growth — a tool loop that re-sends a growing,
// mostly-cached history reports a large `prompt_tokens` but only a small
// delta.
//
// The `contextTotal` field is OPENCODE PARITY (packages/tui/src/util/session.ts
// `contextUsage()`): the LAST assistant message's
// input + output + reasoning + cache.read + cache.write. For OpenAI-shaped
// usage the cache subsets live inside `prompt_tokens` and reasoning lives
// inside `completion_tokens`, so the total is `prompt_tokens +
// completion_tokens`; a provider that counts reasoning BESIDE completion
// (Gemini-through-Copilot) says so through `total_tokens`, and only then is
// the reasoning added again.
//
// Providers report the cached prefix either as a top-level `cached_tokens`
// (Moonshot-style), `prompt_cache_hit_tokens` (DeepSeek),
// `cache_read_input_tokens` (DigitalOcean), or under
// `prompt_tokens_details.cached_tokens` (OpenAI/NIM-style). Top-level forms
// win; cache writes come from `prompt_tokens_details.cache_write_tokens` or
// the top-level `cache_created_input_tokens`. Reasoning comes from
// `completion_tokens_details.reasoning_tokens` or the top-level
// `reasoning_tokens`.
#ifndef NEXUS_TOKEN_ACCOUNTING_H_
#define NEXUS_TOKEN_ACCOUNTING_H_

#include <json/json.h>

namespace nexus {

struct TokenAccounting {
  long long uncachedInput = 0;  // prompt_tokens - cache read - cache write (>= 0)
  long long output = 0;         // completion_tokens (inclusive; reasoning may
                                // be a subset of it)
  long long cacheRead = 0;      // cached prefix re-read
  long long cacheWrite = 0;     // cache-created prefix (also inside prompt)
  long long reasoning = 0;      // reasoning tokens (inside output unless the
                                // provider's total_tokens says otherwise)
  long long contextTotal = 0;   // opencode contextUsage() parity: the last
                                // response's full context occupancy
};

/// Extract the input / output / cache / reasoning split and the
/// opencode-parity context total from an OpenAI-compatible `usage` object.
inline TokenAccounting accountUsage(const Json::Value& usage) {
  TokenAccounting a;
  const long long in = usage.get("prompt_tokens", 0).asLargestInt();
  const long long out = usage.get("completion_tokens", 0).asLargestInt();
  const long long total = usage.get("total_tokens", 0).asLargestInt();
  const Json::Value promptDetails =
      usage.get("prompt_tokens_details", Json::Value());

  // Cache read: top-level forms win over the details object (the legacy
  // contract); a provider that reports both is trusted at the top level.
  long long cached = usage.get("cached_tokens", 0).asLargestInt();
  if (cached == 0)
    cached = usage.get("prompt_cache_hit_tokens", 0).asLargestInt();
  if (cached == 0)
    cached = usage.get("cache_read_input_tokens", 0).asLargestInt();
  if (cached == 0)
    cached = promptDetails.get("cached_tokens", 0).asLargestInt();
  if (cached > in) cached = in;  // clamp: never negative uncached input

  long long cacheWrite =
      promptDetails.get("cache_write_tokens", 0).asLargestInt();
  if (cacheWrite == 0)
    cacheWrite = usage.get("cache_created_input_tokens", 0).asLargestInt();

  long long reasoning =
      usage.get("reasoning_tokens", 0).asLargestInt();
  if (reasoning == 0)
    reasoning = usage.get("completion_tokens_details", Json::Value())
                    .get("reasoning_tokens", 0)
                    .asLargestInt();

  a.uncachedInput = in - cached - cacheWrite;
  if (a.uncachedInput < 0) a.uncachedInput = 0;
  a.output = out;
  a.cacheRead = cached;
  a.cacheWrite = cacheWrite;
  a.reasoning = reasoning;

  // opencode's `contextUsage()`: input + output + reasoning + cache.read +
  // cache.write. OpenAI-shaped usage folds the cache subsets into the prompt
  // and reasoning into the completion, so the sum is prompt + completion.
  // The one exception: a provider reporting reasoning beside completion
  // shows up as total_tokens == prompt + completion + reasoning — then (and
  // only then) the reasoning is added to the completion it sits beside.
  a.contextTotal = in + out;
  if (reasoning > 0 && total > 0 && total == in + out + reasoning)
    a.contextTotal += reasoning;
  return a;
}

}  // namespace nexus

#endif  // NEXUS_TOKEN_ACCOUNTING_H_
