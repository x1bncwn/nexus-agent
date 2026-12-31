// THE DISTILL APPLY — the end-to-end pin: the scheduled distillation pass
// against a REAL store + a REAL LlamaClient riding a test-local fake
// endpoint ✓.
//
// The CONDENSE pass's apply coverage lives in tests/test_memory_condense.cpp
// ✓ — the condense path is deterministic now ✓ (the decider ✓ — there is
// no LLM call to fake ✓).
//
// WHAT THIS PINS (the distill branch ✓):
//   (g) the distiller sees the write-time-dedup manifest ✓ + the distilled
//       record lands with provenance "distill" ✓; the AUTO pass is quiet ✓.
//   (h) /distill forces one pass below the trigger ✓; the flag is consumed
//       ✓ (no re-fire ✓).
//   (i) the role refusal is loud ✓ (episode-limited ✓) and the pass
//       returns false ✓ (the span stays ✓).
//   (j) the role-fallback knob ✓ — the refused call retries on the general
//       pool ✓ and the refusal never surfaces ✓.
//
// Offline by contract ✓: the fake endpoint binds 127.0.0.1 on an ephemeral
// port ✓; every DB is a temp file ✓ (never the production DB ✓).
#include "../src/core/context_manager.h"
#include "../src/core/llama_client.h"
#include "../src/core/logger.hpp"
#include "../src/core/memory_capture.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

namespace {

// --- the log capture (the Logger test seam ✓ — the config suite's shape ✓) --
std::vector<std::string> g_logs;

// --- TYPED LINE READS ✓ (the 2026-12-27 audit campaign: no product-side
// substring matching ✓ — delimiter splits, assertions on PARSED fields ✓).
// The log-wording checks that used to ride a substring helper DEGRADED ✓:
// the STATE checks (hasRecord / bandCount / landed / pass results) are the
// true oracle for every outcome ✓, and the log lines are product prose ✓
// (never pinned ✓ — documented per site ✓).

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

/// The line TEXTS with each leading "[<tag>] " prefix stripped (delimiter
/// COMPUTATION ✓ — stripped repeatedly for nested tags ✓) — the manifest
/// lines' facts are compared EXACT against the fixture's own strings ✓.
static std::vector<std::string> workLogTexts(const std::string& text) {
  std::vector<std::string> out;
  for (std::string line : splitLines(text)) {
    while (line.size() >= 2 && line[0] == '[') {
      const std::size_t close = line.find(']');
      if (close == std::string::npos || close + 2 > line.size() ||
          line[close + 1] != ' ')
        break;
      line = line.substr(close + 2);
    }
    out.push_back(line);
  }
  return out;
}

static bool hasText(const std::vector<std::string>& texts,
                    const std::string& want) {
  for (const auto& t : texts)
    if (t == want) return true;
  return false;
}

long long nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

int freePort() {
  const int s = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  bind(s, (sockaddr*)&addr, sizeof(addr));
  socklen_t len = sizeof(addr);
  getsockname(s, (sockaddr*)&addr, &len);
  const int port = ntohs(addr.sin_port);
  close(s);
  return port;
}

/// The test-local fake endpoint ✓ — answers EVERY request with the canned
/// CONDENSE_BODY (inherited env ✓) inside the proven OpenAI envelope ✓.
pid_t spawnCondenseServer(int port) {
  const pid_t pid = fork();
  if (pid != 0) return pid;
  // ---- the child ----
  const int srv = socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0) _exit(1);
  int one = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(srv, (sockaddr*)&addr, sizeof(addr)) != 0) _exit(1);
  if (listen(srv, 8) != 0) _exit(1);
  const char* bodyEnv = getenv("CONDENSE_BODY");
  const std::string body = bodyEnv ? bodyEnv : "[]";
  for (int conn = 0; conn < 16; ++conn) {
    const int c = accept(srv, nullptr, nullptr);
    if (c < 0) break;
    std::string req;
    char buf[8192];
    size_t headerEnd = std::string::npos;
    size_t contentLength = 0;
    ssize_t n;
    while ((n = read(c, buf, sizeof(buf))) > 0) {
      req.append(buf, (size_t)n);
      if (headerEnd == std::string::npos) {
        headerEnd = req.find("\r\n\r\n");
        if (headerEnd != std::string::npos) {
          std::string lower = req.substr(0, headerEnd);
          for (auto& ch : lower) ch = (char)tolower((unsigned char)ch);
          const auto pos = lower.find("content-length:");
          if (pos != std::string::npos)
            contentLength =
                (size_t)strtoul(lower.c_str() + pos + 15, nullptr, 10);
          if (lower.find("expect: 100-continue") != std::string::npos) {
            const std::string cont = "HTTP/1.1 100 Continue\r\n\r\n";
            if (write(c, cont.data(), cont.size()) < 0) break;
          }
        }
      }
      if (headerEnd != std::string::npos &&
          req.size() >= headerEnd + 4 + contentLength)
        break;
    }
    // THE DUMP ✓ (G1 Task 4): CONDENSE_DUMP set -> the request BODY (what
    // the engine SENT ✓ — the prompt pin reads it ✓) lands in the file ✓.
    const char* dumpPath = getenv("CONDENSE_DUMP");
    if (dumpPath && *dumpPath && headerEnd != std::string::npos) {
      FILE* df = fopen(dumpPath, "wb");
      if (df) {
        const std::string bodyPart = req.substr(headerEnd + 4);
        if (!bodyPart.empty())
          fwrite(bodyPart.data(), 1, bodyPart.size(), df);
        fclose(df);
      }
    }
    // The JSON escape of the canned body ✓ (it carries quotes ✓).
    std::string esc;
    esc.reserve(body.size() * 2 + 16);
    for (char ch : body) {
      if (ch == '"') esc += "\\\"";
      else if (ch == '\\') esc += "\\\\";
      else if (ch == '\n') esc += "\\n";
      else if (ch == '\r') esc += "\\r";
      else if (ch == '\t') esc += "\\t";
      else esc += ch;
    }
    const std::string json =
        "{\"id\":\"chatcmpl-condense\",\"object\":\"chat.completion\","
        "\"created\":1798000000,\"model\":\"loadtest/fake\","
        "\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
        "\"content\":\"" +
        esc +
        "\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":0,\"completion_tokens\":0,"
        "\"total_tokens\":0}}";
    const std::string resp =
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(json.size()) + "\r\nConnection: close\r\n\r\n" + json;
    size_t off = 0;
    while (off < resp.size()) {
      const ssize_t w = write(c, resp.data() + off, resp.size() - off);
      if (w <= 0) break;
      off += (size_t)w;
    }
    shutdown(c, SHUT_WR);
    close(c);
  }
  close(srv);
  _exit(0);
}

