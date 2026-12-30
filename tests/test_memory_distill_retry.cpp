// THE DISTILL CORRECTION RETRY — the end-to-end pin of the two-attempt loop
// on the schema gate: the first gate failure earns ONE re-issue carrying the
// correction addendum; the second failure takes the drop path; a transport
// failure on the retry keeps the span.
//
// WHAT THIS PINS (the typed oracles are the CALL COUNT + the STORE STATE +
// the WATERMARK — the log lines are product prose ✓ never pinned ✓):
//   (a) RECOVERY — a corrupt first body + a good second: the record lands ✓,
//       exactly two requests were served ✓, the watermark covers the span ✓.
//   (b) BOUNDED — two corrupt bodies: no records ✓, the watermark advances
//       (the span is dropped ✓), exactly two requests were served ✓ (a third
//       well-formed body is NEVER served — the marker fact is absent ✓).
//   (c) NO WASTE — a good first body: the record lands ✓, exactly ONE
//       request was served ✓ (a success never pays for a retry ✓).
//   (d) REFUSAL — no distill provider: the call is refused ✓, NO correction
//       retry fires (zero requests ✓), the watermark holds ✓, pass() is
//       false ✓ (the transport contract ✓).
//
// The fake endpoint serves a BODY SEQUENCE (one file per request; the
// counter file records every served request). Offline by contract ✓: the
// fake binds 127.0.0.1 on an ephemeral port ✓; every DB is a temp file ✓.
#include "../src/core/context_manager.h"
#include "../src/core/llama_client.h"
#include "../src/core/memory_capture.h"

#include <sqlite3.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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

// --- THE FIXTURE INPUTS ✓ (the bodies are the test's own fixtures ✓ — the
// corrupt shape is the unescaped-quote class ✓). ---

/// The corrupt body ✓ — a fact quoting a JSON shape with UNESCAPED quotes
/// (invalid at the string boundary ✓ — the gate refuses it ✓).
const char* kCorruptBodyA =
    R"([{"fact": "the delivery carries {"tool": "read_file"}","confidence":0.9,"status":"open"}])";
const char* kCorruptBodyB =
    R"([{"fact": "another unescaped {"name": "grep"} shape here","confidence":0.8,"status":"open"}])";

/// The good bodies ✓ — each carries the case's marker fact ✓.
std::string goodBody(const std::string& fact) {
  return R"([{"fact":")" + fact +
         R"(","confidence":0.9,"status":"open"}])";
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

