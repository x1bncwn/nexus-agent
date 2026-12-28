// The compaction summary as a MARKDOWN ROW (the B1 ruling, 2026-12-12):
// the summary the engine writes when it compacts the context must reach the
// operator as a RENDERED markdown block — not as a dim plain-text Info line
// (the live report: the summary was there in the log but nothing readable
// painted it).
//
//   Block A — the ENGINE seam: the summary reaches the UI through a
//             DEDICATED sink (the compaction sink); the Info sink carries
//             the header note but NOT the body.
//   Block B — the RENDERER: the summary renders as markdown (a heading and a
//             bold run) through the SAME renderer the agent replies use.
//
// STRUCTURAL CHECKS ONLY (the operator's rule, 2026-12-12): the server
// speaks parsed JSON members, and every assertion reads a parsed member or
// compares exact strings — never a raw-text search over a wire payload.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/context_manager.h"
#include "core/json_util.h"
#include "core/llama_client.h"
#include "tui/mini_highlight.h"

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

namespace {

/// THE SUMMARY the fake summarizer answers with — MARKDOWN (a heading and a
/// bold run), so the renderer pin has something to render.
///
/// THE LENGTH (the engine's own validity guard): a summary shorter than 32
/// non-whitespace characters (or one that opens with '[' / '{') is refused
/// as a malformed summary ✓ (the compaction keeps the previous shape ✓) —
/// so the fixture clears that bar ✓ (36 non-whitespace characters ✓).
const char* const kSummary =
    "## Earlier work\n\n- did **X**\n- did Y\n- and Z too";

/// THE LIVE ECHO (2026-12-27, nexus-agent-1798375808.log:1190): the ACTUAL
/// reply the summarizer returned when it copied a conversation message —
/// over 32 chars and bracket-free (it PASSES the old sanity gate ✓) but
/// carrying NO "## " heading (it fails the template validation ✓ → the
/// nudge retry fires ✓). A FIXTURE (an input ✓), never an assertion.
const char* const kEcho =
    "The builder hit a rapidjson typing problem — `rapidjson::Allocator` "
    "isn't the right allocator type in this vendored version, and "
    "`Document::GetAllocator()` returns `CrtAllocator&`. Let me check the "
    "codebase's proven pattern before fixing:";

/// A tiny OpenAI-shaped HTTP server: answers every request with a
/// chat-completion envelope whose message content is the markdown summary.
/// The compaction's summarizer call is the ONLY request this test makes, so
/// the server needs no request-shape discrimination (and none: a structural
/// discriminator would be a guess about the wire).
class FakeServer {
 public:
  ~FakeServer() { stop(); }

  bool start() {
    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) return false;
    int one = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);  // an ephemeral port
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
      return false;
    if (listen(listenFd_, 8) != 0) return false;
    socklen_t len = sizeof(addr);
    if (getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
      return false;
    port_ = ntohs(addr.sin_port);
    // THE THREAD'S OWN COPY OF THE DESCRIPTOR ✓ — the main thread closes it
    // during stop() ✓, so the server thread must not read the member.
    const int fd = listenFd_;
    th_ = std::thread([this, fd] { serve(fd); });
    return true;
  }

  void stop() {
    stop_.store(true);
    if (listenFd_ >= 0) {
      // shutdown() wakes the blocked accept() ✓; close() then releases the
      // descriptor ✓.
      shutdown(listenFd_, SHUT_RDWR);
      close(listenFd_);
      listenFd_ = -1;
    }
    if (th_.joinable()) th_.join();
  }

  int port() const { return port_; }
  int requests() const { return requests_.load(); }
  /// THE NUDGE MODE ✓ — call BEFORE start(): the first request gets this
  /// reply (the echo class ✓), every later request gets kSummary ✓.
  void setFirstReply(std::string r) { firstReply_ = std::move(r); }

