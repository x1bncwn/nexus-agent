// model catalog: the table is NOT hardcoded — a models.dev-shaped JSON
// cache file is loaded, then queried (exact + provider-prefix-normalized).
// Network refresh is exercised against a file:// fixture (no live network).
#include <cstdio>
#include <cstdlib>
#include <ctime>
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
    // Deliberately fresh timestamp: a v1 cache is stale BY FORMAT regardless
    // of age (it carries no provider identity).
    f << R"({"fetched_at": )" << (long long)std::time(nullptr) << R"(, "models": {
        "z-ai/glm-5.3": 1048576,
        "deepseek-ai/deepseek-v4-pro": 1048576,
        "moonshotai/kimi-k3": 1048576,
        "qwen/qwen3.5-397b-a17b": 262144,
        "deepseek-ai/deepseek-r1": 128000
      }})";
  }
  catalogLoad(cache);
  CHECK(catalogIsStale());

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

  /// v2 cache: provider identity preserved.
  const std::string v2 = tmpPath("catalog-v2");
  {
    std::ofstream f(v2);
    f << R"({"version": 2, "fetched_at": 1, "providers": {
        "nvidia": {"models": {
          "minimaxai/minimax-m3.1-flash": {"context": 262144},
          "deepseek-ai/deepseek-v4.1-flash": {"context": 1000000},
          "shared/model-a": {"context": 32000}
        }},
        "openrouter": {"models": {
          "minimaxai/minimax-m3.1-flash": {"context": 1048576},
          "shared/model-a": {"context": 32000}
        }}
      }})";
  }
  catalogLoad(v2);
  CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash", "nvidia") == 262144);
  CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash", "openrouter") == 1048576);
  CHECK(catalogContextLength("MINIMAXAI/MINIMAX-M3.1-FLASH", "NVIDIA") == 262144);
  // Divergent providers → ambiguous → 0 (never a random provider's window).
  CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash") == 0);
  // Agreement across providers resolves.
  CHECK(catalogContextLength("shared/model-a") == 32000);
  // Sparse-key suffix still resolves INSIDE the chosen provider.
  CHECK(catalogContextLength("deepseek-ai/deepseek-v4.1-flash-1017",
                             "nvidia") == 1000000);
  CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash",
                             "unknown-provider") == 0);

  /// Miss → refresh ONCE per process (regardless of cache age), then retry.
  const std::string wire = tmpPath("catalog-v2-wire");
  {
    std::ofstream f(wire);
    f << R"({"nvidia": {"models": {
           "late/model-x": {"limit": {"context": 777777}}
         }}})";
  }
  int refreshCalls = 0;
  auto refresh = [&]() {
    ++refreshCalls;
    std::string e;
    return catalogRefresh(v2, &e, "file://" + wire);
  };
  CHECK(catalogResolve("late/model-x", "nvidia", refresh) == 777777);
  CHECK(refreshCalls == 1);
  CHECK(catalogResolve("still/missing", "nvidia", refresh) == 0);
  CHECK(refreshCalls == 1);

  // --- 2. refresh via a file:// fixture (no network) ----------------------
  const std::string fixture = tmpPath("catalog-fixture");
  {
    std::ofstream f(fixture);
    // models.dev api.json shape: provider root → models → {id: {limit:
    // {context}}}.
    f << R"({"nvidia": {"models": {
           "acme/acme-mega-1": {"limit": {"context": 222222}},
           "acme/acme-tiny":   {"limit": {"context": 4096}},
           "shared/dual-1":    {"limit": {"context": 111000}}
         }},
         "other-vendor": {"models": {
           "other/vision-1": {"limit": {"context": 65536}},
           "shared/dual-1":  {"limit": {"context": 222000}}
         }}})";
  }
  std::string err;
  CHECK(catalogRefresh(cache, &err, "file://" + fixture));
  CHECK(err.empty());
  CHECK(catalogContextLength("acme/acme-mega-1") == 222222);
  CHECK(catalogContextLength("vision-1") == 65536);
  CHECK(catalogContextLength("shared/dual-1", "nvidia") == 111000);
  CHECK(catalogContextLength("shared/dual-1", "other-vendor") == 222000);
  CHECK(catalogContextLength("shared/dual-1") == 0);
  // The refresh rewrote the cache in v2 (provider identity preserved).
  {
    std::ifstream in(cache);
    std::string body((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    CHECK(body.find("\"version\"") != std::string::npos);
    CHECK(body.find("\"providers\"") != std::string::npos);
  }
  catalogLoad(cache);
  CHECK(catalogContextLength("shared/dual-1", "nvidia") == 111000);
  CHECK(catalogContextLength("shared/dual-1", "other-vendor") == 222000);
  CHECK(catalogContextLength("shared/dual-1") == 0);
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
