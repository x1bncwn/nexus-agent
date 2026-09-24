// web_policy.cpp — implementation of nexus::WebPolicy (see web_policy.h
// for the port contract). Pure logic + getaddrinfo; NO sockets, NO curl
// here (transport lives in builtin_tools.cpp WebFetchTool).

#include "tools/web_policy.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <set>

#include <arpa/inet.h>
#include <netdb.h>

#include <curl/curl.h>

namespace nexus {

namespace {

std::string toLower(std::string s) {
  for (auto& c : s) c = (char)std::tolower((unsigned char)c);
  return s;
}

std::string trim(std::string s) {
  size_t b = 0, e = s.size();
  while (b < e && std::isspace((unsigned char)s[b])) ++b;
  while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
  return s.substr(b, e - b);
}

std::string stripIpv6Brackets(const std::string& host) {
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
    return host.substr(1, host.size() - 2);
  return host;
}

bool parseIpv4(const std::string& text, uint8_t out[4]) {
  return inet_pton(AF_INET, text.c_str(), out) == 1;
}

bool parseIpv6(const std::string& text, uint8_t out[16]) {
  return inet_pton(AF_INET6, stripIpv6Brackets(text).c_str(), out) == 1;
}

std::string dottedQuad(const uint8_t* b) {
  std::string s;
  for (int i = 0; i < 4; ++i) {
    if (i) s += '.';
    s += std::to_string((int)b[i]);
  }
  return s;
}

bool isPublicIpv4Bytes(const uint8_t b[4]) {
  if (b[0] == 0 || b[0] == 10 || b[0] == 127) return false;   // this-net, priv, loopback
  if (b[0] == 100 && (b[1] & 0xC0) == 64) return false;        // 100.64/10 CGNAT
  if (b[0] == 169 && b[1] == 254) return false;                // link-local
  if (b[0] == 172 && (b[1] & 0xF0) == 16) return false;        // 172.16/12
  if (b[0] == 192 && b[1] == 168) return false;                // priv
  if (b[0] == 192 && b[1] == 0 && b[2] == 0) return false;     // 192.0.0.0/24
  if (b[0] == 192 && b[1] == 0 && b[2] == 2) return false;     // TEST-NET-1
  if (b[0] == 198 && (b[1] == 18 || b[1] == 19)) return false; // benchmark
  if (b[0] == 198 && b[1] == 51 && b[2] == 100) return false;  // TEST-NET-2
  if (b[0] == 203 && b[1] == 0 && b[2] == 113) return false;   // TEST-NET-3
  if (b[0] >= 224) return false;  // multicast (224/4), reserved (240/4), bcast
  return true;
}

}  // namespace

// ---- URL policy -----------------------------------------------------------

std::optional<ParsedUrl> validateFetchUrl(const std::string& input,
                                          std::string& error) {
  if (input.size() > kWebFetchMaxUrlLength) {
    error = "WEB_INVALID_URL: URL exceeds the maximum length of " +
            std::to_string(kWebFetchMaxUrlLength);
    return std::nullopt;
  }
  CURLU* u = curl_url();
  if (!u) {
    error = "WEB_PROVIDER_ERROR: url parser unavailable";
    return std::nullopt;
  }
  CURLUcode rc = curl_url_set(u, CURLUPART_URL, input.c_str(),
                              CURLU_NON_SUPPORT_SCHEME | CURLU_PATH_AS_IS);
  if (rc != CURLUE_OK) {
    error = "WEB_INVALID_URL: invalid URL: " + input;
    curl_url_cleanup(u);
    return std::nullopt;
  }

  char* raw = nullptr;
  ParsedUrl out;
  auto grab = [&](CURLUPart part) -> std::string {
    char* v = nullptr;
    if (curl_url_get(u, part, &v, 0) == CURLUE_OK && v) {
      std::string s = v;
      curl_free(v);
      return s;
    }
    if (v) curl_free(v);
    return "";
  };

  out.scheme = toLower(grab(CURLUPART_SCHEME));
  if (out.scheme != "http" && out.scheme != "https") {
    error = "WEB_INVALID_URL: unsupported URL scheme \"" + out.scheme +
            "\" (only http and https are allowed)";
    curl_url_cleanup(u);
    return std::nullopt;
  }
  // Embedded credentials: reject before anything else touches the host.
  {
    char* user = nullptr;
    char* pass = nullptr;
    bool hasUser = curl_url_get(u, CURLUPART_USER, &user, 0) == CURLUE_OK;
    bool hasPass = curl_url_get(u, CURLUPART_PASSWORD, &pass, 0) == CURLUE_OK;
    if (user) curl_free(user);
    if (pass) curl_free(pass);
    if (hasUser || hasPass) {
      error = "WEB_BLOCKED_URL: credentials in URLs are not allowed";
      curl_url_cleanup(u);
      return std::nullopt;
    }
  }
  std::string hostWithBrackets = grab(CURLUPART_HOST);
  if (hostWithBrackets.empty()) {
    error = "WEB_INVALID_URL: URL has no host";
    curl_url_cleanup(u);
    return std::nullopt;
  }
  out.host = toLower(stripIpv6Brackets(hostWithBrackets));
  out.port = grab(CURLUPART_PORT);  // "" when absent (explicit-only)
  std::string path = grab(CURLUPART_PATH);
  std::string query = grab(CURLUPART_QUERY);
  out.pathAndQuery = path;
  if (!query.empty()) out.pathAndQuery += "?" + query;
  // curl_url_get(URL) returns the canonical normalized absolute URL.
  std::string eff = grab(CURLUPART_URL);
  out.effective = eff.empty() ? input : eff;
  curl_url_cleanup(u);
  return out;
}

namespace {
// Re-bracket an IPv6 host for URL reconstruction.
std::string hostForUrl(const ParsedUrl& u) {
  return u.host.find(':') != std::string::npos ? "[" + u.host + "]" : u.host;
}
std::string authority(const ParsedUrl& u) {
  return u.port.empty() ? hostForUrl(u) : hostForUrl(u) + ":" + u.port;
}
}  // namespace

bool isSameOrigin(const ParsedUrl& a, const ParsedUrl& b) {
  if (a.scheme != b.scheme || a.host != b.host) return false;
  auto implied = [](const ParsedUrl& u) {
    if (!u.port.empty()) return u.port;
    return u.scheme == "https" ? std::string("443") : std::string("80");
  };
  return implied(a) == implied(b);
}

std::string resolveRedirect(const std::string& location,
                            const ParsedUrl& base) {
  if (location.empty()) return location;
  if (location.rfind("http://", 0) == 0 || location.rfind("https://", 0) == 0)
    return location;  // absolute; validateFetchUrl re-parses it
  if (location.rfind("//", 0) == 0)
    return base.scheme + ":" + location;  // scheme-relative
  if (location[0] == '/')
    return base.scheme + "://" + authority(base) + location;  // abs-path
  // Path-relative: resolve against the base's directory.
  std::string dir = base.pathAndQuery;
  auto slash = dir.rfind('/');
  dir = slash == std::string::npos ? std::string("/") : dir.substr(0, slash + 1);
  return base.scheme + "://" + authority(base) + dir + location;
}

// ---- Content classification ------------------------------------------------

std::optional<FetchableKind> classifyContentType(const std::string& header) {
  std::string mime = toLower(trim(header.substr(0, header.find(';'))));
  if (mime.empty()) return std::nullopt;
  if (mime == "text/html" || mime == "application/xhtml+xml")
    return FetchableKind::Html;
  if (mime.rfind("text/", 0) == 0) return FetchableKind::Text;
  if (mime == "application/json" || mime == "application/xml" ||
      (mime.size() > 5 && mime.substr(mime.size() - 5) == "+json") ||
      (mime.size() > 4 && mime.substr(mime.size() - 4) == "+xml"))
    return FetchableKind::Text;
  return std::nullopt;
}

std::string parseCharset(const std::string& header) {
  std::string lower = toLower(header);
  size_t pos = lower.find("charset");
  while (pos != std::string::npos) {
    size_t eq = lower.find('=', pos);
    if (eq == std::string::npos) return "";
    size_t v = eq + 1;
    while (v < lower.size() && std::isspace((unsigned char)lower[v])) ++v;
    bool quoted = v < lower.size() && lower[v] == '"';
    if (quoted) ++v;
    size_t end = v;
    while (end < lower.size() && lower[end] != ';' &&
           lower[end] != '"' && !std::isspace((unsigned char)lower[end]))
      ++end;
    std::string cs = trim(lower.substr(v, end - v));
    if (!cs.empty()) return cs;
    pos = lower.find("charset", end);
  }
  return "";
}

bool decodeDeclaredCharset(const std::vector<uint8_t>& bytes,
                            const std::string& charset, std::string& out,
                            std::string& error) {
  std::string cs = toLower(trim(charset));
  if (cs.empty() || cs == "utf-8" || cs == "utf8" || cs == "us-ascii" ||
      cs == "ascii") {
    out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
  }
  if (cs == "iso-8859-1" || cs == "latin1" || cs == "latin-1" ||
      cs == "iso8859-1" || cs == "iso_8859-1") {
    out.clear();
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
      if (b < 0x80) {
        out.push_back((char)b);
      } else {
        out.push_back((char)(0xC0 | (b >> 6)));
        out.push_back((char)(0x80 | (b & 0x3F)));
      }
    }
    return true;
  }
  // No iconv on bionic/Termux and none is a declared dependency — fail
  // loudly rather than return mojibake (harness policy.ts parity).
  error = "WEB_UNSUPPORTED_CONTENT_TYPE: unsupported charset \"" + charset +
          "\"";
  return false;
}

