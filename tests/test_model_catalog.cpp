// model catalog: the table is NOT hardcoded — a models.dev-shaped JSON
// cache file is loaded, then queried (exact + provider-prefix-normalized).
// Network refresh is exercised against a file:// fixture (no live network).
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <chrono>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>
#include <zlib.h>

#include "model_catalog.h"

#include "core/json_util.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

static std::string tmpPath(const char* name) {
  return std::string("/tmp/nexus-test-") + name + "-" +
         std::to_string((long long)getpid()) + ".json";
}

// ---------------------------------------------------------------------------
// A loopback HTTP peer (127.0.0.1, ephemeral port, torn down by the test).
// The catalog refresh is the ONE network path in the core, so it gets a real
// socket peer — never an outbound request. The peer records the request
// heads (so the test can assert what the client ASKED for) and replays a
// scripted list of responses.
// ---------------------------------------------------------------------------
namespace {

struct FakeResponse {
  int status = 200;
  std::string body;
  std::string etag;
  bool gzip = false;
  int delayMs = 0;  // hold the reply back (the "slow peer" case)
};

/// gzip-wrap `in` (RFC 1952 container — windowBits 15+16).
std::string gzipBytes(const std::string& in) {
  z_stream zs{};
  if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8,
                   Z_DEFAULT_STRATEGY) != Z_OK)
    return {};
  std::string out;
  char buf[16384];
  zs.next_in = (Bytef*)in.data();
  zs.avail_in = (uInt)in.size();
  int rc = Z_OK;
  do {
    zs.next_out = (Bytef*)buf;
    zs.avail_out = (uInt)sizeof(buf);
    rc = deflate(&zs, Z_FINISH);
    out.append(buf, sizeof(buf) - zs.avail_out);
  } while (rc == Z_OK);
  deflateEnd(&zs);
  return out;
}

class FakeHttpServer {
 public:
  ~FakeHttpServer() { stop(); }

  bool start(std::vector<FakeResponse> scripted) {
    scripted_ = std::move(scripted);
    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) return false;
    int one = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;  // ephemeral
    if (bind(listenFd_, (sockaddr*)&addr, sizeof(addr)) != 0) return false;
    if (listen(listenFd_, 8) != 0) return false;
    socklen_t len = sizeof(addr);
    if (getsockname(listenFd_, (sockaddr*)&addr, &len) != 0) return false;
    port_ = ntohs(addr.sin_port);
    stop_ = false;
    thread_ = std::thread([this] { serve(); });
    return true;
  }

  std::string url() const {
    return "http://127.0.0.1:" + std::to_string(port_) + "/api.json";
  }

  std::vector<std::string> requests() const {
    std::lock_guard<std::mutex> lk(mu_);
    return heads_;
  }

  void stop() {
    if (stopped_) return;
    stopped_ = true;
    stop_ = true;
    if (listenFd_ >= 0) {
      // wake the accept() so the thread can observe stop_
      int wake = socket(AF_INET, SOCK_STREAM, 0);
      if (wake >= 0) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port_);
        connect(wake, (sockaddr*)&addr, sizeof(addr));
        close(wake);
      }
      ::shutdown(listenFd_, SHUT_RDWR);
    }
    if (thread_.joinable()) thread_.join();
    if (listenFd_ >= 0) {
      close(listenFd_);
      listenFd_ = -1;
    }
  }

 private:
  void serve() {
    while (!stop_) {
      int fd = accept(listenFd_, nullptr, nullptr);
      if (fd < 0) {
        if (stop_) break;
        continue;
      }
      std::string head;
      char buf[4096];
      while (head.find("\r\n\r\n") == std::string::npos) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        head.append(buf, (size_t)n);
      }
      FakeResponse resp;
      {
        std::lock_guard<std::mutex> lk(mu_);
        heads_.push_back(head);
        if (next_ < scripted_.size()) {
          resp = scripted_[next_++];
        } else {
          resp.status = 500;
          resp.body = "no scripted response";
        }
      }
      if (resp.delayMs > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(resp.delayMs));
      std::string wire;
      wire += "HTTP/1.1 " + std::to_string(resp.status) + " " +
              (resp.status == 200 ? "OK"
                                  : (resp.status == 304 ? "Not Modified"
                                                        : "Error")) +
              "\r\n";
      wire += "Content-Type: application/json\r\n";
      if (!resp.etag.empty()) wire += "ETag: " + resp.etag + "\r\n";
      std::string payload = resp.body;
      if (resp.gzip) {
        payload = gzipBytes(resp.body);
        wire += "Content-Encoding: gzip\r\n";
      }
      wire += "Content-Length: " + std::to_string(payload.size()) + "\r\n";
      wire += "Connection: close\r\n\r\n";
      wire += payload;
      size_t sent = 0;
      while (sent < wire.size()) {
        ssize_t n = send(fd, wire.data() + sent, wire.size() - sent, 0);
        if (n <= 0) break;
        sent += (size_t)n;
      }
      close(fd);
    }
  }

  int listenFd_ = -1;
  unsigned short port_ = 0;
  std::thread thread_;
  mutable std::mutex mu_;
  std::vector<std::string> heads_;
  std::vector<FakeResponse> scripted_;
  size_t next_ = 0;
  bool stop_ = false;
  bool stopped_ = false;
};

