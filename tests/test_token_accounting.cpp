// Pins token_accounting.h: uncached input = prompt_tokens - (cache read +
// cache write), with the cache fields honoring the provider locations, and
// the opencode-parity context total (input + output + reasoning + cache read
// + cache write — which reduces to prompt + completion for OpenAI-shaped
// usage, adding reasoning only when the provider counts it beside completion).
#include <cstdio>

#include <json/json.h>

#include "token_accounting.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

static Json::Value usage(long long prompt, long long completion,
                         long long topCached, long long detailCached) {
  Json::Value u;
  u["prompt_tokens"] = (Json::Int64)prompt;
  u["completion_tokens"] = (Json::Int64)completion;
  if (topCached >= 0) u["cached_tokens"] = (Json::Int64)topCached;
  if (detailCached >= 0) {
    Json::Value details;
    details["cached_tokens"] = (Json::Int64)detailCached;
    u["prompt_tokens_details"] = details;
  }
  return u;
}

int main() {
  using nexus::TokenAccounting;
  using nexus::accountUsage;

  // No cache: uncached == full prompt.
  {
    TokenAccounting a = accountUsage(usage(5000, 200, -1, -1));
    CHECK(a.uncachedInput == 5000);
    CHECK(a.output == 200);
    CHECK(a.cacheRead == 0);
  }

  // NIM-style: cached under prompt_tokens_details.
  {
    TokenAccounting a = accountUsage(usage(22000, 82, -1, 21000));
    CHECK(a.uncachedInput == 1000);
    CHECK(a.output == 82);
    CHECK(a.cacheRead == 21000);
  }

  // Moonshot-style: top-level cached_tokens takes precedence over details.
  {
    TokenAccounting a = accountUsage(usage(22000, 82, 21000, 20000));
    CHECK(a.uncachedInput == 1000);
    CHECK(a.cacheRead == 21000);
  }

  // Cache fully covers the prompt (pure re-read): uncached == 0, not negative.
  {
    TokenAccounting a = accountUsage(usage(5000, 10, 5000, -1));
    CHECK(a.uncachedInput == 0);
    CHECK(a.cacheRead == 5000);
  }

  // Malformed: cached > prompt is clamped so uncached never goes negative.
  {
    TokenAccounting a = accountUsage(usage(5000, 10, 9000, -1));
    CHECK(a.uncachedInput == 0);
    CHECK(a.cacheRead == 5000);  // clamped to prompt
  }

  // --- the opencode-parity context total ----------------------------------
  // opencode's contextUsage() sums the LAST assistant message's
  // input + output + reasoning + cache.read + cache.write
  // (packages/tui/src/util/session.ts). For OpenAI-shaped usage the cache
  // subsets live inside prompt_tokens and reasoning lives inside
  // completion_tokens, so the total is prompt + completion.

  // No cache: total = prompt + completion.
  {
    TokenAccounting a = accountUsage(usage(5000, 200, -1, -1));
    CHECK(a.contextTotal == 5200);
  }

  // NIM-style cache read: the cached prefix is INSIDE prompt_tokens, so the
  // total stays prompt + completion (not uncached + completion).
  {
    TokenAccounting a = accountUsage(usage(22000, 82, -1, 21000));
    CHECK(a.contextTotal == 22082);
  }

  // OpenAI reasoning: completion_tokens is inclusive, total_tokens equals
  // prompt + completion — reasoning must NOT be added twice.
  {
    Json::Value u = usage(5000, 800, -1, -1);
    u["total_tokens"] = (Json::Int64)5800;
    u["completion_tokens_details"]["reasoning_tokens"] = (Json::Int64)300;
    TokenAccounting a = accountUsage(u);
    CHECK(a.reasoning == 300);
    CHECK(a.contextTotal == 5800);
  }

  // Reasoning counted BESIDE completion (Gemini-through-Copilot):
  // total_tokens == prompt + completion + reasoning, so the total adds the
  // reasoning tokens to the completion they are not inside of.
  {
    Json::Value u = usage(5000, 200, -1, -1);
    u["total_tokens"] = (Json::Int64)5350;
    u["reasoning_tokens"] = (Json::Int64)150;
    TokenAccounting a = accountUsage(u);
    CHECK(a.reasoning == 150);
    CHECK(a.contextTotal == 5350);
  }

  // Cache write is a SUBSET of prompt_tokens too: uncached input subtracts
  // it, the total does not add it.
  {
    Json::Value u = usage(10000, 100, -1, 4000);
    u["prompt_tokens_details"]["cache_write_tokens"] = (Json::Int64)2000;
    u["total_tokens"] = (Json::Int64)10100;
    TokenAccounting a = accountUsage(u);
    CHECK(a.cacheRead == 4000);
    CHECK(a.cacheWrite == 2000);
    CHECK(a.uncachedInput == 4000);
    CHECK(a.contextTotal == 10100);
  }

  // Alternative provider locations (DeepSeek / DigitalOcean), as opencode's
  // OpenAI mapping accepts them: prompt_cache_hit_tokens + cache_created.
  {
    Json::Value u;
    u["prompt_tokens"] = (Json::Int64)9000;
    u["completion_tokens"] = (Json::Int64)50;
    u["prompt_cache_hit_tokens"] = (Json::Int64)7000;
    u["cache_created_input_tokens"] = (Json::Int64)500;
    u["total_tokens"] = (Json::Int64)9050;
    TokenAccounting a = accountUsage(u);
    CHECK(a.cacheRead == 7000);
    CHECK(a.cacheWrite == 500);
    CHECK(a.uncachedInput == 1500);
    CHECK(a.contextTotal == 9050);
  }

  // An empty usage object has no context total (never a fabricated number).
  {
    TokenAccounting a = accountUsage(Json::Value(Json::objectValue));
    CHECK(a.contextTotal == 0);
  }

  if (failures == 0) std::printf("token_accounting tests PASSED\n");
  return failures == 0 ? 0 : 1;
}