// ---- Public-address policy ---------------------------------------------------

bool isPublicIpAddress(const std::string& ip) {
  uint8_t b4[4];
  if (parseIpv4(ip, b4)) return isPublicIpv4Bytes(b4);
  uint8_t b6[16];
  if (!parseIpv6(ip, b6)) return false;
  bool allZero = true;
  for (int i = 0; i < 16; ++i)
    if (b6[i] != 0) { allZero = false; break; }
  if (allZero) return false;                       // ::
  bool onlyLastByteOne = b6[15] == 1;
  if (onlyLastByteOne)
    for (int i = 0; i < 15; ++i)
      if (b6[i] != 0) { onlyLastByteOne = false; break; }
  if (onlyLastByteOne) return false;               // ::1 loopback
  if (b6[0] == 0xfe && (b6[1] & 0xC0) == 0x80) return false;  // fe80::/10
  if ((b6[0] & 0xFE) == 0xFC) return false;                    // fc00::/7 ULA
  if (b6[0] == 0x20 && b6[1] == 0x01 && b6[2] == 0x0d && b6[3] == 0xb8)
    return false;                                              // 2001:db8::/32 doc
  if (b6[0] == 0x20 && b6[1] == 0x02) return false;            // 2002::/16 6to4
  if (b6[0] == 0x20 && b6[1] == 0x01 && b6[2] == 0 && b6[3] == 0)
    return false;                                              // 2001::/32 teredo
  if (b6[0] == 0x01 && b6[1] == 0x00) {
    bool tail64Zero = true;
    for (int i = 8; i < 16; ++i)
      if (b6[i] != 0) { tail64Zero = false; break; }
    if (tail64Zero) return false;                             // 100::/64 discard
  }
  // IPv4-mapped ::ffff:0:0/96 — classify by the embedded v4 (ipaddr.js).
  bool mapped = true;
  for (int i = 0; i < 10; ++i)
    if (b6[i] != 0) { mapped = false; break; }
  if (mapped && b6[10] == 0xff && b6[11] == 0xff)
    return isPublicIpv4Bytes(b6 + 12);
  return true;
}

