// Catalog resolution + a small, cached https://models.dev fetch. See the
// header for the policy; this file is the mechanism.

#include "model_catalog.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <json/json.h>
#include <curl/curl.h>

#include "logger.hpp"

namespace nexus {
namespace {
std::mutex gMu;
std::unordered_map<std::string, long long> gCatalog;  // model id → ctx
long long gFetchedAt = 0;  // epoch seconds; 0 when nothing loaded
std::string gCachePath;    // last catalogLoad() path (refresh's default)

constexpr long long kStaleAfterSec = 7 * 24 * 3600;  // weekly
constexpr const char* kModelsDevUrl = "https://models.dev/api.json";

std::string downcase(std::string s) {
  for (auto& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

void writeCache(const std::string& path,
                const std::unordered_map<std::string, long long>& models,
                long long fetchedAt) {
  Json::Value root;
  root["fetched_at"] = (Json::Int64)fetchedAt;
  Json::Value ms(Json::objectValue);
  for (const auto& kv : models)
    ms[kv.first] = (Json::Int64)kv.second;
  root["models"] = std::move(ms);
  Json::StreamWriterBuilder wb;
  std::ofstream f(path, std::ios::trunc);
  if (f) f << Json::writeString(wb, root);
}

size_t curlWrite(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* buf = static_cast<std::string*>(userdata);
  buf->append(ptr, size * nmemb);
  return size * nmemb;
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
  gCatalog.clear();
  long long fa = root.get("fetched_at", (Json::Int64)0).asInt64();
  int n = 0;
  if (root.isMember("models") && root["models"].isObject()) {
    for (const auto& id : root["models"].getMemberNames()) {
      long long v = root["models"][id].asInt64();
      if (v > 0) {
        gCatalog[downcase(id)] = v;
        ++n;
      }
    }
  }
  gFetchedAt = fa;
  Logger::log("model catalog cache loaded: " + std::to_string(n) +
                  " entries (fetched " + std::to_string(fa) + ")",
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
  std::unordered_map<std::string, long long> fresh;
  // models.dev layout: provider root objects, each with a "models" object of
  // {id: {"limit": {"context": N, ...}, ...}}.
  for (const auto& providerKey : root.getMemberNames()) {
    const Json::Value& provider = root[providerKey];
    if (!provider.isObject() || !provider.isMember("models")) continue;
    const Json::Value& models = provider["models"];
    for (const auto& id : models.getMemberNames()) {
      const Json::Value& m = models[id];
      if (!m.isObject()) continue;
      const Json::Value& limit = m["limit"];
      long long ctx = 0;
      if (limit.isObject() && limit.isMember("context"))
        ctx = limit["context"].asInt64();
      if (ctx > 0) fresh[downcase(id)] = ctx;
    }
  }
  if (fresh.empty()) {
    if (errOut) *errOut = "no usable entries parsed from catalog payload";
    return false;
  }
  const long long now =
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  writeCache(cachePath, fresh, now);
  {
    std::lock_guard<std::mutex> lk(gMu);
    gCatalog = std::move(fresh);
    gFetchedAt = now;
  }
  Logger::log("model catalog refreshed: " + std::to_string((long long)fresh.size()) +
                  " entries → " + cachePath,
              Logger::INFO, "catalog");
  return true;
}

long long catalogContextLength(const std::string& modelId) {
  if (modelId.empty()) return 0;
  const std::string want = downcase(modelId);
  // Compare the model NAME TAILS (the part after "provider/"): providers
  // systematize versions as suffixes ("deepseek-ai/deepseek-v4-pro-0813"
  // vs "deepseek-ai/deepseek-v4-pro"), so a tail-prefix match — either
  // direction — is the right sparse-key semantic. Longest tail wins.
  auto tailOf = [](const std::string& id) {
    auto pos = id.rfind('/');
    return pos == std::string::npos ? id : id.substr(pos + 1);
  };
  const std::string wantTail = tailOf(want);
  std::lock_guard<std::mutex> lk(gMu);
  auto it = gCatalog.find(want);
  if (it != gCatalog.end()) return it->second;
  long long best = 0;
  size_t bestLen = 0;
  for (const auto& kv : gCatalog) {
    const std::string tail = tailOf(kv.first);
    bool hit = wantTail.rfind(tail, 0) == 0 || tail.rfind(wantTail, 0) == 0;
    if (hit && tail.size() > bestLen) {
      bestLen = tail.size();
      best = kv.second;
    }
  }
  return best;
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
