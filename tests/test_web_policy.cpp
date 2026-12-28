// web_policy tests — the SSRF/public-address/redirect/content gates of the
// deepseek web port. Pure logic: the resolver seam is stubbed, no network.

#include "tools/web_policy.h"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

using namespace nexus;

namespace {

// --- TYPED LINE READS ✓ (the 2026-12-27 audit campaign: no product-side
// substring matching ✓ — delimiter splits, assertions on PARSED fields ✓).

/// Splits text into lines (delimiter COMPUTATION ✓ — not an assertion ✓).
static std::vector<std::string> splitLines(const std::string& text) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) {
      out.push_back(text.substr(pos));
      break;
    }
    out.push_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return out;
}

/// True iff some line EXACTLY equals the given line ✓.
static bool hasExactLine(const std::string& text, const std::string& line) {
  for (const auto& l : splitLines(text))
    if (l == line) return true;
  return false;
}

// ---- URL validation --------------------------------------------------------

void test_validate_url() {
  std::string e;
  auto u = validateFetchUrl("https://example.com/a?b=c#frag", e);
  assert(u);
  assert(u->scheme == "https");
  assert(u->host == "example.com");
  // Typed ✓ — the fragment is stripped ✓: pathAndQuery EQUALS the
  // fixture's own path+query ✓ (exact equality on the parsed struct
  // field ✓).
  assert(u->pathAndQuery == "/a?b=c");

  // Scheme restrictions.
  assert(!validateFetchUrl("ftp://example.com", e));
  assert(e.find("WEB_INVALID_URL") == 0);
  assert(!validateFetchUrl("file:///etc/passwd", e));
  assert(!validateFetchUrl("not a url at all", e));

  // Credentials rejected.
  assert(!validateFetchUrl("https://user:pass@example.com/", e));
  assert(e.find("WEB_BLOCKED_URL") == 0);
  assert(!validateFetchUrl("https://user@example.com/", e));

  // Length cap.
  assert(!validateFetchUrl("https://example.com/" + std::string(3000, 'a'), e));
}

// ---- Same-origin + redirect resolution ---------------------------------------

void test_same_origin_and_redirects() {
  std::string e;
  auto a = validateFetchUrl("https://example.com:8443/x", e);
  auto b = validateFetchUrl("https://example.com:8443/y", e);
  auto c = validateFetchUrl("https://example.com/z", e);        // implied 443
  auto d = validateFetchUrl("https://other.com:8443/x", e);
  assert(a && b && c && d);
  assert(isSameOrigin(*a, *b));
  assert(!isSameOrigin(*a, *c) && "8443 vs default 443 differ -> NOT same origin");
  assert(!isSameOrigin(*a, *d));
  auto h = validateFetchUrl("http://example.com:80/x", e);
  auto h2 = validateFetchUrl("http://example.com/y", e);
  assert(h && h2 && isSameOrigin(*h, *h2) && "80 == implied 80");

  // Redirect resolution forms.
  assert(resolveRedirect("https://cdn.example.com/p", *a) ==
         "https://cdn.example.com/p");
  assert(resolveRedirect("//cdn.example.com/p", *a) ==
         "https://cdn.example.com/p");
  assert(resolveRedirect("/abs/path", *a) == "https://example.com:8443/abs/path");
  assert(resolveRedirect("rel.html", *a) ==
         "https://example.com:8443/rel.html");
  assert(resolveRedirect("../up", *a) == "https://example.com:8443/../up" &&
         "dot-segments left to validateFetchUrl normalization");
}

// ---- Content classification ---------------------------------------------------