void killServer(pid_t pid) {
  if (pid <= 0) return;
  kill(pid, SIGTERM);
  int st = 0;
  for (int i = 0; i < 40 && waitpid(pid, &st, WNOHANG) == 0; ++i)
    usleep(50 * 1000);
  kill(pid, SIGKILL);
  waitpid(pid, &st, 0);
}

/// The fixture ✓ — declaration order is the DESTRUCTION order ✓: the
/// capture (raw-borrowed ✓) dies BEFORE the client and the store ✓.
struct Fixture {
  std::string db;
  pid_t srv = -1;
  int port = 0;
  std::shared_ptr<nexus::ContextManager> ctx;
  nexus::LlamaClient llama;
  std::unique_ptr<nexus::MemoryCapture> cap;
};

/// Phase 1 ✓ — the temp DB, the session events (seq 0 + 1 so the slice is
/// non-empty ✓), the seeded records ✓ and the gate state (last run 25h ago
/// ✓). Returns the seeded ids ✓.
std::vector<std::string> seed(Fixture& f, const std::string& name,
                              const std::vector<std::string>& facts) {
  f.db = (std::filesystem::temp_directory_path() /
          ("nexus-condense-" + std::to_string(::getpid()) + "-" + name +
           ".db"))
             .string();
  std::filesystem::remove(f.db);
  f.ctx = std::make_shared<nexus::ContextManager>(f.db);
  f.ctx->appendEvent("s-condense", "user/message",
                     "{\"message\":{\"role\":\"user\",\"content\":\"the "
                     "operator asked about the deploy window\"}}");
  f.ctx->appendEvent("s-condense", "assistant/message",
                     "{\"message\":{\"role\":\"assistant\",\"content\":\"the "
                     "answer\"}}");
  std::vector<std::string> ids;
  for (size_t i = 0; i < facts.size(); ++i)
    ids.push_back(f.ctx->rememberRecord("main", facts[i], "operator", "{}",
                                        0.9, "open"));
  // The gate state ✓ — the last run 25h ago ✓ (the time gate is open ✓);
  // the accumulation knob comes from the policy ✓.
  f.ctx->setMemory("main", "condense.last_run_at",
                   std::to_string(nowMs() - 25LL * 60LL * 60LL * 1000LL));
  return ids;
}

