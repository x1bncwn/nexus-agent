// web_search tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "web_policy.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <filesystem>
#include <functional>
#include <optional>

#include <curl/curl.h>

#include "core/json_util.h"
#include "core/logger.hpp"

namespace fs = std::filesystem;

// POSIX process environment (child-spawn scrub target; global scope so the
// extern binds to libc's symbol, not an anonymous-namespace one).
extern char** environ;

namespace {

using namespace nexus;  // schema helpers + policy types
size_t serperWriteCb(void* contents, size_t sz, size_t nm, void* up) {
  static_cast<std::string*>(up)->append(static_cast<char*>(contents), sz * nm);
  return sz * nm;
}

namespace {

// The injected web-search API key — config-first, env fallback (the
// plugin-global race; tool_abi.h). PluginOwner has NO operator->.
nexus::PluginOwner<std::string> g_searchKey;

// One Serper query -> sources (url/title/snippet/date). Empty on failure.
bool serperOneQuery(CURL* curl, const std::string& apiKey,
                    const std::string& query,
                    std::vector<nexus::WebSource>& sources,
                    std::string& answer) {
  char* encoded = curl_easy_escape(curl, query.c_str(), -1);
  if (!encoded) return false;
  std::string url = "https://google.serper.dev/search?q=" + std::string(encoded);
  curl_free(encoded);

  std::string response;
  struct curl_slist* headers = nullptr;
  std::string auth = "X-API-KEY: " + apiKey;
  headers = curl_slist_append(headers, auth.c_str());
  headers = curl_slist_append(headers, "Content-Type: application/json");
  curl_easy_reset(curl);
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, serperWriteCb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  CURLcode res = curl_easy_perform(curl);
  curl_slist_free_all(headers);
  if (res != CURLE_OK) return false;

  rapidjson::Document data;
  if (!nexus::parseJson(response, data) || !data.IsObject()) return false;
  if (data.HasMember("answerBox") && data["answerBox"].IsObject() &&
      data["answerBox"].HasMember("answer") &&
      data["answerBox"]["answer"].IsString() && answer.empty()) {
    answer = getString(data["answerBox"], "answer");
  }
  if (data.HasMember("organic") && data["organic"].IsArray()) {
    for (const auto& item : data["organic"].GetArray()) {
      if (!item.IsObject()) continue;
      nexus::WebSource src;
      src.url = getString(item, "link");
      if (src.url.empty()) continue;
      src.title = getString(item, "title");
      src.snippet = getString(item, "snippet");
      src.publishedAt = getString(item, "date");
      sources.push_back(std::move(src));
    }
  }
  return true;
}

}  // namespace

class WebSearchTool {
 public:
  std::string execute(const rapidjson::Value& args) {
    if (!args.IsObject() || !args.HasMember("queries") ||
        !args["queries"].IsArray() || args["queries"].Empty())
      return "Error: queries must be a non-empty array of strings";
    std::vector<std::string> queries;
    for (const auto& q : args["queries"].GetArray()) {
      if (!q.IsString() || q.GetStringLength() == 0)
        return "Error: each query must be a non-empty string";
      queries.push_back(std::string(q.GetString(), q.GetStringLength()));
    }
    if ((int)queries.size() > nexus::kWebSearchMaxQueries)
      return "Error: queries must contain at most " +
             std::to_string(nexus::kWebSearchMaxQueries) + " queries";
    // Collapse exact duplicates, preserving first-occurrence order.
    std::set<std::string> uniq;
    queries.erase(std::remove_if(queries.begin(), queries.end(),
                                 [&](const std::string& q) {
                                   return !uniq.insert(q).second;
                                 }),
                  queries.end());

    // Config-first, env fallback (the operator's ruling): the key rides the
    // config overlay (config.local.json, gitignored); SERPER_API_KEY is the
    // documented fallback. Empty = honest "no key configured" error.
    const auto keyCopy = g_searchKey.acquire();
    const std::string configuredKey = keyCopy ? *keyCopy : std::string();
    const char* envKey = std::getenv("SERPER_API_KEY");
    const std::string apiKey =
        !configuredKey.empty() ? configuredKey
                               : (envKey && *envKey ? envKey : std::string());
    if (apiKey.empty())
      return "Error: no web_search API key configured (set "
             "inference.web_search_api_key in config, or SERPER_API_KEY)";

    CURL* curl = curl_easy_init();
    if (!curl) return "Error: Failed to initialize curl";
    std::vector<std::vector<nexus::WebSource>> perQuery;
    std::string answer;
    bool anyOk = false;
    for (const auto& q : queries) {
      std::vector<nexus::WebSource> sources;
      if (serperOneQuery(curl, apiKey, q, sources, answer)) {
        anyOk = true;
        perQuery.push_back(std::move(sources));
      } else {
        perQuery.push_back({});
      }
    }
    curl_easy_cleanup(curl);
    if (!anyOk) return "Error: search request(s) failed";

    bool truncated = false;
    std::vector<nexus::WebSource> merged = nexus::mergeSearchSources(
        perQuery, nexus::kWebSearchMaxResults, truncated);

    // Presentation (formatSearchOutput contract): notice, optional answer,
    // source list, truncation note, cite trailer. sourceLabel falls back to
    // hostname when the provider returns a URL-only citation.
    auto hostnameOf = [](const std::string& url) {
      std::string err;
      auto u = nexus::validateFetchUrl(url, err);
      return u ? u->host : url;  // malformed URL: fall back to the raw string
    };
    std::ostringstream out;
    out << nexus::kExternalWebContentNotice << "\n";
    if (!answer.empty()) out << "\n" << answer << "\n";
    if (!merged.empty()) {
      out << "\n";
      for (size_t i = 0; i < merged.size(); ++i) {
        const auto& src = merged[i];
        std::string label = !src.title.empty() ? src.title : hostnameOf(src.url);
        out << (i + 1) << ". [" << label << "](" << src.url << ")";
        if (!src.snippet.empty()) out << " \u2014 " << src.snippet;
        if (!src.publishedAt.empty()) out << " (" << src.publishedAt << ")";
        out << "\n";
      }
    } else {
      out << "\nNo results found.\n";
    }
    if (truncated)
      out << "\nSource list truncated to "
          << nexus::kWebSearchMaxResults
          << " entries; refine the query to narrow your search.\n";
    out << "\n" << nexus::kCiteSourcesNote;
    return out.str();
  }
};

}  // namespace

extern "C" void tool_set_web_search_api_key(const char* key) {
  g_searchKey.publish(key ? std::make_shared<std::string>(key)
                          : std::make_shared<std::string>());
}

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return WebSearchTool().execute(args);
}
