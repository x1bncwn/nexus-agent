// Catalog resolution + a small, cached https://models.dev fetch. See the
// header for the policy; this file is the mechanism.

#include "model_catalog.h"

#include <atomic>
#include <chrono>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <unordered_map>
#include <vector>

#include <curl/curl.h>

#include "core/json_util.h"
#include "logger.hpp"

namespace nexus {
namespace {

/// Provider id → model id → context window (both keys downcased). The empty
/// provider key holds legacy v1-cache entries: they carry no provider
/// identity, so they participate only in the global lookup stages.
using ModelWindows = std::unordered_map<std::string, long long>;
using ProviderWindows = std::unordered_map<std::string, ModelWindows>;

std::mutex gMu;
ProviderWindows gProviders;
long long gFetchedAt = 0;  // epoch seconds; 0 when nothing loaded
std::string gCachePath;    // last catalogLoad() path (refresh's default)
std::string gEtag;         // the last response ETag (If-None-Match on the next refresh)
std::atomic<bool> gMissRefreshDone{false};  // one on-miss fetch per process

// THE SINGLE-FLIGHT REFRESH (2026-12-11): one fetch at a time. A caller
// that arrives while a refresh is running WAITS for it (bounded by the
// fetch timeout) instead of starting a second ~700 KB download; the waiter
// then reads the catalog the running refresh wrote.
std::mutex gRefreshMu;
std::condition_variable gRefreshCv;
bool gRefreshRunning = false;
bool gRefreshLastOk = false;

constexpr long long kStaleAfterSec = 7 * 24 * 3600;  // weekly
constexpr const char* kModelsDevUrl = "https://models.dev/api.json";
constexpr int kCacheVersion = 2;

std::string downcase(std::string s) {
  for (auto& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

std::string tailOf(const std::string& id) {
  auto pos = id.rfind('/');
  return pos == std::string::npos ? id : id.substr(pos + 1);
}

std::string providerLabel(const std::string& provider) {
  return provider.empty() ? std::string("<legacy>") : provider;
}

void writeCache(const std::string& path, const ProviderWindows& providers,
                long long fetchedAt, const std::string& etag) {
  rapidjson::Document root;
  root.SetObject();
  auto& alloc = root.GetAllocator();
  root.AddMember("version", makeInt(kCacheVersion), alloc);
  root.AddMember("fetched_at", makeInt64(fetchedAt), alloc);
  if (!etag.empty())
    root.AddMember("etag", makeString(etag, alloc), alloc);
  rapidjson::Value ps(rapidjson::kObjectType);
  for (const auto& p : providers) {
    rapidjson::Value models(rapidjson::kObjectType);
    for (const auto& m : p.second) {
      rapidjson::Value entry(rapidjson::kObjectType);
      entry.AddMember("context", makeInt64(m.second), alloc);
      models.AddMember(makeString(m.first, alloc), entry, alloc);
    }
    rapidjson::Value pv(rapidjson::kObjectType);
    pv.AddMember("models", models, alloc);
    ps.AddMember(makeString(p.first, alloc), pv, alloc);
  }
  root.AddMember("providers", ps, alloc);
  // ATOMIC WRITE (2026-12-11): the cache is written from a BACKGROUND thread
  // now (the startup refresh left the boot path), and a process killed
  // mid-write must not leave a truncated cache behind — a truncated file
  // parses as "no catalog" and every lookup misses until the next refresh.
  // Write to a sibling temp file, then rename() over the target (rename is
  // atomic within a filesystem).
  const std::string tmp = path + ".tmp";
  {
    std::ofstream f(tmp, std::ios::trunc);
    if (!f) return;
    f << serializeJson(root);
    f.flush();
    if (!f) {
      f.close();
      std::remove(tmp.c_str());
      return;
    }
  }
  if (std::rename(tmp.c_str(), path.c_str()) != 0) std::remove(tmp.c_str());
}

size_t curlWrite(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* buf = static_cast<std::string*>(userdata);
  buf->append(ptr, size * nmemb);
  return size * nmemb;
}

/// Collect the RESPONSE headers (curl has no CURLINFO_ETAG — the ETag is a
/// header, so it is read from the header block).
size_t curlHeader(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* buf = static_cast<std::string*>(userdata);
  buf->append(ptr, size * nmemb);
  return size * nmemb;
}

/// The value of `name` in an HTTP header block (case-insensitive), or "".
/// The LAST occurrence wins: with redirects the block holds one header set
/// per hop, and the final response's ETag is the current one.
///
/// The VALUE is taken from the ORIGINAL block — only the NAME is matched
/// case-insensitively. An ETag is an opaque tag: lower-casing its hex would
/// change the tag and the next conditional request would never match.
std::string headerValue(const std::string& headers, const std::string& name) {
  std::string lowerHeaders = headers;
  std::string lowerName = name;
  for (auto& c : lowerHeaders) c = (char)std::tolower((unsigned char)c);
  for (auto& c : lowerName) c = (char)std::tolower((unsigned char)c);
  const std::string want = lowerName + ":";
  size_t pos = 0;
  std::string found;
  while ((pos = lowerHeaders.find(want, pos)) != std::string::npos) {
    if (pos == 0 || lowerHeaders[pos - 1] == '\n') {
      size_t v = pos + want.size();
      while (v < headers.size() && (headers[v] == ' ' || headers[v] == '\t'))
        ++v;
      size_t e = headers.find("\r\n", v);
      if (e == std::string::npos) e = headers.size();
      found = headers.substr(v, e - v);
    }
    pos += want.size();
  }
  return found;
}

/// Best sparse-key tail match inside ONE provider bucket: longest tail wins.
/// Equal-length tails from distinct prefixes break on the smallest model key,
/// so the result never depends on hash iteration order.
long long tailMatch(const ModelWindows& bucket, const std::string& wantTail) {
  long long best = 0;
  size_t bestLen = 0;
  std::string bestKey;
  for (const auto& kv : bucket) {
    const std::string tail = tailOf(kv.first);
    if (wantTail.rfind(tail, 0) != 0 && tail.rfind(wantTail, 0) != 0) continue;
    if (tail.size() > bestLen ||
        (tail.size() == bestLen && kv.first < bestKey)) {
      bestLen = tail.size();
      best = kv.second;
      bestKey = kv.first;
    }
  }
  return best;
}

}  // namespace

void catalogLoad(const std::string& cachePath) {
  std::lock_guard<std::mutex> lk(gMu);
  gCachePath = cachePath;
  std::ifstream f(cachePath);
  if (!f.is_open()) return;
  const std::string text((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
  rapidjson::Document root;
  std::string errs;
  if (!parseJson(text, root, &errs)) {
    Logger::log("model catalog cache unparseable: " + errs, Logger::WARN,
                "catalog");
    return;
  }
  ProviderWindows loaded;
  int n = 0;
  bool legacy = false;
  const int version = getInt(root, "version");
  const bool v2 = version >= kCacheVersion && root.IsObject() &&
                  root.HasMember("providers") && root["providers"].IsObject();
  if (v2) {
    const rapidjson::Value& providers = root["providers"];
    for (auto pit = providers.MemberBegin(); pit != providers.MemberEnd();
         ++pit) {
      const std::string pid(pit->name.GetString(), pit->name.GetStringLength());
      const rapidjson::Value& provider = pit->value;
      if (!provider.IsObject() || !provider.HasMember("models") ||
          !provider["models"].IsObject())
        continue;
      auto& bucket = loaded[downcase(pid)];
      const rapidjson::Value& models = provider["models"];
      for (auto mit = models.MemberBegin(); mit != models.MemberEnd(); ++mit) {
        const std::string id(mit->name.GetString(),
                             mit->name.GetStringLength());
        const rapidjson::Value& m = mit->value;
        const long long ctx = m.IsObject() ? getInt64(m, "context") : 0;
        if (ctx > 0) {
          bucket[downcase(id)] = ctx;
          ++n;
        }
      }
    }
  } else if (root.IsObject() && root.HasMember("models") &&
             root["models"].IsObject()) {
    // v1 cache: a flat model → context map with no provider identity. Keep
    // it usable globally, but mark it stale BY FORMAT so the next resolution
    // refreshes it into the provider-aware v2 shape — until then a provider's
    // window cannot be trusted over another provider's same-named model.
    legacy = true;
    auto& legacyBucket = loaded[""];
    const rapidjson::Value& models = root["models"];
    for (auto mit = models.MemberBegin(); mit != models.MemberEnd(); ++mit) {
      const std::string id(mit->name.GetString(),
                           mit->name.GetStringLength());
      const long long ctx = mit->value.IsInt64() ? mit->value.GetInt64() : 0;
      if (ctx > 0) {
        legacyBucket[downcase(id)] = ctx;
        ++n;
      }
    }
  }
  gProviders = std::move(loaded);
  gFetchedAt = legacy ? 0 : getInt64(root, "fetched_at");
  // The etag rides in the cache file: the next refresh sends it back as
  // If-None-Match, so an unchanged catalog costs a 304 instead of the whole
  // ~700 KB payload.
  gEtag = legacy ? std::string() : getString(root, "etag");
  Logger::log("model catalog cache loaded: " + std::to_string(n) +
                  " entries across " +
                  std::to_string(gProviders.size()) + " provider(s) (fetched " +
                  std::to_string(gFetchedAt) + ")",
              Logger::INFO, "catalog");
}

namespace {

/// The fetch itself: download, decode, parse, write. No single-flight
/// logic — catalogRefresh() owns that (it wraps this function).
bool refreshIntoCatalog(const std::string& cachePath, std::string* errOut,
                        const std::string& urlOverride) {
  const std::string url = urlOverride.empty() ? kModelsDevUrl : urlOverride;
  std::string body;
  CURL* curl = curl_easy_init();
  if (!curl) {
    if (errOut) *errOut = "curl init failed";
    return false;
  }
  // THE WIRE CONTRACT (2026-12-11): the models.dev payload grew to ~6.9 MB.
  // Uncompressed it cannot cross a slow link inside the timeout, so the
  // refresh failed EVERY time (and burned the whole timeout on every boot).
  // Two headers fix that:
  //   Accept-Encoding: gzip — ~700 KB on the wire (curl decodes it).
  //   If-None-Match: <etag> — an unchanged catalog answers 304 and costs a
  //   few hundred bytes. opencode's catalog service does exactly this
  //   (packages/core/src/models-dev.ts: fetchPath sets the ETag and treats
  //   304 as "no change").
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "gzip");
  std::string etag;
  {
    std::lock_guard<std::mutex> lk(gMu);
    etag = gEtag;
  }
  curl_slist* reqHeaders = nullptr;
  if (!etag.empty()) {
    reqHeaders = curl_slist_append(
        reqHeaders, ("If-None-Match: " + etag).c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, reqHeaders);
  }
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWrite);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
  std::string responseHeaders;
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curlHeader);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &responseHeaders);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "nexus-agent model-catalog");
  // Keep TLS verification ON for the network; file:// fixtures in tests
  // don't need it but enabling is harmless.
  CURLcode rc = curl_easy_perform(curl);
  long code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  const std::string newEtag = headerValue(responseHeaders, "ETag");
  if (reqHeaders) curl_slist_free_all(reqHeaders);
  curl_easy_cleanup(curl);
  if (rc != CURLE_OK) {
    if (errOut) *errOut = std::string("fetch failed: ") + curl_easy_strerror(rc);
    return false;
  }
  // 304: the catalog is UNCHANGED — keep what we have, bump the age, and
  // rewrite the cache (new fetched_at + the etag) so the weekly refresh
  // does not fire again immediately. This is a SUCCESS, not a parse error.
  if (code == 304) {
    const long long now =
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    ProviderWindows keep;
    {
      std::lock_guard<std::mutex> lk(gMu);
      keep = gProviders;
      if (!newEtag.empty()) gEtag = newEtag;
    }
    writeCache(cachePath, keep, now, gEtag);
    {
      std::lock_guard<std::mutex> lk(gMu);
      gFetchedAt = now;
    }
    Logger::log("model catalog unchanged (HTTP 304) → " + cachePath,
                Logger::INFO, "catalog");
    return true;
  }
  // A file:// fixture (the test seam) answers with code 0; every HTTP
  // status other than 200 is an honest failure.
  const bool fileFixture = !urlOverride.empty() && code == 0;
  if (code != 200 && !fileFixture) {
    if (errOut) *errOut = "models.dev HTTP " + std::to_string(code);
    return false;
  }
  rapidjson::Document root;
  {
    std::string errs;
    if (!parseJson(body, root, &errs)) {
      if (errOut) *errOut = "models.dev JSON parse failed: " + errs;
      return false;
    }
  }
  ProviderWindows fresh;
  int n = 0;
  // models.dev layout: provider root objects, each with a "models" object of
  // {id: {"limit": {"context": N, ...}, ...}}.
  for (auto pit = root.MemberBegin(); pit != root.MemberEnd(); ++pit) {
    const std::string providerKey(pit->name.GetString(),
                                  pit->name.GetStringLength());
    const rapidjson::Value& provider = pit->value;
    if (!provider.IsObject() || !provider.HasMember("models")) continue;
    const rapidjson::Value& models = provider["models"];
    if (!models.IsObject()) continue;
    auto& bucket = fresh[downcase(providerKey)];
    for (auto mit = models.MemberBegin(); mit != models.MemberEnd(); ++mit) {
      const std::string id(mit->name.GetString(),
                           mit->name.GetStringLength());
      const rapidjson::Value& m = mit->value;
      if (!m.IsObject()) continue;
      long long ctx = 0;
      if (m.HasMember("limit") && m["limit"].IsObject())
        ctx = getInt64(m["limit"], "context");
      if (ctx > 0) {
        bucket[downcase(id)] = ctx;
        ++n;
      }
    }
  }
  if (n == 0) {
    if (errOut) *errOut = "no usable entries parsed from catalog payload";
    return false;
  }
  const long long now =
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  writeCache(cachePath, fresh, now, newEtag);
  const size_t providerCount = fresh.size();
  {
    std::lock_guard<std::mutex> lk(gMu);
    gProviders = std::move(fresh);
    gFetchedAt = now;
    gEtag = newEtag;
  }
  Logger::log("model catalog refreshed: " + std::to_string(n) +
                  " entries across " + std::to_string((long long)providerCount) +
                  " provider(s) → " + cachePath,
              Logger::INFO, "catalog");
  return true;
}

}  // namespace