/// Phase 2 ✓ — the fake endpoint, the client (the distill-role provider
/// rides it ✓) and the capture ✓. `withDistill=false` drops the reserved
/// provider ✓ (case (i)/(j) — the MISSING role pool ✓).
void startEngine(Fixture& f, const std::string& body,
                 const nexus::CondensePolicy& policy,
                 bool withDistill = true) {
  f.port = freePort();
  setenv("CONDENSE_BODY", body.c_str(), 1);
  f.srv = spawnCondenseServer(f.port);
  // The readiness wait ✓ — the child binds+listens; the parent polls the
  // port until it answers ✓ (a dial before the bind would ECONNREFUSED ✓).
  for (int i = 0; i < 100; ++i) {
    const int c = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)f.port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(c, (sockaddr*)&addr, sizeof(addr)) == 0) {
      close(c);
      break;
    }
    close(c);
    usleep(20 * 1000);
  }
  nexus::LlamaConfig cfg;
  const std::string url =
      "http://127.0.0.1:" + std::to_string(f.port) + "/v1/chat/completions";
  cfg.apiUrl = url;
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  nexus::Provider chat;
  chat.name = "chat-fake";
  chat.role = "assistant";
  chat.apiUrl = url;
  chat.apiKey = "test";
  chat.model = "loadtest/fake";
  nexus::Provider distill;
  distill.name = "distill-fake";
  distill.role = "distill";
  distill.apiUrl = url;
  distill.apiKey = "test";
  distill.model = "distill-fake-model";
  cfg.providers = withDistill
                      ? std::vector<nexus::Provider>{chat, distill}
                      : std::vector<nexus::Provider>{chat};
  f.llama.init(cfg);
  f.cap = std::make_unique<nexus::MemoryCapture>(f.ctx.get(), &f.llama,
                                                 "s-condense");
  f.cap->setCondensePolicy(policy);
}

void teardown(Fixture& f, const std::string& name) {
  f.cap.reset();
  killServer(f.srv);
  f.srv = -1;
  f.ctx.reset();
  std::filesystem::remove(f.db);
  std::filesystem::remove(f.db + "-wal");
  std::filesystem::remove(f.db + "-shm");
  (void)name;
}