std::vector<std::string> discoverNat64Prefixes(AddressResolver resolver) {
  // RFC 7050: under NAT64, ipv4only.arpa carries synthesized AAAA records
  // embedding the well-known sentinel v4s 192.0.0.170/.171. Each such
  // answer's first 12 bytes are the network's DNS64 prefix (/96 layout —
  // the WKP and the dominant NSP shape; longer RFC 6052 layouts are
  // covered when they too embed the sentinels at /96).
  std::vector<std::string> prefixes;
  std::vector<ResolvedAddress> answers;
  if (resolver) answers = resolver("ipv4only.arpa");
  for (const auto& ans : answers) {
    uint8_t b6[16];
    if (ans.family != 6 || !parseIpv6(ans.address, b6)) continue;
    std::string embedded = dottedQuad(b6 + 12);
    if (embedded != "192.0.0.170" && embedded != "192.0.0.171") continue;
    std::string prefix;
    for (int g = 0; g < 6; ++g) {
      if (g) prefix += ':';
      char part[8];
      snprintf(part, sizeof(part), "%x", (b6[g * 2] << 8) | b6[g * 2 + 1]);
      prefix += part;
    }
    prefix += "::";
    if (std::find(prefixes.begin(), prefixes.end(), prefix) == prefixes.end())
      prefixes.push_back(prefix);
  }
  return prefixes;
}