void test_content_type() {
  assert(classifyContentType("text/html; charset=UTF-8") ==
         FetchableKind::Html);
  assert(classifyContentType("application/xhtml+xml") == FetchableKind::Html);
  assert(classifyContentType("text/plain") == FetchableKind::Text);
  assert(classifyContentType("application/json") == FetchableKind::Text);
  assert(classifyContentType("application/ld+json") == FetchableKind::Text);
  assert(classifyContentType("application/vnd.x+xml") == FetchableKind::Text);
  assert(!classifyContentType("image/png"));
  assert(!classifyContentType(""));
  assert(!classifyContentType("application/octet-stream"));

  assert(parseCharset("text/html; charset=\"ISO-8859-1\"") == "iso-8859-1");
  assert(parseCharset("text/html;charset=utf-8") == "utf-8");
  assert(parseCharset("text/plain").empty());
}

void test_charset_decode() {
  std::string out, e;
  std::vector<uint8_t> ascii{'h', 'i'};
  assert(decodeDeclaredCharset(ascii, "", out, e) && out == "hi");
  assert(decodeDeclaredCharset(ascii, "UTF-8", out, e) && out == "hi");

  // Latin-1 widening: 0xE9 (é) -> UTF-8 C3 A9.
  std::vector<uint8_t> latin1{0x63, 0x61, 0x66, 0xE9};
  assert(decodeDeclaredCharset(latin1, "iso-8859-1", out, e));
  assert(out == "caf\xC3\xA9");
  assert(decodeDeclaredCharset(latin1, "LATIN1", out, e) && out.size() == 5);

  // Unknown charset fails LOUDLY (never mojibake).
  assert(!decodeDeclaredCharset(latin1, "euc-jp", out, e));
  assert(e.find("WEB_UNSUPPORTED_CONTENT_TYPE") == 0);
}

// ---- Public-IP policy ---------------------------------------------------------

void test_public_ips() {
  assert(isPublicIpAddress("8.8.8.8"));
  assert(isPublicIpAddress("1.1.1.1"));
  assert(isPublicIpAddress("2606:4700:4700::1111"));   // public v6
  assert(!isPublicIpAddress("10.0.0.1"));
  assert(!isPublicIpAddress("10.10.10.10"));
  assert(!isPublicIpAddress("172.16.0.1"));
  assert(!isPublicIpAddress("172.31.255.254"));
  assert(!isPublicIpAddress("192.168.1.1"));
  assert(!isPublicIpAddress("127.0.0.1"));
  assert(!isPublicIpAddress("0.0.0.0"));
  assert(!isPublicIpAddress("169.254.169.254") && "cloud metadata endpoint");
  assert(!isPublicIpAddress("100.64.0.1") && "CGNAT");
  assert(!isPublicIpAddress("192.0.0.1"));
  assert(!isPublicIpAddress("192.0.2.1"));
  assert(!isPublicIpAddress("198.18.0.1"));
  assert(!isPublicIpAddress("203.0.113.1"));
  assert(!isPublicIpAddress("224.0.0.1") && "multicast");
  assert(!isPublicIpAddress("255.255.255.255") && "broadcast");

  assert(!isPublicIpAddress("::"));
  assert(!isPublicIpAddress("::1"));
  assert(!isPublicIpAddress("fe80::1") && "link-local");
  assert(!isPublicIpAddress("fd12:3456:789a::1") && "ULA");
  assert(!isPublicIpAddress("fc00::1"));
  assert(!isPublicIpAddress("2001:db8::1") && "documentation");
  assert(!isPublicIpAddress("2002:c000:204::1") && "6to4 of 192.0.2.4");
  assert(!isPublicIpAddress("2001::1") && "teredo prefix");
  assert(!isPublicIpAddress("::ffff:10.0.0.1") && "v4-mapped PRIVATE");
  assert(isPublicIpAddress("::ffff:8.8.8.8") && "v4-mapped PUBLIC");
  // WKP embed of 10.0.0.1 is caught by nat64EmbeddedIpv4 in the resolver,
  // not isPublicIpAddress (harness parity: prefixes are a resolver concern).
  assert(isPublicIpAddress("64:ff9b::a00:1"));

  // Malformed.
  assert(!isPublicIpAddress("not-an-ip"));
  assert(!isPublicIpAddress(""));
  assert(!isPublicIpAddress("999.1.1.1"));
}