bool catalogRefresh(const std::string& cachePathIn, std::string* errOut,
                    const std::string& urlOverride) {
  std::string cachePath = cachePathIn;
  {
    std::lock_guard<std::mutex> lk(gMu);
    if (cachePath.empty()) cachePath = gCachePath;
  }
  if (cachePath.empty()) {
    if (errOut) *errOut = "catalogRefresh before catalogLoad (no cache path)";
    return false;
  }
  // SINGLE-FLIGHT: one fetch at a time. A caller that arrives while a
  // refresh is running WAITS for it (bounded by the fetch timeout) rather
  // than starting a second ~700 KB download; the waiter then reads the
  // catalog the running refresh wrote.
  {
    std::unique_lock<std::mutex> lk(gRefreshMu);
    if (gRefreshRunning) {
      gRefreshCv.wait_for(lk, std::chrono::seconds(25),
                          [] { return !gRefreshRunning; });
      return gRefreshLastOk;
    }
    gRefreshRunning = true;
  }
  bool ok = false;
  {
    // The guard clears the flag and wakes the waiters on EVERY exit path.
    struct RefreshGuard {
      bool* ok;
      ~RefreshGuard() {
        {
          std::lock_guard<std::mutex> lk(gRefreshMu);
          gRefreshLastOk = *ok;
          gRefreshRunning = false;
        }
        gRefreshCv.notify_all();
      }
    } guard{&ok};
    ok = refreshIntoCatalog(cachePath, errOut, urlOverride);
  }
  return ok;
}

