// Pins the CONTEXT WINDOW resolution (src/core/context_window.h).
//
// WHY THIS EXISTS (2026-11-15): the operator's live model
// (minimax-m3.1-flash on NIM) resolves to 262144 through the model catalog
// (models.dev's nvidia entry) while the SAME model id is a 1M-window model
// everywhere else — the catalog entry is the outlier, not the model. The
// window must therefore come from DATA the operator controls (the provider
// block that names the model), never from a constant in the code.
//
// PRECEDENCE (pinned here):
//   1. the PROVIDER pool's floor — the smallest window any endpoint in the
//      rotation may enforce (a rotation-wide request must fit the worst
//      endpoint);
//   2. the explicit global inference.max_context_tokens;
//   3. the model catalog;
//   4. 0 = unresolved (the loud-warning path — never a guessed number).
#include <cstdio>

#include <vector>

#include "core/context_window.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using nexus::ContextWindow;
using nexus::ContextWindowSource;
using nexus::Provider;

static Provider prov(long long window) {
  Provider p;
  p.name = "p";
  p.maxContextTokens = window;
  return p;
}

int main() {
  // Nothing resolves it: 0 + the unresolved source (the loud warning).
  {
    ContextWindow w = nexus::resolveContextWindow({}, 0, 0);
    CHECK(w.tokens == 0);
    CHECK(w.source == ContextWindowSource::kUnresolved);
  }

  // The catalog alone.
  {
    ContextWindow w = nexus::resolveContextWindow({}, 0, 262144);
    CHECK(w.tokens == 262144);
    CHECK(w.source == ContextWindowSource::kCatalog);
  }

  // The explicit global beats the catalog.
  {
    ContextWindow w = nexus::resolveContextWindow({}, 1048576, 262144);
    CHECK(w.tokens == 1048576);
    CHECK(w.source == ContextWindowSource::kExplicit);
  }

  // A provider block beats BOTH the explicit global and the catalog: the
  // provider block names the model and the endpoint that serves it.
  {
    std::vector<Provider> pool{prov(1048576)};
    ContextWindow w = nexus::resolveContextWindow(pool, 262144, 262144);
    CHECK(w.tokens == 1048576);
    CHECK(w.source == ContextWindowSource::kProvider);
    CHECK(!w.partialPool);
  }

  // The pool's FLOOR: a rotation may land on any endpoint, so the smallest
  // declared window wins.
  {
    std::vector<Provider> pool{prov(1048576), prov(262144), prov(1048576)};
    ContextWindow w = nexus::resolveContextWindow(pool, 0, 1048576);
    CHECK(w.tokens == 262144);
    CHECK(w.source == ContextWindowSource::kProvider);
  }

  // A partial pool (some endpoints declare, others do not) is FLAGGED: the
  // undeclared ones may enforce a smaller window than the floor.
  {
    std::vector<Provider> pool{prov(1048576), prov(0)};
    ContextWindow w = nexus::resolveContextWindow(pool, 0, 0);
    CHECK(w.tokens == 1048576);
    CHECK(w.source == ContextWindowSource::kProvider);
    CHECK(w.partialPool);
  }

  // A provider window of 0 is UNSET, not "zero tokens": it inherits.
  {
    std::vector<Provider> pool{prov(0)};
    ContextWindow w = nexus::resolveContextWindow(pool, 0, 262144);
    CHECK(w.tokens == 262144);
    CHECK(w.source == ContextWindowSource::kCatalog);
  }

  if (failures == 0) std::printf("test_context_window: all cases passed\n");
  return failures == 0 ? 0 : 1;
}