 private:
  void serve(int fd) {
    while (!stop_.load()) {
      sockaddr_in peer{};
      socklen_t plen = sizeof(peer);
      const int conn = accept(fd, reinterpret_cast<sockaddr*>(&peer), &plen);
      if (conn < 0) {
        if (stop_.load()) break;
        continue;
      }
      // Read the request (headers + the Content-Length body).
      std::string buf;
      char tmp[4096];
      size_t want = 0;
      while (true) {
        const ssize_t n = recv(conn, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        buf.append(tmp, static_cast<size_t>(n));
        const size_t hdrEnd = buf.find("\r\n\r\n");
        if (hdrEnd != std::string::npos && want == 0) {
          const size_t cl = buf.find("Content-Length:");
          if (cl != std::string::npos)
            want = static_cast<size_t>(
                std::strtoul(buf.c_str() + cl + 15, nullptr, 10));
        }
        if (want && hdrEnd != std::string::npos &&
            buf.size() >= hdrEnd + 4 + want)
          break;
      }
      requests_.fetch_add(1);
      if (stop_.load()) {
        close(conn);
        break;
      }
      // THE ANSWER (built with RapidJSON ✓ — no hand-rolled escaping ✓).
      // THE NUDGE MODE ✓: with a firstReply set, the FIRST request gets it
      // (the echo class ✓) and every later request gets the structured
      // summary ✓; without one, every request gets kSummary ✓ (the existing
      // tests' contract, unchanged ✓).
      const int n = requests_.load();
      const std::string body =
          envelope(!firstReply_.empty() && n == 1 ? firstReply_ : kSummary);
      std::string head = "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/json\r\n"
                         "Content-Length: " +
                         std::to_string(body.size()) +
                         "\r\nConnection: close\r\n\r\n";
      const std::string out = head + body;
      size_t sent = 0;
      while (sent < out.size()) {
        const ssize_t w = send(conn, out.data() + sent, out.size() - sent, 0);
        if (w <= 0) break;
        sent += static_cast<size_t>(w);
      }
      close(conn);
    }
  }

  /// The chat-completion envelope: {"choices":[{"message":{"content":…}}]}.
  static std::string envelope(const std::string& content) {
    rapidjson::Document doc;
    doc.SetObject();
    auto& a = doc.GetAllocator();
    doc.AddMember("id", nexus::makeString("chatcmpl-test", a), a);
    doc.AddMember("object", nexus::makeString("chat.completion", a), a);
    doc.AddMember("created", nexus::makeInt64(0), a);
    doc.AddMember("model", nexus::makeString("test", a), a);
    rapidjson::Value choices(rapidjson::kArrayType);
    rapidjson::Value choice(rapidjson::kObjectType);
    choice.AddMember("index", nexus::makeInt(0), a);
    rapidjson::Value message(rapidjson::kObjectType);
    message.AddMember("role", nexus::makeString("assistant", a), a);
    message.AddMember("content", nexus::makeString(content, a), a);
    choice.AddMember("message", message, a);
    choice.AddMember("finish_reason", nexus::makeString("stop", a), a);
    choices.PushBack(choice, a);
    doc.AddMember("choices", choices, a);
    rapidjson::Value usage(rapidjson::kObjectType);
    usage.AddMember("prompt_tokens", nexus::makeInt(10), a);
    usage.AddMember("completion_tokens", nexus::makeInt(5), a);
    usage.AddMember("total_tokens", nexus::makeInt(15), a);
    doc.AddMember("usage", usage, a);
    return nexus::serializeJson(doc);
  }

  int listenFd_ = -1;   ///< owned by the MAIN thread only ✓
  int port_ = 0;
  std::string firstReply_;  ///< nudge mode: the FIRST request's reply (empty = off ✓; set before start ✓ — no race)
  std::atomic<int> requests_{0};
  std::atomic<bool> stop_{false};
  std::thread th_;
};

/// The surface event's payload: {"role":…,"message":{"content":…}} — the
/// vocabulary's shape ✓ (the projection reads it ✓).
std::string surfacePayload(const std::string& role, const std::string& content) {
  rapidjson::Document doc;
  doc.SetObject();
  auto& a = doc.GetAllocator();
  doc.AddMember("role", nexus::makeString(role, a), a);
  rapidjson::Value msg(rapidjson::kObjectType);
  msg.AddMember("content", nexus::makeString(content, a), a);
  doc.AddMember("message", msg, a);
  return nexus::serializeJson(doc);
}

/// The harness: a fake server + a client + a session whose log carries a
/// surface big enough for the compaction's span to be non-empty.
struct Harness {
  FakeServer server;
  std::unique_ptr<nexus::LlamaClient> client;
  std::shared_ptr<nexus::ContextManager> ctx;
  std::string db;
  const std::string session = "s-compact-test";
  /// NUDGE MODE ✓ — the first request's reply (empty = off ✓). Set BEFORE
  /// start() ✓ (the server thread reads it only while answering ✓).
  std::string firstReply;

  /// The Info notes the engine emitted (the header + the pre-call note).
  std::vector<std::string> infoLines;
  /// The compaction sink's deliveries (the summary body).
  std::vector<std::string> compactionBodies;
  /// The banner's usage (the 2026-12-13 live audit — opencode parity): the
  /// shadowed span's estimated tokens ("in") and the summary's estimated
  /// tokens ("out") ✓.
  long long compactionInTokens = 0;
  long long compactionOutTokens = 0;
  std::mutex sinkM;

