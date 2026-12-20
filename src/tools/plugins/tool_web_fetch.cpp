// web_fetch tool plugin — the ONLY tool path is dynamic (tool_abi.h +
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
namespace {

struct FetchTransfer {
  std::string body;     // raw bytes as they arrive
  std::string headers;  // raw header block (for Location/Content-Type)
  bool tooLarge = false;
  std::size_t cap = nexus::kWebFetchMaxResponseBytes;
};

size_t fetchBodyCb(char* in, size_t sz, size_t nm, FetchTransfer* t) {
  size_t bytes = sz * nm;
  if (t->body.size() + bytes > t->cap) {
    t->tooLarge = true;
    size_t keep = t->cap > t->body.size() ? t->cap - t->body.size() : 0;
    t->body.append(in, keep);
    return 0;  // abort the transfer
  }
  t->body.append(in, bytes);
  return bytes;
}

size_t fetchHeaderCb(const char* in, size_t sz, size_t nm, FetchTransfer* t) {
  t->headers.append(in, sz * nm);
  return sz * nm;
}

// Case-insensitive header lookup from the raw accumulated header block.
std::string headerValue(const std::string& raw, const std::string& name) {
  std::string found;
  std::string lowerRaw;
  lowerRaw.reserve(raw.size());
  for (char c : raw) lowerRaw.push_back((char)std::tolower((unsigned char)c));
  std::string lowerName;
  for (char c : name) lowerName.push_back((char)std::tolower((unsigned char)c));
  std::string colonNeedle = lowerName + ":";
  size_t start = 0;
  while (true) {
    size_t hit = lowerRaw.find(colonNeedle, start);
    if (hit == std::string::npos) return found;
    // Must start a line.
    if (hit != 0 && lowerRaw[hit - 1] != '\n' && lowerRaw[hit - 1] != '\r') {
      start = hit + 1;
      continue;
    }
    size_t v = hit + colonNeedle.size();
    while (v < raw.size() && (raw[v] == ' ' || raw[v] == '\t')) ++v;
    size_t e = v;
    while (e < raw.size() && raw[e] != '\r' && raw[e] != '\n') ++e;
    found = raw.substr(v, e - v);
    return found;
  }
}

// Pin the validated addresses at the curl level: "host:port:addr,addr,...".
struct curl_slist* pinnedResolveList(const nexus::ParsedUrl& u,
                                     const std::vector<nexus::ResolvedAddress>& addrs) {
  std::string host = u.host.find(':') != std::string::npos
                         ? "[" + u.host + "]" : u.host;
  std::string port = u.port.empty()
                         ? (u.scheme == "https" ? "443" : "80") : u.port;
  std::string entry = host + ":" + port + ":";
  bool first = true;
  for (const auto& a : addrs) {
    if (!first) entry += ",";
    entry += a.address;
    first = false;
  }
  return curl_slist_append(nullptr, entry.c_str());
}

bool proxyEnvActive() {
  const char* vars[] = {"http_proxy", "https_proxy",
                        "HTTP_PROXY", "HTTPS_PROXY", "all_proxy", "ALL_PROXY"};
  for (const char* v : vars) {
    const char* val = std::getenv(v);
    if (val && *val) return true;
  }
  return false;
}

}  // namespace

