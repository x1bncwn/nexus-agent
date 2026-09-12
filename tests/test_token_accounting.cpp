// Pins token_accounting.h: uncached input = prompt_tokens - cached_tokens,
// with cache-read sourced from top-level `cached_tokens` or
// `prompt_tokens_details.cached_tokens`, and clamping so it never goes negative.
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

  if (failures == 0) std::printf("token_accounting tests PASSED\n");
  return failures == 0 ? 0 : 1;
}