  bool start() {
    server.setFirstReply(firstReply);  // before the thread exists ✓
    if (!server.start()) return false;
    db = "/tmp/opencode/nx-compaction-summary-" + std::to_string(::getpid()) +
         ".db";
    std::remove(db.c_str());
    ctx = std::make_shared<nexus::ContextManager>(db);
    ctx->touchSession(session);

    client = std::make_unique<nexus::LlamaClient>();
    nexus::LlamaConfig cfg;
    cfg.model = "test/model";
    cfg.stream = false;
    cfg.maxContextTokens = 128000;
    cfg.maxContextTokensSet = true;
    cfg.memoryCapture = false;
    // THE PROVIDER BLOCK ✓ — the production shape ✓ (the flat fields are
    // the legacy fallback's ✓).
    nexus::Provider provider;
    provider.name = "test";
    provider.apiUrl = "http://127.0.0.1:" + std::to_string(server.port()) +
                      "/v1/chat/completions";
    provider.apiKey = "test";
    provider.model = "test/model";
    provider.toolCallMode = nexus::ToolCallMode::native;
    provider.sendResponseFormat = true;
    provider.sendTools = true;
    cfg.providers.push_back(provider);
    if (!client->init(cfg)) return false;
    client->setContextManager(ctx);
    client->setSessionId(session);
    client->setInfoSink([this](const std::string& text) {
      std::lock_guard<std::mutex> lk(sinkM);
      infoLines.push_back(text);
    });
    client->setCompactionSink(
        [this](const std::string& body, long long inTok, long long outTok) {
          std::lock_guard<std::mutex> lk(sinkM);
          compactionBodies.push_back(body);
          compactionInTokens = inTok;
          compactionOutTokens = outTok;
        });
    seedLog();
    return true;
  }

  /// THE LOG: a system node + three conversation nodes, each big enough that
  /// the compaction's keep-token tail keeps ONLY the newest one ✓ (so the
  /// span is the two older nodes ✓ and the summary is smaller than them ✓).
  void seedLog() {
    const std::string big(32000, 'x');  // ~8000 estimated tokens
    ctx->appendEvent(session, "system/message",
                     surfacePayload("system", "the system prompt"));
    ctx->appendEvent(session, "user/message",
                     surfacePayload("user", "the old question " + big));
    ctx->appendEvent(session, "assistant/message",
                     surfacePayload("assistant", "the old answer " + big));
    ctx->appendEvent(session, "user/message",
                     surfacePayload("user", "the newest question " + big));
  }

