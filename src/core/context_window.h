#ifndef NEXUS_CONTEXT_WINDOW_H
#define NEXUS_CONTEXT_WINDOW_H

/// The context-window resolution (2026-11-15).
///
/// WHY (the operator's live report): the operator's model
/// (minimax-m3.1-flash on NIM) resolves to 262144 through the model catalog
/// — models.dev's `nvidia` entry — while the SAME model id is a 1M-window
/// model at every other provider (and the catalog's own description for the
/// nvidia entry says "1M context window"). The catalog entry is the outlier,
/// not the model: the window is DATA the operator controls (the provider
/// block that names the model and the endpoint serving it), never a constant
/// compiled into the agent.
///
/// PRECEDENCE (strict, no silent guessing):
///   1. the PROVIDER pool's floor — the smallest window any endpoint in the
///      rotation may enforce (a rotation-wide request must fit the WORST
///      endpoint, or the provider 400s with context_length);
///   2. the explicit global `inference.max_context_tokens`;
///   3. the model catalog (models.dev — refreshed on miss, cached on disk);
///   4. 0 = unresolved (the loud-warning path — never a guessed number).
///
/// The rule is header-only and pure: the resolution is unit-tested without a
/// network, a provider or a TUI (tests/test_context_window.cpp).

#include <vector>

#include "provider.h"

namespace nexus {

/// WHERE the engine's context window came from.
enum class ContextWindowSource {
  kUnresolved,  ///< nothing resolved it (0 = the loud warning path)
  kProvider,    ///< a provider block declared it (the pool's floor)
  kExplicit,    ///< the global inference.max_context_tokens
  kCatalog,     ///< the model catalog (models.dev)
};

/// The resolved window + its provenance.
struct ContextWindow {
  /// The window in tokens (0 = unresolved).
  long long tokens = 0;
  /// Where it came from (the status bar and the log name it).
  ContextWindowSource source = ContextWindowSource::kUnresolved;
  /// TRUE when only SOME providers in the pool declared a window: the
  /// undeclared ones may enforce a smaller one than the floor.
  bool partialPool = false;
};

/// The window the engine will use, and where it came from.
///
/// `providers` is the rotation pool (the per-provider `max_context_tokens`
/// blocks); `globalExplicit` is the top-level `inference.max_context_tokens`
/// (0 = unset); `catalogValue` is the catalog's answer for the current model
/// (0 = unknown).
inline ContextWindow resolveContextWindow(
    const std::vector<Provider>& providers, long long globalExplicit,
    long long catalogValue) {
  ContextWindow out;
  long long floor = 0;
  int declared = 0;
  for (const auto& p : providers) {
    if (p.maxContextTokens <= 0) continue;  // 0 = unset (inherit), not "0 tokens"
    ++declared;
    if (floor == 0 || p.maxContextTokens < floor) floor = p.maxContextTokens;
  }
  if (declared > 0) {
    out.tokens = floor;
    out.source = ContextWindowSource::kProvider;
    out.partialPool = declared < static_cast<int>(providers.size());
    return out;
  }
  if (globalExplicit > 0) {
    out.tokens = globalExplicit;
    out.source = ContextWindowSource::kExplicit;
    return out;
  }
  if (catalogValue > 0) {
    out.tokens = catalogValue;
    out.source = ContextWindowSource::kCatalog;
    return out;
  }
  return out;  // unresolved
}

/// The source's short name (the log line).
inline const char* contextWindowSourceName(ContextWindowSource s) {
  switch (s) {
    case ContextWindowSource::kProvider: return "provider block";
    case ContextWindowSource::kExplicit: return "operator override";
    case ContextWindowSource::kCatalog: return "catalog";
    case ContextWindowSource::kUnresolved: break;
  }
  return "unresolved";
}

}  // namespace nexus

#endif  // NEXUS_CONTEXT_WINDOW_H
