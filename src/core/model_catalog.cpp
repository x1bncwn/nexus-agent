// Catalog resolution + a small, cached https://models.dev fetch. See the
// header for the policy; this file is the mechanism.

#include "model_catalog.h"

#include <atomic>
#include <chrono>
#include <cctype>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

#include <json/json.h>
#include <curl/curl.h>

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
std::atomic<bool> gMissRefreshDone{false};  // one on-miss fetch per process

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
                long long fetchedAt) {
  Json::Value root;
  root["version"] = kCacheVersion;
  root["fetched_at"] = (Json::Int64)fetchedAt;
  Json::Value ps(Json::objectValue);
  for (const auto& p : providers) {
    Json::Value models(Json::objectValue);
    for (const auto& m : p.second) {
      Json::Value entry;
      entry["context"] = (Json::Int64)m.second;
      models[m.first] = std::move(entry);
    }
    Json::Value pv;
    pv["models"] = std::move(models);
    ps[p.first] = std::move(pv);
  }
  root["providers"] = std::move(ps);
  Json::StreamWriterBuilder wb;
  std::ofstream f(path, std::ios::trunc);
  if (f) f << Json::writeString(wb, root);
}

size_t curlWrite(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* buf = static_cast<std::string*>(userdata);
  buf->append(ptr, size * nmemb);
  return size * nmemb;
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
  Json::Value root;
  std::string errs;
  Json::CharReaderBuilder rb;
  if (!Json::parseFromStream(rb, f, &root, &errs)) {
    Logger::log("model catalog cache unparseable: " + errs, Logger::WARN,
                "catalog");
    return;
  }
  ProviderWindows loaded;
  int n = 0;
  bool legacy = false;
  const int version = root.get("version", 0).asInt();
  const bool v2 = version >= kCacheVersion && root.isMember("providers") &&
                  root["providers"].isObject();
  if (v2) {
    for (const auto& pid : root["providers"].getMemberNames()) {
      const Json::Value& provider = root["providers"][pid];
      if (!provider.isObject() || !provider.isMember("models") ||
          !provider["models"].isObject())
        continue;
      auto& bucket = loaded[downcase(pid)];
      const Json::Value& models = provider["models"];
      for (const auto& id : models.getMemberNames()) {
        const Json::Value& m = models[id];
        const long long ctx =
            m.isObject() ? m.get("context", (Json::Int64)0).asInt64() : 0;
        if (ctx > 0) {
          bucket[downcase(id)] = ctx;
          ++n;
        }
      }
    }
  } else if (root.isMember("models") && root["models"].isObject()) {
    // v1 cache: a flat model → context map with no provider identity. Keep
    // it usable globally, but mark it stale BY FORMAT so the next resolution
    // refreshes it into the provider-aware v2 shape — until then a provider's
    // window cannot be trusted over another provider's same-named model.
    legacy = true;
    auto& legacyBucket = loaded[""];
    const Json::Value& models = root["models"];
    for (const auto& id : models.getMemberNames()) {
      const long long ctx = models[id].asInt64();
      if (ctx > 0) {
        legacyBucket[downcase(id)] = ctx;
        ++n;
      }
    }
  }
  gProviders = std::move(loaded);
  gFetchedAt = legacy ? 0 : root.get("fetched_at", (Json::Int64)0).asInt64();
  Logger::log("model catalog cache loaded: " + std::to_string(n) +
                  " entries across " +
                  std::to_string(gProviders.size()) + " provider(s) (fetched " +
                  std::to_string(gFetchedAt) + ")",
              Logger::INFO, "catalog");
}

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
  const std::string url = urlOverride.empty() ? kModelsDevUrl : urlOverride;
  std::string body;
  CURL* curl = curl_easy_init();
  if (!curl) {
    if (errOut) *errOut = "curl init failed";
    return false;
  }
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWrite);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "nexus-agent model-catalog");
  // Keep TLS verification ON for the network; file:// fixtures in tests
  // don't need it but enabling is harmless.
  CURLcode rc = curl_easy_perform(curl);
  long code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  curl_easy_cleanup(curl);
  if (rc != CURLE_OK) {
    if (errOut) *errOut = std::string("fetch failed: ") + curl_easy_strerror(rc);
    return false;
  }
  if (!urlOverride.empty() || code == 200) { /* ok */ }
  Json::Value root;
  {
    Json::CharReaderBuilder rb;
    std::string errs;
    std::istringstream is(body);
    if (!Json::parseFromStream(rb, is, &root, &errs)) {
      if (errOut) *errOut = "models.dev JSON parse failed: " + errs;
      return false;
    }
  }
  ProviderWindows fresh;
  int n = 0;
  // models.dev layout: provider root objects, each with a "models" object of
  // {id: {"limit": {"context": N, ...}, ...}}.
  for (const auto& providerKey : root.getMemberNames()) {
    const Json::Value& provider = root[providerKey];
    if (!provider.isObject() || !provider.isMember("models")) continue;
    const Json::Value& models = provider["models"];
    if (!models.isObject()) continue;
    auto& bucket = fresh[downcase(providerKey)];
    for (const auto& id : models.getMemberNames()) {
      const Json::Value& m = models[id];
      if (!m.isObject()) continue;
      const Json::Value& limit = m["limit"];
      long long ctx = 0;
      if (limit.isObject() && limit.isMember("context"))
        ctx = limit["context"].asInt64();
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
  writeCache(cachePath, fresh, now);
  const size_t providerCount = fresh.size();
  {
    std::lock_guard<std::mutex> lk(gMu);
    gProviders = std::move(fresh);
    gFetchedAt = now;
  }
  Logger::log("model catalog refreshed: " + std::to_string(n) +
                  " entries across " + std::to_string((long long)providerCount) +
                  " provider(s) → " + cachePath,
              Logger::INFO, "catalog");
  return true;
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
