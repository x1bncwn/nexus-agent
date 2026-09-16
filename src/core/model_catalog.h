#ifndef NEXUS_MODEL_CATALOG_H
#define NEXUS_MODEL_CATALOG_H

// Model → context-window catalog, NOT hardcoded. NIM's /v1/models returns
// only {id, object, created, owned_by} (no context_length) and its catalog
// churns weekly, so we fetch the models.dev dataset (the same source
// opencode indexes) over HTTPS and cache it locally as JSON:
//   {"fetched_at": <epoch s>, "models": {"z-ai/glm-5.3": 1048576, ...}}
//
// Resolution precedence is decided by the CALLER (llama_client):
//   1. explicit inference.max_context_tokens in config — ALWAYS wins;
//   2. catalogContextLength(model)  — this catalog;
//   3. 0 = unresolved (UI warns loudly; we never guess a window).
//
// Threading: lookup is read-only after init; refresh and load take an
// internal mutex. The network only moves inside catalogRefresh().

#include <string>

namespace nexus {

// Load the cache file into memory (no-op when missing/unparseable — lookups
// just return 0 until a successful refresh). Call once at startup.
void catalogLoad(const std::string& cachePath);

// Fetch the models.dev dataset and rewrite the cache file. Returns false on
// network/parse failure (existing in-memory data is left intact). The test
// seam: `urlOverride` lets tests point at a file:// fixture without a
// network. Exposed for the /models command and on-miss auto-refresh.
bool catalogRefresh(const std::string& cachePath,
                    std::string* errOut = nullptr,
                    const std::string& urlOverride = "");

// Look up the exact provider model id ("z-ai/glm-5.3"); when the exact id
// isn't present, normalized suffix/prefix matches are tried (handles
// "glm-5.3" vs "z-ai/glm-5.3" and version-suffix variants) — longest key
// wins. Returns 0 when unknown. NEVER a guessed default: unknown stays 0.
long long catalogContextLength(const std::string& modelId);

// True when the currently-loaded cache is older than the refresh window.
bool catalogIsStale();

}  // namespace nexus

#endif  // NEXUS_MODEL_CATALOG_H