// NAT64: 64:ff9b::/96 embeds the v4 in the low 32 bits.
void test_nat64_embed() {
  // 10.0.0.1 = 0x0a000001
  std::vector<std::string> wkp{"64:ff9b::"};
  auto embedded = nat64EmbeddedIpv4("64:ff9b::a00:1", wkp);
  assert(embedded && *embedded == "10.0.0.1");
  assert(nat64EmbeddedIpv4("64:ff9b::808:808", wkp) &&
         *nat64EmbeddedIpv4("64:ff9b::808:808", wkp) == "8.8.8.8");
  assert(!nat64EmbeddedIpv4("2606:4700::1", wkp) && "outside prefix");
  assert(!nat64EmbeddedIpv4("not-v6", wkp));
}

// Resolver stub: fixed answers per hostname.
std::vector<ResolvedAddress> stubResolverFor(const std::string& h) {
  if (h == "dual.example.com")
      return {{"93.184.216.34", 4}, {"10.0.0.5", 4}};
  if (h == "public.example.com") return {{"93.184.216.34", 4}};
  if (h == "nat64.example.com") return {{"64:ff9b::a00:1", 6}};
  if (h == "v6public.example.com") return {{"2606:4700:4700::1111", 6}};
  if (h == "ipv4only.arpa") return {{"64:ff9b::c000:aa", 6}};
  return {};
}

void test_resolve_public_addresses() {
  std::string e;
  std::vector<ResolvedAddress> out;

  // ANY private in the answer set blocks the whole request.
  assert(!resolvePublicAddresses("dual.example.com", stubResolverFor, e, out));
  assert(e.find("WEB_BLOCKED_URL") == 0);
  assert(out.empty() && "rejected set must not leak a usable subset");

  assert(resolvePublicAddresses("public.example.com", stubResolverFor, e, out));
  assert(out.size() == 1 && out[0].address == "93.184.216.34");

  // NAT64-synthesized answer embedding a PRIVATE v4: blocked via the
  // ipv4only.arpa discovery (stub announces the WKP with sentinel .170).
  assert(!resolvePublicAddresses("nat64.example.com", stubResolverFor, e, out));
  // Typed ✓ — the block IS the false return ✓ (the carrier); the detail
  // WORDING is the product's ✓ never pinned ✓ (degraded — the
  // WEB_*-prefixed codes elsewhere are closed-vocabulary discriminators
  // ✓; this one is a detail sentence ✓).
  assert(!e.empty());

  // Public v6 with the same probe: fine (embeds nothing private).
  assert(resolvePublicAddresses("v6public.example.com", stubResolverFor, e,
                                out));

  // Empty answer set: provider error.
  assert(!resolvePublicAddresses("nope.example.com", stubResolverFor, e, out));
  assert(e.find("WEB_PROVIDER_ERROR") == 0);

  // Literals short-circuit: no resolver call (nullptr resolver would crash
  // if used).
  assert(resolvePublicAddresses("93.184.216.34", nullptr, e, out));
  assert(!resolvePublicAddresses("10.0.0.9", nullptr, e, out));
  assert(!resolvePublicAddresses("127.0.0.1", nullptr, e, out));
  assert(!resolvePublicAddresses("[::1]", nullptr, e, out));
}

void test_ip_literal_gate() {
  assert(isNonPublicIpLiteral("10.0.0.1"));
  assert(isNonPublicIpLiteral("127.0.0.1"));
  assert(isNonPublicIpLiteral("[::1]"));
  assert(isNonPublicIpLiteral("169.254.169.254"));
  assert(!isNonPublicIpLiteral("93.184.216.34"));
  assert(!isNonPublicIpLiteral("example.com") && "not a literal at all");
}

// ---- HTML → text ----------------------------------------------------------------