// (g) THE DISTILLER SEES THE MANIFEST ✓ (G1 Task 4 — write-time dedup):
// the pass's prompt carries the existing records ✓ + the check-before-
// writing contract ✓ (the dump proves the PROMPT — the server writes what
// the engine SENT ✓); the distilled record lands ✓ with provenance
// "distill" ✓. The condense gate is OFF ✓ — the DISTILL branch is the one
// under test ✓.
void case_distill_sees_manifest() {
  g_logs.clear();
  const std::string dumpPath =
      (std::filesystem::temp_directory_path() /
       ("nexus-condense-dump-" + std::to_string(::getpid()) + ".txt"))
          .string();
  std::filesystem::remove(dumpPath);
  Fixture f;
  seed(f, "g", {"the northern pipeline fact for the manifest pin",
                "the southern cache fact for the manifest pin",
                "the eastern rig fact for the manifest pin"});
  CHECK(f.ctx->listRecordHeads("main").size() == 3);  // the fixture invariant ✓
  // The distill response ✓ — one valid record ✓ (the gate's shape ✓).
  const std::string body =
      "[{\"fact\":\"the manifest pin fact\",\"confidence\":0.7,"
      "\"status\":\"open\"}]";
  setenv("CONDENSE_DUMP", dumpPath.c_str(), 1);
  nexus::CondensePolicy off;
  off.enabled = false;  // isolate the DISTILL branch ✓
  startEngine(f, body, off);
  // THE QUIET-AUTO-PASS PIN (the 2026-12-28 operator ruling: the distill
  // messages are TUI noise ✓): the InfoSink stays EMPTY for a successful
  // AUTO pass ✓ (typed: the row count ✓ — the file log carries the honest
  // count ✓; the FAILURES still report ✓ — pinned by cases (i)/(j) ✓).
  std::vector<std::string> infos;
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  // THE TRIGGER ✓ — ≥5K tokens of growth AND 3 tool calls since the
  // watermark ✓: three tool/call events + one large operator message.
  for (int i = 0; i < 3; ++i)
    f.ctx->appendEvent("s-condense", "tool/call",
                       "{\"name\":\"shell\",\"arguments\":\"{}\"}");
  f.ctx->appendEvent("s-condense", "user/message",
                     "{\"message\":{\"role\":\"user\",\"content\":\"" +
                         std::string(24000, 'x') + "\"}}");
  CHECK(f.cap->passForTest());
  CHECK(infos.empty());  // the AUTO pass went quiet ✓
  // THE DUMP carries the manifest facts ✓ + the contract ✓.
  std::ifstream in(dumpPath);
  const std::string dumped((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
  CHECK(!dumped.empty());
  // Typed ✓ — the dump IS the request body ✓ (JSON ✓): PARSE it and read
  // the message CONTENT ✓ (the prompt's newlines are JSON-ESCAPED in the
  // raw body ✓ — parsing is the honest read ✓). The manifest facts are
  // compared EXACT against the parsed work-log texts ✓ (the fixture's own
  // strings ✓). The contract WORDING ("BEFORE writing") and the log line
  // ("distilled N record(s)") are the product's ✓ never pinned ✓
  // (degraded — the record landing below IS the outcome ✓).
  rapidjson::Document doc;
  const bool parsed = nexus::parseJsonObject(dumped, doc);
  CHECK(parsed);
  std::vector<std::string> dumpTexts;
  if (parsed && doc.IsObject() && doc.HasMember("messages") &&
      doc["messages"].IsArray())
    for (const auto& m : doc["messages"].GetArray()) {
      if (!m.IsObject() || !m.HasMember("content") || !m["content"].IsString())
        continue;
      const auto texts = workLogTexts(m["content"].GetString());
      for (const auto& t : texts) dumpTexts.push_back(t);
    }
  CHECK(hasText(dumpTexts, "the northern pipeline fact for the manifest pin"));
  CHECK(hasText(dumpTexts, "the southern cache fact for the manifest pin"));
  CHECK(hasText(dumpTexts, "the eastern rig fact for the manifest pin"));
  // THE RECORD LANDED ✓ — provenance "distill" ✓.
  bool landed = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == "the manifest pin fact") {
      landed = true;
      CHECK(r.provenance == "distill");
    }
  CHECK(landed);
  unsetenv("CONDENSE_DUMP");
  std::filesystem::remove(dumpPath);
  teardown(f, "g");
}

// (h) THE /distill VERB'S ENGINE SIDE ✓ (G5 Task 7): requestDistill()
// forces ONE pass EVEN BELOW the trigger ✓ (the flag rides the wake ✓, the
// pass CONSUMES it ✓). The session carries NO growth events ✓ (the seed's
// two ✓ — far below 5K tokens ✓), so the force is the ONLY way in ✓.
void case_forced_distill() {
  g_logs.clear();
  Fixture f;
  seed(f, "h", {"the forced distill fact for the verb pin"});
  CHECK(f.ctx->listRecordHeads("main").size() == 1);
  const std::string body =
      "[{\"fact\":\"the forced distill pin fact\",\"confidence\":0.6,"
      "\"status\":\"open\"}]";
  nexus::CondensePolicy off;
  off.enabled = false;  // isolate the DISTILL branch ✓
  startEngine(f, body, off);
  // THE FORCED-PASS FEEDBACK PIN ✓: /distill is the operator ASKING ✓ —
  // the outcome Info fires exactly ONCE ✓ (typed: the row count ✓; the
  // wording itself is the product's ✓ never pinned ✓).
  std::vector<std::string> infos;
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  // THE FORCED PASS ✓ — below the trigger ✓, the record lands anyway ✓.
  f.cap->requestDistill();
  CHECK(f.cap->passForTest());
  CHECK(infos.size() == 1);  // the forced pass reported ✓
  bool landed = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == "the forced distill pin fact") landed = true;
  CHECK(landed);
  // THE FLAG IS CONSUMED ✓ — a second pass (no force, no growth) does NOT
  // re-fire the distiller ✓ (the no-re-loop shape ✓). TYPED ORACLE ✓:
  // the request DUMP is ABSENT after the second pass ✓ (file existence ✓
  // — the distiller's call would rewrite it ✓); the log-wording absence
  // is the product's ✓ never pinned ✓ (degraded).
  const std::string hDump =
      (std::filesystem::temp_directory_path() /
       ("nexus-condense-h-dump-" + std::to_string(::getpid()) + ".txt"))
          .string();
  setenv("CONDENSE_DUMP", hDump.c_str(), 1);
  g_logs.clear();
  CHECK(f.cap->passForTest());
  CHECK(!std::filesystem::exists(hDump));  // NOT re-fired ✓
  CHECK(infos.size() == 1);  // the unforced second pass added NOTHING ✓
  unsetenv("CONDENSE_DUMP");
  std::filesystem::remove(hDump);
  teardown(f, "h");
}