// --- THE SEQUENCED FAKE ENDPOINT ✓ — the child serves body file i on
// request i (the last file repeats beyond the sequence) and appends one
// "hit" line per served request ✓ (the parent reads the count ✓). ---
pid_t spawnSequencedServer(int port) {
  const pid_t pid = fork();
  if (pid != 0) return pid;
  // ---- the child ----
  const char* dirEnv = getenv("NEXUS_TEST_DISTILL_BODIES_DIR");
  const std::string dir = dirEnv ? dirEnv : "";
  const char* hitsEnv = getenv("NEXUS_TEST_DISTILL_HITS");
  const std::string hits = hitsEnv ? hitsEnv : "";

  std::vector<std::string> bodies;
  for (int i = 0; i < 64; ++i) {
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%02d", dir.c_str(), i);
    FILE* f = std::fopen(path, "rb");
    if (!f) break;
    std::string body;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) body.append(buf, n);
    std::fclose(f);
    bodies.push_back(std::move(body));
  }
  if (bodies.empty()) bodies.push_back("[]");
  size_t served = 0;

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

  for (int conn = 0; conn < 16; ++conn) {
    const int c = accept(srv, nullptr, nullptr);
    if (c < 0) break;
    // Drain the request (headers + body) ✓ — the same shape the condense
    // fake's request parse uses ✓.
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
    // AN EMPTY CONNECTION IS NOT A SERVED REQUEST ✓ — the readiness probe
    // connects and closes without sending ✓; it gets no body and NO hit
    // ✓ (the served counter — not the connection index — picks the body,
    // so a probe never shifts the sequence ✓).
    if (headerEnd == std::string::npos) {
      close(c);
      continue;
    }
    const std::string& body =
        bodies[(size_t)std::min<size_t>((size_t)served, bodies.size() - 1)];
    ++served;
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
        "{\"id\":\"chatcmpl-distill\",\"object\":\"chat.completion\","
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
    // THE HIT COUNTER ✓ — one line per served request ✓ (appended before
    // the close ✓ — the parent reads it after the synchronous pass ✓).
    if (!hits.empty()) {
      FILE* hf = std::fopen(hits.c_str(), "ab");
      if (hf) {
        std::fputs("hit\n", hf);
        std::fclose(hf);
      }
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

// --- THE FIXTURE ✓ (declaration order is the DESTRUCTION order ✓). ---
struct Fixture {
  std::string db;
  std::string bodiesDir;
  std::string hitsPath;
  pid_t srv = -1;
  int port = 0;
  std::shared_ptr<nexus::ContextManager> ctx;
  nexus::LlamaClient llama;
  std::unique_ptr<nexus::MemoryCapture> cap;
  std::vector<std::string> infos;
};

/// Phase 1 ✓ — the temp DB + the session events (one user message + one
/// tool call ✓ — the trigger's two conditions ✓ at the lowered knobs).
/// Returns the span's last seq ✓ (the watermark the pass must cover ✓).
long long seed(Fixture& f, const std::string& name) {
  f.db = (std::filesystem::temp_directory_path() /
          ("nexus-distill-retry-" + std::to_string(::getpid()) + "-" + name +
           ".db"))
             .string();
  std::filesystem::remove(f.db);
  f.ctx = std::make_shared<nexus::ContextManager>(f.db);
  f.ctx->appendEvent("s-distill", "user/message",
                     "{\"message\":{\"role\":\"user\",\"content\":\"the "
                     "operator asked the distiller about the retry "
                     "contract\"}}");
  f.ctx->appendEvent("s-distill", "tool/call",
                     "{\"turn\":1,\"step\":1,\"callId\":\"c1\","
                     "\"name\":\"shell\",\"arguments\":\"true\"}");
  long long lastSeq = 0;
  for (const auto& ev : f.ctx->getEvents("s-distill"))
    lastSeq = std::max(lastSeq, ev.seq);
  return lastSeq;
}

/// Phase 2 ✓ — the body files, the sequenced fake, the client (the
/// distill-role provider rides it ✓ unless `withDistill=false` ✓) and the
/// capture ✓ (the trigger lowered to 1 token + 1 tool call ✓).
void startEngine(Fixture& f, const std::string& name,
                 const std::vector<std::string>& bodies, bool withDistill) {
  f.bodiesDir = (std::filesystem::temp_directory_path() /
                 ("nexus-distill-retry-" + std::to_string(::getpid()) + "-" +
                  name + "-bodies"))
                    .string();
  std::filesystem::remove_all(f.bodiesDir);
  std::filesystem::create_directories(f.bodiesDir);
  for (size_t i = 0; i < bodies.size(); ++i) {
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%02zu", f.bodiesDir.c_str(), i);
    std::ofstream out(path, std::ios::binary);
    out << bodies[i];
  }
  f.hitsPath = (std::filesystem::temp_directory_path() /
                ("nexus-distill-retry-" + std::to_string(::getpid()) + "-" +
                 name + "-hits"))
                   .string();
  std::filesystem::remove(f.hitsPath);

  f.port = freePort();
  setenv("NEXUS_TEST_DISTILL_BODIES_DIR", f.bodiesDir.c_str(), 1);
  setenv("NEXUS_TEST_DISTILL_HITS", f.hitsPath.c_str(), 1);
  f.srv = spawnSequencedServer(f.port);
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
  if (withDistill) {
    nexus::Provider distill;
    distill.name = "distill-fake";
    distill.role = "distill";
    distill.apiUrl = url;
    distill.apiKey = "test";
    distill.model = "distill-fake-model";
    cfg.providers = std::vector<nexus::Provider>{chat, distill};
  } else {
    cfg.providers = std::vector<nexus::Provider>{chat};
  }
  f.llama.init(cfg);
  f.cap = std::make_unique<nexus::MemoryCapture>(f.ctx.get(), &f.llama,
                                                 "s-distill");
  f.cap->setTrigger(nexus::CaptureTrigger{1, 1});
  f.cap->setInfoSink([&f](const std::string& s) { f.infos.push_back(s); });
}

void teardown(Fixture& f, const std::string& name) {
  f.cap.reset();
  killServer(f.srv);
  f.srv = -1;
  f.ctx.reset();
  std::filesystem::remove(f.db);
  std::filesystem::remove(f.db + "-wal");
  std::filesystem::remove(f.db + "-shm");
  std::filesystem::remove_all(f.bodiesDir);
  std::filesystem::remove(f.hitsPath);
  (void)name;
}

// --- THE TYPED ORACLES ✓ (parsed fields / counts / state ✓ — no wording ✓).

/// The watermark ✓ — the log IS the watermark ✓ (the distill event's
/// coversSeq ✓).
long long watermark(Fixture& f) {
  return nexus::distillWatermark(f.ctx->getEvents("s-distill"));
}

bool hasFact(Fixture& f, const std::string& fact) {
  for (const auto& r : f.ctx->listRecords("main"))
    if (r.fact == fact) return true;
  return false;
}

int hitCount(Fixture& f) {
  std::ifstream in(f.hitsPath);
  int n = 0;
  std::string line;
  while (std::getline(in, line))
    if (!line.empty()) ++n;
  return n;
}

// (a) THE RECOVERY ✓ — corrupt first + good second: the record lands ✓,
// exactly two requests ✓, the watermark covers the span ✓.
void case_recovery() {
  Fixture f;
  const long long lastSeq = seed(f, "a");
  startEngine(f, "a",
              {kCorruptBodyA, goodBody("the retry recovery pin fact")},
              /*withDistill=*/true);
  CHECK(f.cap->passForTest());
  CHECK(hasFact(f, "the retry recovery pin fact"));
  CHECK(hitCount(f) == 2);
  CHECK(watermark(f) == lastSeq);
  teardown(f, "a");
}

// (b) THE BOUND ✓ — two corrupt bodies: no records ✓, the watermark advances
// (the span is dropped ✓), exactly two requests ✓ (the third well-formed
// body is NEVER served ✓ — the loop is bounded ✓).
void case_bounded() {
  Fixture f;
  const long long lastSeq = seed(f, "b");
  startEngine(f, "b",
              {kCorruptBodyA, kCorruptBodyB,
               goodBody("the bounded double-failure marker")},
              /*withDistill=*/true);
  CHECK(f.cap->passForTest());
  CHECK(f.ctx->listRecords("main").empty());
  CHECK(hitCount(f) == 2);
  CHECK(watermark(f) == lastSeq);
  // The drop reports exactly ONE Info row ✓ (the count ✓ — the wording is
  // the product's ✓ never pinned ✓).
  CHECK(f.infos.size() == 1);
  teardown(f, "b");
}

// (c) NO WASTE ✓ — a good first body: the record lands ✓, exactly ONE
// request ✓ (a success never pays for a retry ✓).
void case_no_waste() {
  Fixture f;
  seed(f, "c");
  startEngine(f, "c", {goodBody("the first attempt pin fact")},
              /*withDistill=*/true);
  CHECK(f.cap->passForTest());
  CHECK(hasFact(f, "the first attempt pin fact"));
  CHECK(hitCount(f) == 1);
  teardown(f, "c");
}

// (d) THE REFUSAL CONTRACT ✓ — no distill provider: the call is refused ✓,
// NO correction retry fires (zero requests ✓), the watermark holds ✓,
// pass() is false ✓ (the transport contract ✓).
void case_refusal() {
  Fixture f;
  seed(f, "d");
  startEngine(f, "d", {goodBody("the refusal-case fact that must not land")},
              /*withDistill=*/false);
  CHECK(!f.cap->passForTest());
  CHECK(hitCount(f) == 0);
  CHECK(f.ctx->listRecords("main").empty());
  CHECK(watermark(f) == 0);
  CHECK(f.infos.size() == 1);
  teardown(f, "d");
}

}  // namespace

int main() {
  case_recovery();
  case_bounded();
  case_no_waste();
  case_refusal();
  if (failures) {
    std::printf("%d FAILURE(S)\n", failures);
    return 1;
  }
  std::printf("memory_distill_retry: all cases passed\n");
  return 0;
}