namespace {
// Parse a "64:ff9b::" style /96 prefix into its 12 leading bytes.
bool parseNat64Prefix(const std::string& text, uint8_t out[12]) {
  std::string lhs = text.substr(0, text.find("::"));
  if (lhs.empty() || text.find("::") == std::string::npos) return false;
  uint8_t b6[16];
  // Rebuild a full address by appending a zero quad: prefix::0.0.0.0
  std::string full = lhs + "::0.0.0.0";
  if (!parseIpv6(full, b6)) return false;
  memcpy(out, b6, 12);
  return true;
}
}  // namespace

std::optional<std::string> nat64EmbeddedIpv4(
    const std::string& v6,
    const std::vector<std::string>& nat64Prefixes) {
  uint8_t b6[16];
  if (!parseIpv6(v6, b6)) return std::nullopt;
  for (const auto& prefixText : nat64Prefixes) {
    uint8_t p[12];
    if (!parseNat64Prefix(prefixText, p)) continue;
    if (memcmp(p, b6, 12) == 0) return dottedQuad(b6 + 12);
  }
  return std::nullopt;
}

// ---- Resolver ---------------------------------------------------------------

std::vector<ResolvedAddress> systemResolver(const std::string& hostname) {
  std::vector<ResolvedAddress> out;
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  std::string host = stripIpv6Brackets(hostname);
  if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0) return out;
  char buf[INET6_ADDRSTRLEN];
  for (addrinfo* p = res; p; p = p->ai_next) {
    if (p->ai_family == AF_INET && p->ai_addr) {
      const sockaddr_in* sa = (const sockaddr_in*)p->ai_addr;
      if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) {
        if (std::none_of(out.begin(), out.end(),
                         [&](const ResolvedAddress& a) {
                           return a.address == buf;
                         }))
          out.push_back({buf, 4});
      }
    } else if (p->ai_family == AF_INET6 && p->ai_addr) {
      const sockaddr_in6* sa = (const sockaddr_in6*)p->ai_addr;
      if (inet_ntop(AF_INET6, &sa->sin6_addr, buf, sizeof(buf))) {
        if (std::none_of(out.begin(), out.end(),
                         [&](const ResolvedAddress& a) {
                           return a.address == buf;
                         }))
          out.push_back({buf, 6});
      }
    }
  }
  freeaddrinfo(res);
  return out;
}

bool resolvePublicAddresses(const std::string& hostname,
                            AddressResolver resolver, std::string& error,
                            std::vector<ResolvedAddress>& out,
                            bool probeNat64) {
  out.clear();
  std::string host = stripIpv6Brackets(hostname);
  uint8_t b4[4], b6[16];
  if (parseIpv4(host, b4)) {
    out.push_back({host, 4});
  } else if (parseIpv6(host, b6)) {
    out.push_back({host, 6});
  } else {
    if (!resolver) {
      out.clear();
      error = "WEB_PROVIDER_ERROR: no resolver configured";
      return false;
    }
    out = resolver(host);
    if (out.empty()) {
      out.clear();
      error = "WEB_PROVIDER_ERROR: hostname \"" + hostname +
              "\" resolved to no addresses";
      return false;
    }
  }

  // NAT64 translation check: any v6 answer triggers the probe (plus the
  // RFC 6052 well-known prefix 64:ff9b::/96 unconditionally — strictly
  // safer than the harness's discovered-only set, which it returns on
  // NAT64-enabled networks anyway).
  std::vector<std::string> prefixes;
  bool hasIpv6 = false;
  for (const auto& a : out)
    if (a.family == 6) { hasIpv6 = true; break; }
  if (hasIpv6) {
    if (probeNat64 && resolver) prefixes = discoverNat64Prefixes(resolver);
    if (std::find(prefixes.begin(), prefixes.end(), "64:ff9b::") ==
        prefixes.end())
      prefixes.push_back("64:ff9b::");
  }

  for (const auto& a : out) {
    uint8_t dummy4[4], dummy6[16];
    bool valid = a.family == 4 ? parseIpv4(a.address, dummy4)
                               : a.family == 6 && parseIpv6(a.address, dummy6);
    if (!valid) {
      out.clear();
      error = "WEB_PROVIDER_ERROR: hostname \"" + hostname +
              "\" resolved to an invalid IP address";
      return false;
    }
    if (!isPublicIpAddress(a.address)) {
      out.clear();
      error = "WEB_BLOCKED_URL: URL hostname \"" + hostname +
              "\" resolves to a non-public IP address";
      return false;
    }
    if (a.family == 6) {
      auto embedded = nat64EmbeddedIpv4(a.address, prefixes);
      if (embedded && !isPublicIpAddress(*embedded)) {
        out.clear();
        error = "WEB_BLOCKED_URL: URL hostname \"" + hostname +
                "\" resolves through NAT64 to a non-public IPv4 address";
        return false;
      }
    }
  }
  return true;
}