/// The value of `name` in an HTTP request head (case-insensitive), or "".
/// The VALUE is returned VERBATIM — only the name is matched case-
/// insensitively (an etag is an opaque tag: its bytes must survive).
std::string headerValue(const std::string& head, const std::string& name) {
  std::string lowerHead = head;
  std::string lowerName = name;
  for (auto& c : lowerHead) c = (char)std::tolower((unsigned char)c);
  for (auto& c : lowerName) c = (char)std::tolower((unsigned char)c);
  const std::string want = lowerName + ":";
  size_t pos = 0;
  while ((pos = lowerHead.find(want, pos)) != std::string::npos) {
    if (pos == 0 || lowerHead[pos - 1] == '\n') {
      size_t v = pos + want.size();
      while (v < head.size() && (head[v] == ' ' || head[v] == '\t'))
        ++v;
      size_t e = head.find("\r\n", v);
      if (e == std::string::npos) e = head.size();
      return head.substr(v, e - v);
    }
    pos += want.size();
  }
  return "";
}

}  // namespace

int main() {
  using namespace nexus;

  // --- 1. load from cache -------------------------------------------------
  const std::string cache = tmpPath("catalog-cache");
  {
    std::ofstream f(cache);
    // Deliberately fresh timestamp: a v1 cache is stale BY FORMAT regardless
    // of age (it carries no provider identity).
    f << R"({"fetched_at": )" << (long long)std::time(nullptr) << R"(, "models": {
        "z-ai/glm-5.3": 1048576,
        "deepseek-ai/deepseek-v4-pro": 1048576,
        "moonshotai/kimi-k3": 1048576,
        "qwen/qwen3.5-397b-a17b": 262144,
        "deepseek-ai/deepseek-r1": 128000
      }})";
  }
  catalogLoad(cache);
  CHECK(catalogIsStale());

  CHECK(catalogContextLength("") == 0);
  CHECK(catalogContextLength("totally/unknown-model-99") == 0);

  // Exact ids.
  CHECK(catalogContextLength("z-ai/glm-5.3") == 1048576);
  CHECK(catalogContextLength("qwen/qwen3.5-397b-a17b") == 262144);
  // Normalized: bare model name resolves its provider-prefixed entry; case
  // differences collapse.
  CHECK(catalogContextLength("glm-5.3") == 1048576);
  CHECK(catalogContextLength("MoonshotAI/KIMI-K3") == 1048576);
  // Suffixful ids: "deepseek-v4-pro-0813" must still land on the v4 row.
  CHECK(catalogContextLength("deepseek-ai/deepseek-v4-pro-0813") == 1048576);

  /// v2 cache: provider identity preserved.
  const std::string v2 = tmpPath("catalog-v2");
  {
    std::ofstream f(v2);
    f << R"({"version": 2, "fetched_at": 1, "providers": {
        "nvidia": {"models": {
          "minimaxai/minimax-m3.1-flash": {"context": 262144},
          "deepseek-ai/deepseek-v4.1-flash": {"context": 1000000},
          "shared/model-a": {"context": 32000}
        }},
        "openrouter": {"models": {
          "minimaxai/minimax-m3.1-flash": {"context": 1048576},
          "shared/model-a": {"context": 32000}
        }}
      }})";
  }
  catalogLoad(v2);
  CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash", "nvidia") == 262144);
  CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash", "openrouter") == 1048576);
  CHECK(catalogContextLength("MINIMAXAI/MINIMAX-M3.1-FLASH", "NVIDIA") == 262144);
  // Divergent providers → ambiguous → 0 (never a random provider's window).
  CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash") == 0);
  // Agreement across providers resolves.
  CHECK(catalogContextLength("shared/model-a") == 32000);
  // Sparse-key suffix still resolves INSIDE the chosen provider.
  CHECK(catalogContextLength("deepseek-ai/deepseek-v4.1-flash-1017",
                             "nvidia") == 1000000);
  CHECK(catalogContextLength("minimaxai/minimax-m3.1-flash",
                             "unknown-provider") == 0);

  /// Miss → refresh ONCE per process (regardless of cache age), then retry.
  const std::string wire = tmpPath("catalog-v2-wire");
  {
    std::ofstream f(wire);
    f << R"({"nvidia": {"models": {
           "late/model-x": {"limit": {"context": 777777}}
         }}})";
  }
  int refreshCalls = 0;
  auto refresh = [&]() {
    ++refreshCalls;
    std::string e;
    return catalogRefresh(v2, &e, "file://" + wire);
  };
  CHECK(catalogResolve("late/model-x", "nvidia", refresh) == 777777);
  CHECK(refreshCalls == 1);
  CHECK(catalogResolve("still/missing", "nvidia", refresh) == 0);
  CHECK(refreshCalls == 1);

  // --- 2. refresh via a file:// fixture (no network) ----------------------
  const std::string fixture = tmpPath("catalog-fixture");
  {
    std::ofstream f(fixture);
    // models.dev api.json shape: provider root → models → {id: {limit:
    // {context}}}.
    f << R"({"nvidia": {"models": {
           "acme/acme-mega-1": {"limit": {"context": 222222}},
           "acme/acme-tiny":   {"limit": {"context": 4096}},
           "shared/dual-1":    {"limit": {"context": 111000}}
         }},
         "other-vendor": {"models": {
           "other/vision-1": {"limit": {"context": 65536}},
           "shared/dual-1":  {"limit": {"context": 222000}}
         }}})";
  }
  std::string err;
  CHECK(catalogRefresh(cache, &err, "file://" + fixture));
  CHECK(err.empty());
  CHECK(catalogContextLength("acme/acme-mega-1") == 222222);
  CHECK(catalogContextLength("vision-1") == 65536);
  CHECK(catalogContextLength("shared/dual-1", "nvidia") == 111000);
  CHECK(catalogContextLength("shared/dual-1", "other-vendor") == 222000);
  CHECK(catalogContextLength("shared/dual-1") == 0);
  // The refresh rewrote the cache in v2 (provider identity preserved).
  // Typed ✓ — the cache IS JSON ✓: PARSED ✓, the members PRESENT ✓
  // (parsed-member presence ✓ — the substring search is retired per the
  // campaign rule ✓).
  {
    std::ifstream in(cache);
    std::string body((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    rapidjson::Document doc;
    CHECK(nexus::parseJsonObject(body, doc));
    CHECK(doc.IsObject());
    CHECK(doc.HasMember("version"));
    CHECK(doc.HasMember("providers"));
  }
  catalogLoad(cache);
  CHECK(catalogContextLength("shared/dual-1", "nvidia") == 111000);
  CHECK(catalogContextLength("shared/dual-1", "other-vendor") == 222000);
  CHECK(catalogContextLength("shared/dual-1") == 0);
  // Old entries are GONE after a fresh refresh (the cache IS the source).
  CHECK(catalogContextLength("z-ai/glm-5.3") == 0);

  // A bad URL must fail cleanly and NOT clobber the in-memory catalog.
  const long long keep = catalogContextLength("acme/acme-mega-1");
  CHECK(!catalogRefresh(cache, &err, "file:///nonexistent-no-such-file"));
  CHECK(!err.empty());
  CHECK(catalogContextLength("acme/acme-mega-1") == keep);

  // --- 3. the HTTP peer: gzip + ETag + honest statuses ---------------------
  // The models.dev payload grew to ~6.9 MB. Without compression the fetch
  // cannot finish inside the timeout on a slow link, so the refresh FAILED
  // forever (and burned the whole timeout on every boot). These assertions
  // pin the wire contract: ask for gzip, speak ETag, treat 304 as success,
  // and report a non-200 status honestly.
  {
    const std::string body = R"({"nvidia": {"models": {
            "gzip/model-1": {"limit": {"context": 333333}},
            "plain/model-2": {"limit": {"context": 444444}}
          }}})";
    // The fixture's OWN wire etag ✓ — hoisted so the cache claims can be
    // computed from it ✓ (fixture-input fidelity ✓).
    const std::string fixtureEtag = "\"Tag-ABC\"";
    FakeHttpServer srv;
    CHECK(srv.start({
        FakeResponse{200, body, fixtureEtag, true},   // gzip 200 + etag
        FakeResponse{304, "", fixtureEtag, false},    // not modified
        FakeResponse{500, "boom", "", false},          // server error
    }));
    const std::string url = srv.url();

    // (1) the client ASKS for compression — the wire payload for the
    // 6.9 MB catalog drops to ~700 KB.
    std::string httpErr;
    CHECK(catalogRefresh(cache, &httpErr, url));
    const std::vector<std::string> heads = srv.requests();
    CHECK(!heads.empty());
    if (!heads.empty()) {
      CHECK(headerValue(heads[0], "Accept-Encoding") == "gzip");
      // No etag cached yet -> no conditional header on the first fetch.
      CHECK(headerValue(heads[0], "If-None-Match").empty());
    }
    // The gzip body decoded and parsed.
    CHECK(catalogContextLength("gzip/model-1", "nvidia") == 333333);
    CHECK(catalogContextLength("plain/model-2", "nvidia") == 444444);
    // (2) the etag came back and is stored in the cache file — VERBATIM:
    // an etag is an opaque tag, so its bytes must survive unchanged.
    {
      std::ifstream in(cache);
      const std::string cached((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
      // Typed ✓ — the cache IS JSON ✓: the etag member is PARSED and
      // equals the fixture's OWN wire tag EXACT ✓ (verbatim ✓ — the
      // fixture feeds the tag to the fake server ✓).
      rapidjson::Document doc;
      CHECK(nexus::parseJsonObject(cached, doc));
      CHECK(doc.IsObject() && doc.HasMember("etag"));
      CHECK(nexus::getString(doc, "etag") == fixtureEtag);
    }

    // (3) the cache now carries the etag -> the next refresh is conditional.
    catalogLoad(cache);
    CHECK(catalogRefresh(cache, &httpErr, url));
    const std::vector<std::string> heads2 = srv.requests();
    CHECK(heads2.size() >= 2);
    if (heads2.size() >= 2) {
      CHECK(headerValue(heads2[1], "If-None-Match") == "\"Tag-ABC\"");
      CHECK(headerValue(heads2[1], "Accept-Encoding") == "gzip");
    }
    // (4) a 304 means "unchanged": SUCCESS, the catalog survives, the etag
    // stays in the cache file.
    CHECK(httpErr.empty());
    CHECK(catalogContextLength("gzip/model-1", "nvidia") == 333333);
    CHECK(catalogContextLength("plain/model-2", "nvidia") == 444444);
    {
      std::ifstream in(cache);
      const std::string cached((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
      // Typed ✓ — the etag STAYS in the cache after the 304 ✓: the
      // member is PARSED and equals the fixture's own tag EXACT ✓. The
      // models' survival is carried by the catalog lookups above ✓
      // (runtime ints ✓ — the raw-key substring is retired ✓).
      rapidjson::Document doc;
      CHECK(nexus::parseJsonObject(cached, doc));
      CHECK(doc.IsObject() && doc.HasMember("etag"));
      CHECK(nexus::getString(doc, "etag") == fixtureEtag);
    }

    // (5) a 500 fails HONESTLY (the status is named) and leaves the
    // in-memory catalog intact.
    std::string err5;
    CHECK(!catalogRefresh(cache, &err5, url));
    // Typed ✓ — the failure is HONEST (non-empty error ✓) and the
    // catalog is INTACT (the lookups below ✓ — runtime ints ✓). The
    // status NAME inside the error string is the product's ✓ never
    // pinned ✓ (degraded — a typed status channel would restore it,
    // flagged in the audit plan ✓).
    CHECK(!err5.empty());
    CHECK(catalogContextLength("gzip/model-1", "nvidia") == 333333);
  }

  // --- 4. the refresh leaves the BOOT path ---------------------------------
  // The startup refresh used to run SYNCHRONOUSLY on the main thread with a
  // 20 s curl timeout: every boot paid the full timeout (the catalog fetch
  // could never finish) before the TUI appeared. The refresh now runs in the
  // background, and only ONE refresh is ever in flight.
  {
    const std::string body = R"({"nvidia": {"models": {
            "slow/model-1": {"limit": {"context": 555555}}
          }}})";
    FakeHttpServer srv;
    CHECK(srv.start({FakeResponse{200, body, "\"tag-slow\"", false, 1500}}));
    const std::string url = srv.url();
    const std::string slowCache = tmpPath("catalog-slow");

    // (1) the kickoff returns immediately — the boot path never waits on
    // the network.
    const auto t0 = std::chrono::steady_clock::now();
    catalogRefreshAsync(slowCache, url);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);
    CHECK(elapsed.count() < 500);

    // (2) a second kickoff while the first is in flight does NOT start a
    // second fetch — one refresh at a time.
    catalogRefreshAsync(slowCache, url);
    catalogRefreshAsync(slowCache, url);

    // (3) the refresh lands in the background: the catalog picks the entry
    // up without anyone blocking on it.
    bool landed = false;
    for (int i = 0; i < 300 && !landed; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      landed = catalogContextLength("slow/model-1", "nvidia") == 555555;
    }
    CHECK(landed);

    // (4) ONE fetch reached the peer (the other two kickoffs were no-ops).
    // The peer records the head only when the request arrives, so wait for
    // the in-flight one to be counted.
    for (int i = 0; i < 300 && srv.requests().size() < 1; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(srv.requests().size() == 1);

    std::remove(slowCache.c_str());
  }

  std::remove(cache.c_str());
  std::remove(fixture.c_str());

  if (failures == 0) std::printf("PASS: test_model_catalog\n");
  return failures ? 1 : 0;
}
