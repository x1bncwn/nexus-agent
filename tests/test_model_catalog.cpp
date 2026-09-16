// model catalog: the table is NOT hardcoded — a models.dev-shaped JSON
// cache file is loaded, then queried (exact + provider-prefix-normalized).
// Network refresh is exercised against a file:// fixture (no live network).
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

#include "model_catalog.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

static std::string tmpPath(const char* name) {
  return std::string("/tmp/nexus-test-") + name + "-" +
         std::to_string((long long)getpid()) + ".json";
}

int main() {
  using namespace nexus;

  // --- 1. load from cache -------------------------------------------------
  const std::string cache = tmpPath("catalog-cache");
  {
    std::ofstream f(cache);
    f << R"({"fetched_at": 1758000000, "models": {
        "z-ai/glm-5.3": 1048576,
        "deepseek-ai/deepseek-v4-pro": 1048576,
        "moonshotai/kimi-k3": 1048576,
        "qwen/qwen3.5-397b-a17b": 262144,
        "deepseek-ai/deepseek-r1": 128000
      }})";
  }
  catalogLoad(cache);

  CHECK(catalogContextLength("") == 0);
  CHECK(catalogContextLength("totally/unknown-model-99") == 0);

  // Exact ids.
  CHECK(catalogContextLength("z-ai/glm-5.3") == 1048576);
  CHECK(catalogContextLength("qwen/qwen3.5-397b-a17b") == 262144);
  // Normalized: bare model name resolves its provider-prefixed entry; case
  // differences collapse.
  CHECK(catalogContextLength("glm-5.3") == 1048576);
  CHECK(catalogContextLength("MoonshotAI/KIMI-K3") == 1048576);
  // Suffixful ids: "deepseek-v4-pro-0813" must still land on the v4 row.
  CHECK(catalogContextLength("deepseek-ai/deepseek-v4-pro-0813") == 1048576);

  // --- 2. refresh via a file:// fixture (no network) ----------------------
  const std::string fixture = tmpPath("catalog-fixture");
  {
    std::ofstream f(fixture);
    // models.dev api.json shape: provider root → models → {id: {limit:
    // {context}}}.
    f << R"({"nvidia": {"models": {
           "acme/acme-mega-1": {"limit": {"context": 222222}},
           "acme/acme-tiny":   {"limit": {"context": 4096}}
         }},
         "other-vendor": {"models": {
           "other/vision-1": {"limit": {"context": 65536}}
         }}})";
  }
  std::string err;
  CHECK(catalogRefresh(cache, &err, "file://" + fixture));
  CHECK(err.empty());
  CHECK(catalogContextLength("acme/acme-mega-1") == 222222);
  CHECK(catalogContextLength("vision-1") == 65536);
  // Old entries are GONE after a fresh refresh (the cache IS the source).
  CHECK(catalogContextLength("z-ai/glm-5.3") == 0);

  // A bad URL must fail cleanly and NOT clobber the in-memory catalog.
  const long long keep = catalogContextLength("acme/acme-mega-1");
  CHECK(!catalogRefresh(cache, &err, "file:///nonexistent-no-such-file"));
  CHECK(!err.empty());
  CHECK(catalogContextLength("acme/acme-mega-1") == keep);

  std::remove(cache.c_str());
  std::remove(fixture.c_str());

  if (failures == 0) std::printf("PASS: test_model_catalog\n");
  return failures ? 1 : 0;
}