bool isNonPublicIpLiteral(const std::string& hostname) {
  std::string host = stripIpv6Brackets(hostname);
  uint8_t b4[4], b6[16];
  if (parseIpv4(host, b4) || parseIpv6(host, b6))
    return !isPublicIpAddress(host);
  return false;
}

// ---- HTML → text ---------------------------------------------------------------

namespace {

void appendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back((char)cp);
  } else if (cp < 0x800) {
    out.push_back((char)(0xC0 | (cp >> 6)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back((char)(0xE0 | (cp >> 12)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else {
    out.push_back((char)(0xF0 | (cp >> 18)));
    out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  }
}

// Decode named/numeric entities. `i` points at the '&' — on match it is
// advanced past the ';' and the decoded text is appended.
void decodeEntity(const std::string& s, size_t& i, std::string& out) {
  size_t end = s.find(';', i);
  if (end == std::string::npos || end - i > 12) { out += s[i]; return; }
  std::string body = s.substr(i + 1, end - i - 1);
  if (!body.empty() && body[0] == '#') {
    uint32_t cp = 0;
    bool ok = false;
    if (body.size() > 1 && (body[1] == 'x' || body[1] == 'X')) {
      for (size_t k = 2; k < body.size(); ++k) {
        int d = std::isdigit((unsigned char)body[k])
                    ? body[k] - '0'
                    : (std::tolower((unsigned char)body[k]) - 'a' + 10);
        if (d < 0 || d > 15) { ok = false; break; }
        cp = cp * 16 + d;
        ok = true;
      }
    } else {
      for (size_t k = 1; k < body.size(); ++k) {
        if (!std::isdigit((unsigned char)body[k])) { ok = false; break; }
        cp = cp * 10 + (body[k] - '0');
        ok = true;
      }
    }
    if (ok && cp > 0 && cp < 0x110000) {
      appendUtf8(out, cp == 0xA0 ? ' ' : cp);  // nbsp collapses to space
      i = end;
      return;
    }
  } else {
    const std::map<std::string, std::string> named = {
        {"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""},
        {"apos", "'"}, {"nbsp", " "}, {"middot", "\xC2\xB7"},
        {"hellip", "..."}, {"mdash", "\xE2\x80\x94"},
        {"ndash", "\xE2\x80\x93"}, {"laquo", "\xC2\xAB"}, {"raquo", "\xC2\xBB"}};
    auto it = named.find(body);
    if (it != named.end()) { out += it->second; i = end; return; }
  }
  out += s[i];  // unknown entity: keep '&'
}

// Find "</name" with a tag boundary after (>, /, or whitespace) —
// network-of-findRawTextEnd semantics for raw-text elements.
size_t findRawTextEnd(const std::string& lower, const std::string& name,
                      size_t from) {
  std::string prefix = "</" + name;
  size_t cand = lower.find(prefix, from);
  while (cand != std::string::npos) {
    char after = cand + prefix.size() < lower.size()
                     ? lower[cand + prefix.size()]
                     : '\0';
    if (after == '\0' || after == '>' || after == '/' ||
        std::isspace((unsigned char)after))
      return cand;
    cand = lower.find(prefix, cand + prefix.size());
  }
  return std::string::npos;
}

const std::set<std::string> kVoidElements = {
    "area", "base", "br", "col", "embed", "hr", "img", "input", "link",
    "meta", "param", "source", "track", "wbr"};
const std::set<std::string> kRawTextElements = {
    "script", "style", "noscript", "template", "title"};

bool isBoundaryTag(const std::string& name) {
  return name == "p" || name == "div" || name == "section" ||
         name == "article" || name == "aside" || name == "nav" ||
         name == "header" || name == "footer" || name == "blockquote" ||
         name == "pre" || name == "table" || name == "tbody" ||
         name == "thead" || name == "tfoot" || name == "tr" ||
         name == "ul" || name == "ol" || name == "dl" ||
         name == "figure" || name == "figcaption" || name == "form" ||
         name == "main";
}

bool isHeading(const std::string& name) {
  return name.size() == 2 && name[0] == 'h' && name[1] >= '1' &&
         name[1] <= '6';
}

// Does an opening tag's raw source look hidden? Crude but covers the
// harness's rule list: `hidden`, aria-hidden="true", input type=hidden,
// style display:none / visibility:hidden|collapse (with optional
// !important).
bool tagIsHidden(const std::string& tagLower) {
  size_t attrEnd = tagLower.rfind('>');
  std::string body = tagLower.substr(0, attrEnd == std::string::npos
                                           ? tagLower.size() : attrEnd);
  if (body.find(" hidden") != std::string::npos) return true;
  size_t aria = body.find("aria-hidden");
  if (aria != std::string::npos) {
    size_t eq = body.find('=', aria);
    if (eq != std::string::npos) {
      size_t v = body.find('"', eq);
      if (v != std::string::npos &&
          body.compare(v + 1, 4, "true") == 0)
        return true;
    }
  }
  if (body.find("type=\"hidden\"") != std::string::npos ||
      body.find("type='hidden'") != std::string::npos)
    return true;
  size_t style = body.find("style");
  if (style != std::string::npos) {
    size_t eq = body.find('=', style);
    size_t q1 = body.find('"', eq);
    size_t q2 = q1 == std::string::npos ? std::string::npos
                                        : body.find('"', q1 + 1);
    if (q1 != std::string::npos && q2 != std::string::npos) {
      std::string css = body.substr(q1 + 1, q2 - q1 - 1);
      // strip spaces to make "display : none" == "display:none"
      std::string squeezed;
      for (char c : css)
        if (!std::isspace((unsigned char)c)) squeezed.push_back(c);
      if (squeezed.find("display:none") != std::string::npos) return true;
      if (squeezed.find("visibility:hidden") != std::string::npos ||
          squeezed.find("visibility:collapse") != std::string::npos)
        return true;
    }
  }
  return false;
}

}  // namespace

std::string htmlToText(const std::string& html) {
  std::string out;
  std::string lower = toLower(html);
  std::vector<std::string> anchorStack;  // open <a> hrefs ("" when absent)
  // Pending-space state persists ACROSS text runs and tags so a space
  // before an element boundary survives ("x <b>y" -> "x y", "a < b" keeps
  // its gap). Re-derived never; flushed by the next emitted character.
  bool pendingSpace = false;

  auto blockBoundary = [&]() {
    // Collapse repeats: keep at most two trailing newlines. A pending space
    // before a block break is dropped (markdown semantics).
    pendingSpace = false;
    size_t n = 0;
    while (n < 2 && out.size() >= n + 1 && out[out.size() - 1 - n] == '\n')
      ++n;
    out += (n >= 2 ? "" : std::string(2 - n, '\n'));
  };
  auto flushSpace = [&]() {
    if (pendingSpace) { out += ' '; pendingSpace = false; }
  };

  size_t i = 0;
  while (i < html.size()) {
    if (html[i] != '<') {
      // Text run: decode entities, collapse whitespace.
      size_t run = html.find('<', i);
      if (run == std::string::npos) run = html.size();
      for (size_t k = i; k < run; ++k) {
        char c = html[k];
        if (html[k] == '&') {
          if (pendingSpace) { out += ' '; pendingSpace = false; }
          decodeEntity(html, k, out);
          continue;
        }
        if (std::isspace((unsigned char)c)) { pendingSpace = true; continue; }
        if (pendingSpace) { out += ' '; pendingSpace = false; }
        out += c;
      }
      i = run;
      continue;
    }

    // Comment?
    if (html.compare(i, 4, "<!--") == 0) {
      size_t end = html.find("-->", i + 4);
      i = end == std::string::npos ? html.size() : end + 3;
      continue;
    }

    // Literal '<' (HTML5 tokenizer parity): not a tag unless followed by a
    // letter, '/', '!' or '?'. "a < b" keeps its '<' as text instead of
    // swallowing up to the next '>'.
    {
      char next = i + 1 < html.size() ? html[i + 1] : '\0';
      if (!(std::isalpha((unsigned char)next) || next == '/' || next == '!' ||
            next == '?')) {
        if (pendingSpace) { out += ' '; pendingSpace = false; }
        out += '<';
        ++i;
        continue;
      }
    }

    // Parse one tag: <name ...> or </name ...>
    size_t close = html.find('>', i);
    if (close == std::string::npos) break;  // unterminated tail garbage
    std::string tag = html.substr(i, close - i + 1);
    std::string tagLower = toLower(tag);
    bool closing = tagLower.size() > 1 && tagLower[1] == '/';
    size_t nameStart = closing ? 2 : 1;
    size_t nameEnd = nameStart;
    while (nameEnd < tagLower.size() &&
           (std::isalnum((unsigned char)tagLower[nameEnd]) ||
            tagLower[nameEnd] == '-'))
      ++nameEnd;
    std::string name = tagLower.substr(nameStart, nameEnd - nameStart);
    if (name.empty()) { i = close + 1; continue; }

    if (!closing && kRawTextElements.count(name)) {
      // Script/style/etc: drop body wholesale.
      size_t endTag = findRawTextEnd(lower, name, close + 1);
      i = endTag == std::string::npos ? html.size()
                                      : html.find('>', endTag) + 1;
      continue;
    }

    if (closing) {
      if (name == "a") {
        if (!anchorStack.empty()) {
          std::string href = anchorStack.back();
          anchorStack.pop_back();
          if (!href.empty()) out += "](" + href + ")";
        }
      } else if (isHeading(name)) {
        blockBoundary();
      } else if (isBoundaryTag(name)) {
        blockBoundary();
      } else if (name == "li" || name == "dt" || name == "dd") {
        pendingSpace = false;
        out += "\n";
      }
      i = close + 1;
      continue;
    }

    // Opening tag.
    if (tagIsHidden(tagLower)) {
      if (!kVoidElements.count(name)) {
        // Hidden subtree: skip to the first matching close (no nesting
        // tracking — a nested same-name element ends the skip early; we
        // error toward SHOWING extra text, never toward hiding markup).
        size_t endTag = findRawTextEnd(lower, name, close + 1);
        i = endTag == std::string::npos ? html.size()
                                        : html.find('>', endTag) + 1;
      } else {
        i = close + 1;
      }
      continue;
    }
    if (name == "br") {
      pendingSpace = false;
      out += "\n";
    } else if (name == "hr") {
      blockBoundary();
    } else if (name == "a") {
      std::string href;
      size_t hp = tagLower.find("href");
      if (hp != std::string::npos) {
        size_t eq = tagLower.find('=', hp);
        size_t q1 = tagLower.find('"', eq);
        size_t q2 = q1 == std::string::npos ? std::string::npos
                                            : tagLower.find('"', q1 + 1);
        if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1)
          href = tag.substr(q1 + 1, q2 - q1 - 1);  // LOCAL tag coords
      }
      anchorStack.push_back(href);
      flushSpace();
      out += "[";
    } else if (isHeading(name)) {
      blockBoundary();
      out += std::string(name[1] - '0', '#') + " ";
    } else if (name == "li") {
      // List marker replaces a pending space (block-ish semantics).
      pendingSpace = false;
      out += "\n- ";
    } else if (isBoundaryTag(name)) {
      blockBoundary();
    }
    i = close + 1;
  }

  // Trim + squeeze 3+ newlines to 2.
  size_t b = 0, e = out.size();
  while (b < e && std::isspace((unsigned char)out[b])) ++b;
  while (e > b && std::isspace((unsigned char)out[e - 1])) --e;
  std::string result = out.substr(b, e - b);
  size_t pos;
  while ((pos = result.find("\n\n\n")) != std::string::npos)
    result.replace(pos, 3, "\n\n");
  return result;
}

// ---- Search merge ------------------------------------------------------------

std::vector<WebSource> mergeSearchSources(
    const std::vector<std::vector<WebSource>>& perQuery, int maxResults,
    bool& truncated) {
  truncated = false;
  std::vector<WebSource> merged;
  std::set<std::string> seen;
  size_t ranks = 0;
  for (const auto& list : perQuery) ranks = std::max(ranks, list.size());
  for (size_t rank = 0; rank < ranks; ++rank) {
    for (const auto& list : perQuery) {
      if (rank >= list.size()) continue;
      const WebSource& src = list[rank];
      if (src.url.empty() || seen.count(src.url)) continue;
      if ((int)merged.size() == maxResults) { truncated = true; return merged; }
      seen.insert(src.url);
      merged.push_back(src);
    }
  }
  return merged;
}

}  // namespace nexus