// (i) THE ROLE REFUSAL IS LOUD ✓ (G6): no distill provider ✓ — the call
// is refused ✓, the refusal Info fires ONCE per episode ✓ (the forced
// SECOND attempt re-fires the call ✓ but NOT the row ✓ — the 60s-retry
// spam is dead ✓), and the pass returns false ✓ (the span stays ✓).
void case_role_refusal_loud() {
  g_logs.clear();
  Fixture f;
  seed(f, "i", {"the role refusal fact for case i"});
  CHECK(f.ctx->listRecordHeads("main").size() == 1);
  std::vector<std::string> infos;
  startEngine(f, "[]", nexus::CondensePolicy(), /*withDistill=*/false);
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  f.cap->requestDistill();
  CHECK(!f.cap->passForTest());  // refused ✓ — the transport-family false ✓.
  // Typed ✓ — the refusal Info fires EXACTLY ONCE ✓ (the row COUNT ✓).
  // Its WORDING ("refused") is the product's ✓ never pinned ✓ (degraded —
  // in this fixture the only possible Info row IS the refusal ✓: no
  // distill provider, nothing else fires ✓).
  CHECK(infos.size() == 1);
  // THE RATE LIMIT ✓ — the episode flag holds: a SECOND forced attempt
  // re-fires the CALL ✓ but not the INFO ✓.
  f.cap->requestDistill();
  CHECK(!f.cap->passForTest());
  CHECK(infos.size() == 1);
  teardown(f, "i");
}

// (j) THE FALLBACK KNOB ✓ (G6 — the operator's opt-in): ON + the role
// pool missing ✓ — the refused call retries on the CHAT pool ✓, the
// record lands ✓, and the refusal NEVER surfaces ✓ (the fallback
// swallowed it ✓ — the success Info is the only row ✓).
void case_role_fallback_on() {
  g_logs.clear();
  Fixture f;
  seed(f, "j", {"the role fallback fact for case j"});
  CHECK(f.ctx->listRecordHeads("main").size() == 1);
  std::vector<std::string> infos;
  const std::string body =
      "[{\"fact\":\"the fallback pin fact\",\"confidence\":0.65,"
      "\"status\":\"open\"}]";
  startEngine(f, body, nexus::CondensePolicy(), /*withDistill=*/false);
  f.cap->setRoleFallback(true);
  f.cap->setInfoSink([&infos](const std::string& s) { infos.push_back(s); });
  f.cap->requestDistill();
  CHECK(f.cap->passForTest());  // the fallback retried on the chat pool ✓.
  bool landed = false;
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == "the fallback pin fact") landed = true;
  CHECK(landed);
  // Typed ✓ (wording degraded) — the refusal NEVER surfaced ✓: with the
  // fallback ON the call SUCCEEDED (the record landed ✓) and the success
  // Info is the ONLY row ✓ — the row COUNT carries it ✓ (the refusal
  // wording is the product's ✓ never pinned ✓).
  CHECK(infos.size() == 1);
  teardown(f, "j");
}

}  // namespace

int main() {
  Logger::setTestSink([](const std::string& msg, Logger::Level,
                         const std::string& module) {
    if (module == "memory-capture") g_logs.push_back(msg);
  });

  case_distill_sees_manifest();
  case_forced_distill();
  case_role_refusal_loud();
  case_role_fallback_on();

  if (failures == 0) std::printf("memory_condense_apply: all passed\n");
  else std::printf("memory_condense_apply: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}