  void cleanup() {
    client.reset();
    ctx.reset();
    std::remove(db.c_str());
  }
};

/// BLOCK A — the ENGINE seam: the summary reaches the UI through the
/// compaction sink ✓, and the Info sink carries the header note but NOT the
/// body ✓.
void test_engine_sink_carries_the_summary() {
  Harness h;
  if (!h.start()) {
    std::printf("FAIL: the harness did not start\n");
    ++failures;
    return;
  }
  // THE FORCED PASS ✓ — the client's public compaction entry ✓ (the same
  // core the request-build gate uses ✓).
  const bool compacted = h.client->compactNow(h.session);
  CHECK(compacted);

  // 1. THE COMPACTION SINK FIRED ONCE ✓ with the markdown body EXACTLY ✓.
  {
    std::lock_guard<std::mutex> lk(h.sinkM);
    CHECK(h.compactionBodies.size() == 1);
    if (h.compactionBodies.size() == 1)
      CHECK(h.compactionBodies[0] == std::string(kSummary));
  }

  // 1b. THE BANNER'S USAGE (the 2026-12-13 live audit — opencode parity):
  // the sink carries the shadowed span's estimated size ("in") and the
  // summary's estimated size ("out") ✓ — the UI labels the banner with
  // them ✓. The span is the two old 32 KB rows (~16 000 tokens) ✓, so
  // "in" must be well above zero ✓; "out" is the summary's own size ✓.
  {
    std::lock_guard<std::mutex> lk(h.sinkM);
    CHECK(h.compactionInTokens > 1000);
    CHECK(h.compactionOutTokens > 0);
    CHECK(h.compactionOutTokens < h.compactionInTokens);
  }

  // 2. THE INFO SINK carried the header note ✓ — and NOT the body ✓ (the
  // body rides the compaction channel only ✓ — exact equality, never a
  // text search ✓).
  {
    std::lock_guard<std::mutex> lk(h.sinkM);
    CHECK(h.infoLines.size() >= 2);
    bool bodyLeaked = false;
    for (const auto& line : h.infoLines)
      if (line == std::string(kSummary)) bodyLeaked = true;
    CHECK(!bodyLeaked);
  }

  // 3. THE SUMMARIZER CALL WENT OUT ONCE ✓ (the fake server's count ✓).
  CHECK(h.server.requests() == 1);

  // 4. THE LOG carries the compaction's own event ✓ — its "summary" MEMBER
  // is the body ✓ (parsed JSON → member → exact equality ✓).
  {
    bool found = false;
    std::string logged;
    for (const auto& ev : h.ctx->getEvents(h.session)) {
      if (ev.type != "compaction/summary") continue;
      rapidjson::Document doc;
      if (!nexus::parseJsonObject(ev.data, doc)) continue;
      if (!doc.HasMember("summary") || !doc["summary"].IsString()) continue;
      logged = doc["summary"].GetString();
      found = true;
    }
    CHECK(found);
    CHECK(logged == std::string(kSummary));
  }

  h.cleanup();
}

/// BLOCK B — the RENDERER: the summary renders as markdown through the same
/// renderer the agent replies use ✓ (a heading + a bold run ✓).
void test_the_summary_renders_as_markdown() {
  nexus::MiniTheme th;
  const nexus::StyledText st = nexus::renderMarkdown(
      kSummary, th, nexus::Color(), nullptr, 1.0);

  // The heading: its own color + bold, the MARKER STRIPPED ✓ (the
  // 2026-12-26 full-rendering fix — the old pin asserted the literal
  // "## Earlier work"; the operator's report: "## tags not being parsed").
  bool heading = false;
  bool strong = false;
  for (const auto& sp : st.spans()) {
    if (sp.color.r == th.mdHeading.r && sp.color.g == th.mdHeading.g &&
        sp.color.b == th.mdHeading.b && sp.bold &&
        sp.text == "Earlier work")
      heading = true;
    if (sp.color.r == th.mdStrong.r && sp.color.g == th.mdStrong.g &&
        sp.color.b == th.mdStrong.b && sp.bold && sp.text == "X")
      strong = true;
  }
  CHECK(heading);
  CHECK(strong);

  // The renderer keeps the CONTENT ✓ — the markers STRIPPED, the words kept ✓.
  CHECK(st.plain_text() ==
        "Earlier work\n\n- did X\n- did Y\n- and Z too");
}

/// THE NUDGE RETRY (the 2026-12-27 echo fix, Task 1): the server answers the
/// FIRST request with the live echo-shaped reply (no template headings ✓ —
/// it passes the OLD sanity gate ✓) and the SECOND with the structured
/// summary ✓. The engine must validate, nudge ONCE, and record the GOOD
/// summary ✓ — the echo never reaches the sink or the log ✓, and the
/// request count proves the retry happened ✓.
void test_the_nudge_retry_retires_the_echo() {
  Harness h;
  h.firstReply = kEcho;
  if (!h.start()) {
    std::printf("FAIL: the harness did not start\n");
    ++failures;
    return;
  }
  const bool compacted = h.client->compactNow(h.session);
  CHECK(compacted);

  // THE SINK carries the GOOD summary ✓ — exactly, never the echo ✓.
  {
    std::lock_guard<std::mutex> lk(h.sinkM);
    CHECK(h.compactionBodies.size() == 1);
    if (h.compactionBodies.size() == 1)
      CHECK(h.compactionBodies[0] == std::string(kSummary));
  }

  // THE RETRY HAPPENED ✓ — two requests: the echo, then the nudge's answer.
  CHECK(h.server.requests() == 2);

  // THE LOG's compaction event carries the GOOD summary ✓ (parsed member ✓).
  {
    bool found = false;
    for (const auto& ev : h.ctx->getEvents(h.session)) {
      if (ev.type != "compaction/summary") continue;
      rapidjson::Document doc;
      if (!nexus::parseJsonObject(ev.data, doc)) continue;
      if (doc.HasMember("summary") && doc["summary"].IsString()) {
        CHECK(std::string(doc["summary"].GetString(),
                          doc["summary"].GetStringLength()) ==
              std::string(kSummary));
        found = true;
      }
    }
    CHECK(found);
  }

  h.cleanup();
}

}  // namespace

int main() {
  test_engine_sink_carries_the_summary();
  test_the_nudge_retry_retires_the_echo();
  test_the_summary_renders_as_markdown();
  if (failures == 0) std::printf("compaction_summary: all passed\n");
  else std::printf("compaction_summary: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}