class WebFetchTool {
 public:
  std::string execute(const rapidjson::Value& args) {
    if (!args.IsObject() || !args.HasMember("url") ||
        !args["url"].IsString())
      return "Error: url parameter required";
    std::string urlStr = getString(args, "url");
    if (urlStr.empty()) return "Error: url must be a non-empty string";

    const bool proxied = proxyEnvActive();

    nexus::ParsedUrl current;
    {
      std::string err;
      auto parsed = nexus::validateFetchUrl(urlStr, err);
      if (!parsed) return "Error: " + err;
      current = *parsed;
    }
    // A non-public IP literal is refused on EVERY path (proxied included).
    if (nexus::isNonPublicIpLiteral(current.host))
      return "Error: WEB_BLOCKED_URL: URL points at a non-public IP address";

    long redirectsFollowed = 0;
    std::string finalBody;
    std::string finalHeaders;
    long finalStatus = 0;
    std::string lastError;

    for (int hop = 0; hop < nexus::kWebFetchMaxRedirects + 1; ++hop) {
      // Resolve + validate + pin (skipped under a proxy: the proxy does
      // origin resolution; pinning would bypass it — provider.ts parity).
      struct curl_slist* resolveList = nullptr;
      if (!proxied) {
        std::string err;
        std::vector<nexus::ResolvedAddress> addrs;
        if (!nexus::resolvePublicAddresses(
                current.host, nexus::systemResolver, err, addrs)) {
          return "Error: " + err;
        }
        resolveList = pinnedResolveList(current, addrs);
      }

      FetchTransfer transfer;
      CURL* curl = curl_easy_init();
      if (!curl) {
        if (resolveList) curl_slist_free_all(resolveList);
        return "Error: WEB_PROVIDER_ERROR: failed to initialize curl";
      }
      struct curl_slist* reqHeaders = nullptr;
      reqHeaders = curl_slist_append(
          reqHeaders, "User-Agent: nexus-agent/0.1 (+coding agent web_fetch)");
      reqHeaders = curl_slist_append(
          reqHeaders,
          "Accept: text/html,application/xhtml+xml,text/*;q=0.9,"
          "application/json;q=0.8");
      curl_easy_setopt(curl, CURLOPT_URL, current.effective.c_str());
      if (resolveList)
        curl_easy_setopt(curl, CURLOPT_RESOLVE, resolveList);
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, reqHeaders);
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, fetchBodyCb);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &transfer);
      curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, fetchHeaderCb);
      curl_easy_setopt(curl, CURLOPT_HEADERDATA, &transfer);
      curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);  // manual discipline
      curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 30000L);
      curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L);
      curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);

      CURLcode rc = curl_easy_perform(curl);
      long status = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
      // Effective URL may differ (curl normalizes); we manage redirects
      // ourselves so effective == current.effective.
      curl_easy_cleanup(curl);
      if (reqHeaders) curl_slist_free_all(reqHeaders);
      if (resolveList) curl_slist_free_all(resolveList);

      if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && transfer.tooLarge)) {
        lastError = std::string("WEB_PROVIDER_ERROR: web fetch failed: ") +
                    curl_easy_strerror(rc);
        return "Error: " + lastError;
      }

      bool isRedirect =
          status == 301 || status == 302 || status == 303 || status == 307 ||
          status == 308;
      if (isRedirect) {
        if (redirectsFollowed >= nexus::kWebFetchMaxRedirects)
          return "Error: WEB_REDIRECT_BLOCKED: exceeded the maximum of " +
                 std::to_string(nexus::kWebFetchMaxRedirects) + " redirects";
        std::string location = headerValue(transfer.headers, "Location");
        if (location.empty())
          return "Error: WEB_PROVIDER_ERROR: redirect response (HTTP " +
                 std::to_string(status) + ") without a Location header";
        std::string target = nexus::resolveRedirect(location, current);
        std::string err;
        auto next = nexus::validateFetchUrl(target, err);
        if (!next) return "Error: " + err;
        if (!nexus::isSameOrigin(*next, current))
          return "Error: WEB_REDIRECT_BLOCKED: cross-origin redirect to " +
                 next->scheme + "://" + next->host +
                 " is not followed automatically; retry against that URL "
                 "directly";
        if (nexus::isNonPublicIpLiteral(next->host))
          return "Error: WEB_BLOCKED_URL: redirect points at a non-public "
                 "IP address";
        current = *next;
        ++redirectsFollowed;
        continue;  // next hop: fresh resolve + pin (redirect re-validation)
      }

      // Terminal response (any status incl. non-2xx = result, not error).
      finalStatus = status;
      finalBody = std::move(transfer.body);
      finalHeaders = std::move(transfer.headers);
      break;
    }
    if (finalStatus == 0)
      return "Error: WEB_PROVIDER_ERROR: no response received";

    std::string contentType = headerValue(finalHeaders, "Content-Type");
    auto kind = nexus::classifyContentType(contentType);
    if (!kind)
      return "Error: WEB_UNSUPPORTED_CONTENT_TYPE: unsupported content "
             "type \"" +
             (contentType.empty() ? std::string("unknown") : contentType) +
             "\"";

    // Content-Length pre-check (over-cap declared = reject, provider.ts).
    {
      std::string declared = headerValue(finalHeaders, "Content-Length");
      if (!declared.empty()) {
        try {
          unsigned long long len = std::stoull(declared);
          if (len > nexus::kWebFetchMaxResponseBytes)
            return "Error: WEB_FETCH_TOO_LARGE: response exceeds the "
                   "maximum of " +
                   std::to_string(nexus::kWebFetchMaxResponseBytes) +
                   " bytes";
        } catch (const std::exception&) {
          // unparseable length: rely on the byte-capped read
        }
      }
    }

    std::string charset = nexus::parseCharset(contentType);
    std::vector<uint8_t> bytes(finalBody.begin(), finalBody.end());
    std::string decoded, derr;
    if (!nexus::decodeDeclaredCharset(bytes, charset, decoded, derr))
      return "Error: " + derr;

    bool truncated = finalBody.size() > nexus::kWebFetchMaxResponseBytes;
    std::string rendered =
        *kind == nexus::FetchableKind::Html
            ? nexus::htmlToText(decoded.substr(0, nexus::kWebFetchMaxBodyChars))
            : decoded.substr(0, nexus::kWebFetchMaxBodyChars);
    if (decoded.size() > nexus::kWebFetchMaxBodyChars) truncated = true;

    // computeFetchOutput contract: header + notice + body + truncation
    // footer, bounded as a whole.
    std::string headerLine = "Fetched " + current.effective + " (HTTP " +
                             std::to_string(finalStatus) + ")\n\n" +
                             nexus::kExternalWebContentNotice + "\n\n";
    std::string out = headerLine + rendered;
    if (truncated) out += nexus::kTruncationFooter;
    if (out.size() > nexus::kWebFetchMaxBodyChars * 2) {
      // Whole-output cap (header+body+footer bounded together).
      std::size_t cap = nexus::kWebFetchMaxBodyChars * 2;
      if (truncated && cap > std::strlen(nexus::kTruncationFooter))
        out = out.substr(0, cap - std::strlen(nexus::kTruncationFooter)) +
              nexus::kTruncationFooter;
      else
        out = out.substr(0, cap);
    }
    return out;
  }
};

}  // namespace

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return WebFetchTool().execute(args);
}
