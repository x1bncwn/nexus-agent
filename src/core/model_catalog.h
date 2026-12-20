#ifndef NEXUS_MODEL_CATALOG_H
#define NEXUS_MODEL_CATALOG_H

// Model → context-window catalog, NOT hardcoded. NIM's /v1/models returns
// only {id, object, created, owned_by} (no context_length) and its catalog
// churns weekly, so we fetch the models.dev dataset (the same source
// opencode indexes) over HTTPS and cache it locally as JSON.
//
// Cache file v2 (provider identity preserved — the same model id exists
// under many providers with different windows):
//   {"version":2,"fetched_at":<epoch s>,"etag":"<server etag>",
//    "providers":{"nvidia":{"models":{"<model-id>":{"context":N}}}}}
// A v1 cache ("models": {id: N}) still loads into a provider-less bucket so
// global lookups keep working, and it counts as STALE BY FORMAT: the next
// resolution refreshes it into v2 (a flattened cache cannot be trusted to
// carry the configured provider's window).
//
// Provider → catalog linkage is by PROVIDER ID (the models.dev id, e.g.
// "nvidia"), never by API URL. Resolution precedence is decided by the
// CALLER (llama_client):
//   1. explicit inference.max_context_tokens in config — ALWAYS wins;
//   2. catalogContextLength(model, catalog_provider) — this catalog;
//   3. 0 = unresolved (UI warns loudly; we never guess a window).
//
// Threading: lookup is read-only after init; refresh and load take an
// internal mutex. The network only moves inside catalogRefresh() (or the
// refresh callback passed to catalogResolve), never under the mutex.

#include <functional>
#include <string>

namespace nexus {

// Load the cache file into memory (no-op when missing/unparseable — lookups
// just return 0 until a successful refresh). Call once at startup.
void catalogLoad(const std::string& cachePath);

// Fetch the models.dev dataset and rewrite the cache file (v2). Returns false
// on network/parse failure (existing in-memory data is left intact). The test
// seam: `urlOverride` lets tests point at a file:// fixture without a
// network. Exposed for the /models command and on-miss auto-refresh.
//
// The fetch asks for gzip (the payload is ~6.9 MB raw, ~700 KB compressed)
// and speaks ETag: a cached etag is sent back as If-None-Match and an HTTP
// 304 means "unchanged" (a SUCCESS — the catalog survives and its age is
// bumped). ONE refresh runs at a time: a caller that arrives during a
// refresh waits for it instead of starting a second download.
bool catalogRefresh(const std::string& cachePath,
                    std::string* errOut = nullptr,
                    const std::string& urlOverride = "");

// Kick ONE refresh off the caller's thread and return immediately. The boot
// path uses this: a stale catalog must never delay the UI by the fetch
// timeout.
//
// THREAD CONTRACT: the worker is detached and owns everything it touches
// (the cache path and the URL are copied by value). It writes only the cache
// file (atomically — a temp file plus rename) and the mutex-guarded catalog
// state; it never touches the actor mailbox, the UI, or the agent. A process
// that exits mid-fetch leaves the previous cache file intact. Concurrent
// kickoffs collapse into one fetch (see catalogRefresh's single-flight).
void catalogRefreshAsync(const std::string& cachePath,
                         const std::string& urlOverride = "");

// Look up a model's context window, scoped to the configured provider's
// models.dev entry. Order:
//   1. provider-scoped exact model id (skipped when catalogProvider is empty);
//   2. provider-scoped sparse-key tail match (longest tail wins);
//   3. global exact id — ONLY when every provider that defines it agrees;
//      conflicting windows are ambiguous → 0 + WARN (never a guess);
//   4. global longest-tail match under the same agreement rule;
//   5. 0 = unknown (never a guessed default).
// Provider/model ids match case-insensitively.
long long catalogContextLength(const std::string& modelId,
                               const std::string& catalogProvider = "");

// Look up a model's window; on a miss, run `refreshFn()` at most ONCE per
// process, then retry. Cache AGE is not a sufficient miss signal: a cache
// refreshed days ago can still lack a model released since, and the weekly
// stale window would never fetch it. Thread-safe; refreshFn runs WITHOUT the
// catalog mutex held (it is the network/filesystem seam). Returns 0 when the
// model is still unknown.
long long catalogResolve(const std::string& modelId,
                         const std::string& catalogProvider,
                         const std::function<bool()>& refreshFn);

// True when the currently-loaded cache is older than the refresh window.
bool catalogIsStale();

}  // namespace nexus

#endif  // NEXUS_MODEL_CATALOG_H