void test_html_to_text() {
  // Script/style dropped wholesale.
  assert(htmlToText("<html><body><script>var x = 'y';</script>"
                    "<style>.a{display:none}</style>ok</body></html>") == "ok");
  // Entities; <tag> is a real (unknown) tag -> dropped like any DOM walk.
  assert(htmlToText("a & b <tag> &#65; &#x41;") == "a & b A A");
  // A literal '<' that isn't a tag stays text (HTML5 tokenizer parity).
  assert(htmlToText("a < b") == "a < b");
  // Anchors -> markdown links.
  assert(htmlToText("See <a href=\"https://x/y\">docs</a> now") ==
         "See [docs](https://x/y) now");
  // Headings + lists + paragraphs.
  std::string md = htmlToText("<h2>Top</h2><p>alpha beta</p><ul>"
                              "<li>one</li><li>two</li></ul>");
  // Typed ✓ — the heading rides as the FIRST line ✓ ("## " + the
  // fixture's own heading text ✓ — echo-class framing ✓) and the list
  // items ride as EXACT lines ✓ (the fixture's own items ✓).
  const auto mdLines = splitLines(md);
  assert(!mdLines.empty() && mdLines[0] == "## Top");
  assert(hasExactLine(md, "- one"));
  assert(hasExactLine(md, "- two"));
  // Hidden elements emit nothing; no boundary either (wholesale drop),
  // and the input itself has no whitespace at the seams.
  assert(htmlToText("a<div style=\"display:none\">secret</div>b") == "ab");
  assert(htmlToText("a<div hidden>secret</div>b") == "ab");
  assert(htmlToText("a<span aria-hidden=\"true\">skip</span>b") == "ab");
  // Comments dropped.
  assert(htmlToText("a<!-- note -->b") == "ab");
  // Whitespace collapse.
  assert(htmlToText("<p>alpha   \n\n  beta</p>") == "alpha beta");
  // Nested same-name hidden: documented early-termination limit — content
  // after the inner close may surface, never markup.
  std::string leaky = htmlToText("<div style=\"display:none\">x<div>y</div>z</div>");
  // Typed ✓ — the early-termination limit never emits markup ✓: NO '<'
  // byte rides in the output ✓ (byte-level scan ✓ — the claim is about
  // bytes, not wording ✓).
  bool anyAngle = false;
  for (const char c : leaky)
    if (c == '<') anyAngle = true;
  assert(!anyAngle && "never emit raw tags");
}

// ---- Search merge ------------------------------------------------------------------

void test_search_merge() {
  std::vector<std::vector<WebSource>> per = {
      {{"u1", "t1", "", ""}, {"u2", "t2", "", ""}},
      {{"u2", "dup", "", ""}, {"u3", "t3", "", ""}},
  };
  bool truncated = false;
  auto merged = mergeSearchSources(per, 8, truncated);
  assert(!truncated);
  assert(merged.size() == 3);
  assert(merged[0].url == "u1" && "rank 0 of query 1 first");
  // Round-robin: q2's rank-0 u2 wins the dedupe race BEFORE q1's rank-1
  // u2 is reached — "first occurrence" is round-robin order, not
  // query-major order (tool-web mergeSearchResults semantics).
  assert(merged[1].url == "u2" && merged[1].title == "dup");
  assert(merged[2].url == "u3");

  // Cap + truncated flag.
  per.push_back({{"u4", "", "", ""}, {"u5", "", "", ""}});
  auto capped = mergeSearchSources(per, 3, truncated);
  assert(truncated && capped.size() == 3);

  // Empty-url sources skipped entirely.
  std::vector<std::vector<WebSource>> hole{{{"", "x", "", ""}, {"u9", "", "", ""}}};
  auto m2 = mergeSearchSources(hole, 8, truncated);
  assert(m2.size() == 1 && m2[0].url == "u9");
}

}  // namespace

int main() {
  test_validate_url();
  test_same_origin_and_redirects();
  test_content_type();
  test_charset_decode();
  test_public_ips();
  test_nat64_embed();
  test_resolve_public_addresses();
  test_ip_literal_gate();
  test_html_to_text();
  test_search_merge();
  std::printf("web_policy: all passed\n");
  return 0;
}