void catalogRefreshAsync(const std::string& cachePath,
                         const std::string& urlOverride) {
  // THREAD CONTRACT: detached; the lambda owns everything it touches (the
  // cache path and the URL are copied by value). The thread writes only the
  // cache file (atomically, via a temp file + rename) and the mutex-guarded
  // catalog state. It never touches the actor mailbox, the UI, or the agent
  // — a process that exits mid-fetch leaves the previous cache file intact.
  std::thread([cachePath, urlOverride]() {
    std::string err;
    if (!catalogRefresh(cachePath, &err, urlOverride))
      Logger::log("[catalog] background refresh failed: " + err, Logger::WARN,
                  "catalog");
  }).detach();
}

long long catalogContextLength(const std::string& modelId,
                               const std::string& catalogProvider) {
  if (modelId.empty()) return 0;
  const std::string want = downcase(modelId);
  const std::string provider = downcase(catalogProvider);
  const std::string wantTail = tailOf(want);
  std::lock_guard<std::mutex> lk(gMu);

  // 1+2: the configured provider's entry wins — exact id, then the
  // sparse-key tail match (providers systematize versions as suffixes).
  if (!provider.empty()) {
    auto pit = gProviders.find(provider);
    if (pit != gProviders.end()) {
      auto it = pit->second.find(want);
      if (it != pit->second.end()) return it->second;
      const long long hit = tailMatch(pit->second, wantTail);
      if (hit > 0) return hit;
    }
  }

  // 3: global exact id — only when every provider that defines it agrees.
  // Conflicting windows are ambiguous: never pick an arbitrary provider.
  long long exact = 0;
  bool exactSeen = false;
  bool exactConflict = false;
  std::string detail;
  for (const auto& p : gProviders) {
    auto it = p.second.find(want);
    if (it == p.second.end()) continue;
    if (!exactSeen) {
      exact = it->second;
      exactSeen = true;
    } else if (it->second != exact) {
      exactConflict = true;
    }
    detail += " " + providerLabel(p.first) + "=" + std::to_string(it->second);
  }
  if (exactSeen && !exactConflict) return exact;

  // 4: global longest-tail match, same agreement rule.
  size_t bestLen = 0;
  std::vector<std::pair<std::string, long long>> hits;
  for (const auto& p : gProviders) {
    for (const auto& kv : p.second) {
      const std::string tail = tailOf(kv.first);
      if (wantTail.rfind(tail, 0) != 0 && tail.rfind(wantTail, 0) != 0)
        continue;
      if (tail.size() > bestLen) {
        bestLen = tail.size();
        hits.clear();
        detail.clear();
      }
      if (tail.size() == bestLen) {
        hits.emplace_back(providerLabel(p.first), kv.second);
        detail += " " + hits.back().first + "=" + std::to_string(kv.second);
      }
    }
  }
  if (!hits.empty()) {
    const long long value = hits.front().second;
    bool agree = true;
    for (const auto& h : hits) {
      if (h.second != value) {
        agree = false;
        break;
      }
    }
    if (agree) return value;
  }

  if (exactSeen || !hits.empty()) {
    Logger::log("model catalog: ambiguous context for '" + want +
                    "' across providers" + (detail.empty() ? "" : " (" + detail + ")") +
                    " — set catalog_provider or max_context_tokens",
                Logger::WARN, "catalog");
  }
  return 0;
}

long long catalogResolve(const std::string& modelId,
                         const std::string& catalogProvider,
                         const std::function<bool()>& refreshFn) {
  const long long hit = catalogContextLength(modelId, catalogProvider);
  if (hit > 0) return hit;
  bool expected = false;
  if (!gMissRefreshDone.compare_exchange_strong(expected, true)) return 0;
  if (!refreshFn || !refreshFn()) return 0;
  return catalogContextLength(modelId, catalogProvider);
}

bool catalogIsStale() {
  std::lock_guard<std::mutex> lk(gMu);
  if (gFetchedAt == 0) return true;
  const long long now =
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  return now - gFetchedAt > kStaleAfterSec;
}

}  // namespace nexus
