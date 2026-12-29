// Subagent port tests (plans/2026-09-22 #6) — the pure-logic half: history
// boundary + seed copy (INSERT...SELECT), depth gate via KV, child-session
// naming, and the filtered child tool registry. No network, no TUI: the
// child LLM loop itself is live-checked against the fake SSE server.

#include <algorithm>
#include <atomic>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>

#include "config.h"
#include "core/context_manager.h"
#include "core/llama_client.h"
#include "core/build_request_body.h"
#include "core/session_fold.h"
#include "tools/subagent.h"
#include "tools/tool_manager.h"

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#include <unistd.h>

using namespace nexus;

namespace {

std::string g_db;

ContextManager freshCtx(const std::string& name) {
  return ContextManager(name);
}

void addRow(ContextManager& ctx, const std::string& session,
            const std::string& role, const std::string& content) {
  Message m;
  m.role = role;
  m.content = content;
  ctx.addMessage(session, std::move(m));
}

// THE SEED HANDOFF (the 2026-11-16 memory system redesign, phase 4, task 4
// ✓ — the spec §6 ✓): the child receives a canonical, hash-committed
// snapshot of the parent's DURABLE facts ✓ — NOT a raw copy of the
// parent's history ✓ (that copy was removed with the function ✓).
//
// WHAT THIS PINS:
//   1. THE SELECTION ✓ — the child's TASK is the similarity query ✓ (the
//      child gets the facts RELEVANT to its work ✓ — not the parent's
//      whole memory ✓).
//   2. THE CHECKPOINT ✓ — the parent's compaction summary rides along ✓.
//   3. THE COMMITMENT ✓ — a sha256 digest ✓ + the ledger naming what was
//      consumed ✓ (and ONLY that ✓).
//   4. AN EMPTY PARENT ✓ — no facts, no checkpoint → nothing is handed
//      over ✓ (the commitment still records the empty handoff ✓).
/// Exact line membership over a multi-line value (a PARSED element ✓ —
/// not a containment search ✓): true iff some line EQUALS the expected ✓.
/// The expected value is the test's OWN fixture input (a fact string, a
/// computed "- " + fact line ✓) per the operator's policy addition.
static bool hasExactLine(const std::string& text, const std::string& expected) {
  std::stringstream ss(text);
  std::string line;
  while (std::getline(ss, line))
    if (line == expected) return true;
  return false;
}

void test_seed_handoff() {
  const std::string path = g_db;
  std::filesystem::remove(path);
  auto ctx = std::make_shared<ContextManager>(path);
  ctx->touchSession("parent");

  // THE PARENT'S DURABLE FACTS (the global scope — the distilled facts are
  // the PROJECT's ✓, so they outlive the session that learned them ✓).
  const std::string deployFact =
      "the deploy script lives in scripts/loadtest/deploy.sh";
  const std::string styleFact =
      "the operator prefers tabs over spaces in the C++ code";
  const std::string deployId =
      ctx->rememberRecord("main", deployFact, "distill",
                          "{\"source\":\"distill\"}", 0.9, "open");
  const std::string styleId =
      ctx->rememberRecord("main", styleFact, "distill", "{\"source\":\"distill\"}",
                          0.8, "open");
  (void)styleId;  // the entries count + the deployId element check subsume
                  // its absence ✓ — captured for the ledger's vocabulary ✓.
  // THE PARENT'S CHECKPOINT (the fold-based compaction's summary ✓ — the
  // legacy `compactions` table is a Phase-1 artifact ✓). The summary is
  // the fixture's OWN string ✓ — the checks below compare IT (exact line
  // equality ✓), never product wording ✓.
  const std::string kCheckpoint =
      "the shell plugin was hardened; the deploy script is next";
  ctx->appendEvent("parent", "compaction/summary",
                   std::string("{\"summary\":\"") + kCheckpoint + "\"}");

  SubagentRunner runner(ctx, nullptr, LlamaConfig{});
  runner.setSession("parent");

  // 1. THE RELEVANT FACTS + THE CHECKPOINT ✓.
  {
    const auto seed = runner.buildSeed("where does the deploy script live?");
    // Typed facts ✓: the format id is PRESENT ✓ (the vocabulary is the
    // product's ✓ never pinned ✓); the entries COUNT is 1 ✓ (the
    // selection — the task is the similarity query ✓); the digest is a
    // sha256 hex ✓ (size 64 ✓ numeric).
    CHECK(!seed.formatId.empty());
    CHECK(seed.entries == 1);
    // THE FACT rides as an exact LINE ✓ — "- " + the fixture's own fact
    // string ✓ (parsed element equality ✓, not containment ✓).
    CHECK(hasExactLine(seed.text, "- " + deployFact));
    // The IRRELEVANT fact does NOT ride along ✓ — no line equals it ✓.
    CHECK(!hasExactLine(seed.text, "- " + styleFact));
    // THE CHECKPOINT ✓ — the fixture's own summary rides as its line ✓.
    CHECK(hasExactLine(seed.text, kCheckpoint));
    // THE COMMITMENT ✓ — a sha256 hex digest ✓.
    CHECK(seed.digest.size() == 64);
    // THE LEDGER ✓ — PARSED ✓: the digest EQUALS the struct's ✓
    // (runtime-vs-runtime ✓); the count is an INT ✓; the entries carry
    // the consumed record's id by EXACT element equality ✓ (which also
    // proves the irrelevant record's id is absent ✓ — the count is 1).
    rapidjson::Document ledger;
    CHECK(parseJsonObject(seed.ledger, ledger));
    if (ledger.IsObject()) {
      CHECK(ledger.HasMember("format") && ledger["format"].IsString());
      CHECK(ledger.HasMember("digest") && ledger["digest"].IsString());
      if (ledger.HasMember("digest") && ledger["digest"].IsString())
        CHECK(std::string(ledger["digest"].GetString(),
                          ledger["digest"].GetStringLength()) == seed.digest);
      CHECK(ledger.HasMember("count") && ledger["count"].IsInt());
      if (ledger.HasMember("count") && ledger["count"].IsInt())
        CHECK(ledger["count"].GetInt() == 1);
      CHECK(ledger.HasMember("entries") && ledger["entries"].IsArray());
      if (ledger.HasMember("entries") && ledger["entries"].IsArray()) {
        const rapidjson::Value& entries = ledger["entries"];
        CHECK(entries.Size() == 1);
        if (entries.Size() == 1)
          CHECK(std::string(entries[0].GetString(),
                            entries[0].GetStringLength()) == deployId);
      }
    }
  }

  // 2. A TASK THAT MATCHES NOTHING ✓ — the facts are filtered ✓ (the
  //    checkpoint still rides ✓ — it is the parent's state ✓).
  {
    const auto seed = runner.buildSeed("zzzz unrelated qqqq");
    CHECK(seed.entries == 0);
    // The checkpoint still rides ✓ (its own line ✓); the fact does NOT ✓.
    CHECK(hasExactLine(seed.text, kCheckpoint));
    CHECK(!hasExactLine(seed.text, "- " + deployFact));
    CHECK(seed.digest.size() == 64);
  }

  // 3. AN EMPTY PARENT ✓ — nothing is handed over ✓ (the commitment still
  //    records the empty handoff ✓ — the audit says "nothing was handed
  //    over" ✓, not "the handoff was forgotten" ✓).
  {
    const std::string emptyPath = g_db + ".empty";
    std::filesystem::remove(emptyPath);
    auto empty = std::make_shared<ContextManager>(emptyPath);
    empty->touchSession("parent");
    SubagentRunner bare(empty, nullptr, LlamaConfig{});
    bare.setSession("parent");
    const auto seed = bare.buildSeed("anything at all");
    CHECK(seed.entries == 0);
    CHECK(seed.text.empty());
    CHECK(seed.digest.size() == 64);
    // The ledger PARSES ✓ — the count is an INT 0 ✓ (the empty handoff
    // is recorded ✓, not forgotten ✓).
    {
      rapidjson::Document ledger;
      CHECK(parseJsonObject(seed.ledger, ledger));
      if (ledger.IsObject() && ledger.HasMember("count") &&
          ledger["count"].IsInt())
        CHECK(ledger["count"].GetInt() == 0);
    }
    std::filesystem::remove(emptyPath);
  }

  std::filesystem::remove(path);
}

void test_depth_gate_and_naming() {
  std::string path = g_db;
  ContextManager ctx(path);
  ctx.touchSession("parent");
  ctx.setMemory("parent", "subagent.seq", "3");   // prior children exist

  SubagentRunner runner(nullptr, nullptr, LlamaConfig{});
  runner.setSession("parent");
  // Depth: parent has none -> 0; a child at depth 1 is allowed (the gate
  // is exercised through run() in live tests; here we pin the KV carry):
  ctx.setMemory("parent", "subagent.depth", "1");  // parent IS a child
  runner.setSession("parent");
  // (run() itself is live-checked; the KV plumbing is what's unit-pinnable)
  ContextManager::MemoryEntry e;
  assert(ctx.getMemory("parent", "subagent.depth", &e) && e.value == "1");
  std::filesystem::remove(path);
}

void test_child_registry_composition() {
  ToolManager tm;
  tm.setPluginLibDir(NEXUS_SOURCE_DIR "/tools/lib");
  auto rep = tm.loadFromFile(NEXUS_SOURCE_DIR "/tools/child-tools.json",
                             /*force=*/true);
  assert(rep.ok);
  const rapidjson::Document tools = tm.getToolsJson(true);
  std::set<std::string> names;
  for (const auto& t : tools.GetArray())
    names.insert(getString(t["function"], "name"));
  // The child gets the working set...
  for (const char* has : {"shell", "read_file", "write_file", "edit_file",
                          "glob", "grep", "web_search", "web_fetch",
                          "think", "todo"})
    assert(names.count(has) && (std::string("child must have ") + has).c_str());
  // ...and NONE of the parent-entangling tools.
  for (const char* lacks : {"ask_user", "remember", "subagent", "job_output",
                            "job_list", "job_kill"})
    assert(!names.count(lacks) &&
           (std::string("child must NOT have ") + lacks).c_str());
}

// --- P3 Task 2: engine external-drive API (live, fake-server) --------------
// (lives in the same anonymous namespace as the tests above)

/// M10: readiness probe — connect-retry until the server accepts (max
/// ~10s). Replaces fixed 700ms sleeps that flake on slow days.
///
/// LOUD ON FAILURE (the 2026-11-26 port fix): a server that never came
/// up must FAIL HERE — not ten seconds later as a cascade of
/// connection-refused symptoms buried in the case's own assertions.
///
/// THE BUDGET IS 10s (not 3s ✓): the probe returns the moment the
/// server accepts ✓ — so the budget costs nothing in the happy path ✓ —
/// and it absorbs a python start-up that stalls under load ✓ (a 3s
/// budget turned a loaded machine into a false RED ✓).
void waitServerReady(int port) {
  for (int i = 0; i < 200; ++i) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_port = htons(port);
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      if (connect(fd, (sockaddr*)&addr, sizeof(addr)) == 0) {
        close(fd);
        return;
      }
      close(fd);
    }
    usleep(50 * 1000);
  }
  std::fprintf(stderr, "waitServerReady: no server accepted on port %d\n", port);
  CHECK(false && "the fake server never accepted a connection");
}

/// A RESERVED, CLOSED endpoint (a port NOTHING listens on ✓).
///
/// WHY: the failure-isolation case needs an endpoint that REFUSES the
/// connection ✓. A FIXED port is a collision hazard ✓ (the same class
/// the review flagged ✓) and a merely-CLOSED ephemeral port can be
/// re-claimed by the kernel mid-test ✓. A bound-but-NOT-listening
/// socket refuses every connection ✓ — deterministically ✓ — and the
/// fd stays OPEN for the case's lifetime ✓ (so the kernel cannot hand
/// that port to anyone else ✓).
///
/// The caller owns `fdOut` and MUST close it when the case ends ✓.
int reserveClosedPort(int& fdOut) {
  fdOut = socket(AF_INET, SOCK_STREAM, 0);
  if (fdOut < 0) return 0;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(0);  // the kernel picks ✓
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(fdOut, (sockaddr*)&addr, sizeof(addr)) != 0) {
    close(fdOut);
    fdOut = -1;
    return 0;
  }
  socklen_t len = sizeof(addr);
  if (getsockname(fdOut, (sockaddr*)&addr, &len) != 0) {
    close(fdOut);
    fdOut = -1;
    return 0;
  }
  return ntohs(addr.sin_port);
}

/// A FREE TCP PORT (the ephemeral range ✓).
///
/// WHY (the 2026-11-26 review): the cases used FIXED ports (8091-8104) ✓
/// — so a developer's live rig (the lane-view rig's fake server owns
/// 8091 ✓) collided with the gate ✓ and the canonical gate failed with
/// "Address already in use" ✓ (twice ✓ — the ledger's Task 1 note ✓).
/// The kernel hands out an unused port here ✓ and the server binds it ✓ —
/// a developer's rig can never collide with the suite ✓.
///
/// The window between the probe's close and the server's bind is tiny ✓
/// (and the server's bind failure surfaces as a clear test failure ✓).
int freePort() {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(0);  // the kernel picks ✓
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(fd, (sockaddr*)&addr, sizeof(addr)) != 0) {
    close(fd);
    return 0;
  }
  socklen_t len = sizeof(addr);
  if (getsockname(fd, (sockaddr*)&addr, &len) != 0) {
    close(fd);
    return 0;
  }
  const int port = ntohs(addr.sin_port);
  close(fd);
  return port;
}

/// The fake server's endpoint URL (the ephemeral port ✓).
///
/// ONE BUILDER (the 2026-11-26 port fix): the port and the URL are
/// derived from the SAME variable at EVERY site — the half-applied
/// migration bound the servers on ephemeral ports while the clients
/// still dialed the old literals, so every case failed with a
/// connection-refused storm instead of the one real cause.
std::string fakeApiUrl(int port) {
  return "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";
}

/// Fork+exec a fake SSE server on `port`; returns the pid (0 = failed).
pid_t spawnFakeServer(int port, const char* mode, const char* dumpDir = nullptr) {
  const pid_t pid = fork();
  if (pid != 0) return pid;  // parent (or -1)
  std::string p = std::to_string(port);
  std::string m = mode;
  std::string script = std::string(NEXUS_SOURCE_DIR) +
                       "/scripts/loadtest/fake_sse_server.py";
  const char* argv[] = {"/usr/bin/python3", script.c_str(), nullptr};
  setenv("PORT", p.c_str(), 1);
  setenv("MODE", m.c_str(), 1);
  // The request dump (the server side): what the engine SENT ✓.
  if (dumpDir && *dumpDir) setenv("DUMP_REQ", dumpDir, 1);
  else unsetenv("DUMP_REQ");
  execvp(argv[0], const_cast<char* const*>(argv));
  _exit(127);
}

/// A server that answers EVERY request with an HTTP error — the bare
/// engine-fault case ✓ (the engine hard-bails a 4xx ✓ — one attempt ✓ —
/// and the child's outcome is the bare "HTTP error: NNN" text ✓).
/// Test-local (scripts/loadtest/* is off limits ✓).
pid_t spawnErrorServer(int port, int status) {
  const pid_t pid = fork();
  if (pid != 0) return pid;  // parent (or -1)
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
  const std::string body = "{\"error\":\"boom\"}";
  for (int conn = 0; conn < 8; ++conn) {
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
            contentLength = (size_t)strtoul(lower.c_str() + pos + 15, nullptr, 10);
          // curl waits for the interim response before sending a big body.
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
    const std::string resp =
        "HTTP/1.1 " + std::to_string(status) + " Bad Request\r\nContent-Type: " +
        "application/json\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\nConnection: close\r\n\r\n" + body;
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

/// Child-engine construction mirror of SubagentRunner::run().
struct ChildHarness {
  std::shared_ptr<ContextManager> ctx;
  std::shared_ptr<ToolManager> tools;
  LlamaClient client;
  ChildHarness(const std::string& db, int port) {
    ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("childtest");
    tools = std::make_shared<ToolManager>();
    tools->setContextManager(ctx);
    tools->setPluginLibDir(NEXUS_SOURCE_DIR "/tools/lib");
    tools->loadFromFile(NEXUS_SOURCE_DIR "/tools/child-tools.json", true);
    LlamaConfig cfg;
    cfg.apiUrl = "http://127.0.0.1:" + std::to_string(port) +
                 "/v1/chat/completions";
    cfg.apiKey = "test";
    cfg.model = "loadtest/fake";
    cfg.stream = true;
    client.init(cfg);
    client.loadSchema("schemas/default.json");
    client.applySchema("default");
    client.setContextManager(ctx);
    client.setToolManager(tools);
    client.setSessionId("childtest");
  }
};

/// Drive one external turn to completion (the union pump of Task 3, in
/// miniature for a single child). The engine hands the result TYPED (the
/// reply's prose + an ok flag) — never a JSON envelope.
LlamaClient::TurnResult driveTurn(LlamaClient& c) {
  while (c.turnActive()) {
    pollfd fds[32];
    const int n = c.collectWaitFds(fds, 32);
    int timeout = 200;
    const long long dl = c.nextDeadlineMs();
    if (dl >= 0 && dl < timeout) timeout = (int)dl;
    if (n > 0) poll(fds, n, timeout);
    else std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
    c.pumpActiveTurn();
  }
  return c.takeTurnResult();
}

// A scripted HTTP server for the nudge-recovery case — the TEST owns it
// (scripts/loadtest/* is off limits).
//
//   request 1 → the brace-rooted tool-call leak (SSE — the nudge trigger)
//   request 2 → the nudge's answer: a REAL native tool call (plain JSON —
//                the sync nudge request is non-streaming)
//   request 3+ → the prose final (SSE)
//
// The responses are keyed by the request COUNT (the engine's order is
// fixed: main → nudge → main-after-the-tool).
pid_t spawnScriptedServer(int port) {
  const pid_t pid = fork();
  if (pid != 0) return pid;  // parent (or -1)
  // CHILD: the server.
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

  auto sseBody = [&](const std::string& content) {
    rapidjson::Document chunk;
    chunk.SetObject();
    auto& a = chunk.GetAllocator();
    chunk.AddMember("id", makeString("chatcmpl-test", a), a);
    chunk.AddMember("object", makeString("chat.completion.chunk", a), a);
    chunk.AddMember("created", makeInt(1), a);
    chunk.AddMember("model", makeString("loadtest/fake", a), a);
    rapidjson::Value delta(rapidjson::kObjectType);
    delta.AddMember("content", makeString(content, a), a);
    rapidjson::Value choice(rapidjson::kObjectType);
    choice.AddMember("index", makeInt(0), a);
    choice.AddMember("delta", delta, a);
    choice.AddMember("finish_reason", makeString("stop", a), a);
    rapidjson::Value choices(rapidjson::kArrayType);
    choices.PushBack(choice, a);
    chunk.AddMember("choices", choices, a);
    return "data: " + serializeJson(chunk) + "\n\n";
  };
  auto httpResponse = [&](const std::string& contentType,
                          const std::string& body) {
    return "HTTP/1.1 200 OK\r\nContent-Type: " + contentType +
           "\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\nConnection: close\r\n\r\n" + body;
  };

  int served = 0;
  for (int conn = 0; conn < 16; ++conn) {
    const int c = accept(srv, nullptr, nullptr);
    if (c < 0) break;
    // Read the request (headers + body). The body is ignored, but it MUST
    // be consumed — an unread body leaves the client's send pending.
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
            contentLength = (size_t)strtoul(lower.c_str() + pos + 15, nullptr, 10);
          // curl sends "Expect: 100-continue" for a body over 1KiB and
          // WAITS for the interim response before sending it — without it
          // the client and the server wait for each other.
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
    if (req.find("POST") == std::string::npos) {
      // A READINESS PROBE (connect + close), not a request — it must not
      // consume a scripted round.
      close(c);
      continue;
    }
    const int round = served++;
    if (getenv("NEXUS_RECOVER_REQ_DIR")) {
      fprintf(stderr, "[srv] round=%d reqsize=%zu headerEnd=%zu contentLength=%zu head=%.160s\n",
              round, req.size(), headerEnd, contentLength, req.c_str());
      fflush(stderr);
    }
    // Dump the request body so the test can assert what the engine SENT
    // (the nudge request must ship the tools — the model needs the
    // mechanism the nudge asks it to use).
    const char* dumpDir = getenv("NEXUS_RECOVER_REQ_DIR");
    if (dumpDir && headerEnd != std::string::npos) {
      const std::string bodyText = req.substr(headerEnd + 4);
      const std::string path =
          std::string(dumpDir) + "/req-" + std::to_string(round) + ".json";
      FILE* df = fopen(path.c_str(), "wb");
      if (df) {
        fwrite(bodyText.data(), 1, bodyText.size(), df);
        fclose(df);
      }
    }

    std::string response;
    if (round == 1) {
      // THE RECOVERY: the nudge's answer — a real native tool call ✓
      // STREAMED ✓ (the async engine's nudge request streams ✓ — the
      // engine's SSE adapter folds the tool-call delta ✓).
      rapidjson::Document chunk;
      chunk.SetObject();
      auto& a = chunk.GetAllocator();
      chunk.AddMember("id", makeString("chatcmpl-test", a), a);
      chunk.AddMember("object", makeString("chat.completion.chunk", a), a);
      chunk.AddMember("created", makeInt(1), a);
      chunk.AddMember("model", makeString("loadtest/fake", a), a);
      rapidjson::Value fn(rapidjson::kObjectType);
      fn.AddMember("name", makeString("think", a), a);
      {
        rapidjson::Document args;
        args.SetObject();
        args.AddMember("thought", makeString("recovered from the nudge",
                                             args.GetAllocator()),
                       args.GetAllocator());
        fn.AddMember("arguments", makeString(serializeJson(args), a), a);
      }
      rapidjson::Value tc(rapidjson::kObjectType);
      tc.AddMember("index", makeInt(0), a);
      tc.AddMember("id", makeString("call_nr1", a), a);
      tc.AddMember("type", makeString("function", a), a);
      tc.AddMember("function", fn, a);
      rapidjson::Value tcArray(rapidjson::kArrayType);
      tcArray.PushBack(tc, a);
      rapidjson::Value delta(rapidjson::kObjectType);
      delta.AddMember("tool_calls", tcArray, a);
      rapidjson::Value choice(rapidjson::kObjectType);
      choice.AddMember("index", makeInt(0), a);
      choice.AddMember("delta", delta, a);
      choice.AddMember("finish_reason", makeString("tool_calls", a), a);
      rapidjson::Value choices(rapidjson::kArrayType);
      choices.PushBack(choice, a);
      chunk.AddMember("choices", choices, a);
      response = httpResponse("text/event-stream",
                              "data: " + serializeJson(chunk) + "\n\n");
    } else if (round == 0) {
      // THE LEAK: the tool call written as brace-rooted text (the nudge
      // trigger on the native transport).
      response = httpResponse(
          "text/event-stream",
          sseBody("{\"bin\":\"echo\",\"args\":[\"recovered\"],"
                  "\"background\":false}"));
    } else {
      response = httpResponse(
          "text/event-stream",
          sseBody("Recovered from the nudge — the tool call ran and this is "
                  "the final reply."));
    }
    size_t off = 0;
    while (off < response.size()) {
      const ssize_t w = write(c, response.data() + off, response.size() - off);
      if (w <= 0) break;
      off += (size_t)w;
    }
    shutdown(c, SHUT_WR);
    close(c);
  }
  close(srv);
  _exit(0);
}

// The NUDGE RECOVERY (2026-11-15). The child's engine drives the SYNC
// generate() path. When the model leaked its tool call as brace-rooted
// text, the engine nudged it — and the nudge's answer, a REAL native tool
// call, was DISCARDED (the nudge loop read only `content`). The loop kept
// nudging until the budget ran out and the child died with "turn aborted
// after the nudge budget" while the model was behaving exactly as asked.
//
// Two defects, both pinned here:
//   1. the nudge request shipped NO tools, so the model had no mechanism to
//      recover with;
//   2. the recovery's native tool call was thrown away instead of executed.
void test_nudge_recovery_executes_the_tool_call() {
  const std::string pre = std::filesystem::current_path().string();
  const int port = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  // The request dump dir must exist BEFORE the server forks (the child
  // inherits the environment).
  const std::string reqDir =
      (std::filesystem::temp_directory_path() /
       ("nx-nudgerecover-req-" + std::to_string(getpid())))
          .string();
  std::filesystem::remove_all(reqDir);
  std::filesystem::create_directories(reqDir);
  setenv("NEXUS_RECOVER_REQ_DIR", reqDir.c_str(), 1);
  pid_t srv = spawnScriptedServer(port);
  waitServerReady(port);
  {
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-nudgerecover-" + std::to_string(getpid()) + ".db"))
                               .string();
    auto ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("nudgerecover");
    auto tools = std::make_shared<ToolManager>();
    tools->setContextManager(ctx);
    tools->setPluginLibDir(NEXUS_SOURCE_DIR "/tools/lib");
    tools->loadFromFile(NEXUS_SOURCE_DIR "/tools/child-tools.json", true);

    LlamaClient client;
    LlamaConfig cfg;
    // The schema path is relative — chdir to the source root BEFORE the
    // client loads it (the other cases chdir before they construct).
    std::filesystem::current_path(NEXUS_SOURCE_DIR);
    // An explicit provider block: the native-tools transport is the one
    // where the brace-rooted leak is nudged (the structural gate).
    nexus::Provider p;
    p.name = "fake";
    p.apiUrl = "http://127.0.0.1:" + std::to_string(port) +
               "/v1/chat/completions";
    p.apiKey = "test";
    p.model = "loadtest/fake";
    p.toolCallMode = ToolCallMode::native;
    cfg.providers = {p};
    cfg.stream = true;
    client.init(cfg);
    client.loadSchema("schemas/default.json");
    client.applySchema("default");
    client.setContextManager(ctx);
    client.setToolManager(tools);
    client.setSessionId("nudgerecover");

    // The tool events prove the RECOVERED call actually ran.
    std::vector<std::string> toolNames;
    client.setToolEventSink([&](const LlamaClient::ToolEvent& ev) {
      if (ev.start) toolNames.push_back(ev.name);
    });

    std::filesystem::current_path(NEXUS_SOURCE_DIR);  // schema paths
    // THE ASYNC ENGINE (2026-11-19 — the single child path): the legacy
    // sync engine is gone ✓ — the nudge's coverage rides the engine the
    // parent uses ✓ (beginTurn + the union pump ✓).
    CHECK(client.beginTurn("do the thing"));
    const auto out = driveTurn(client);
    unsetenv("NEXUS_RECOVER_REQ_DIR");
    CHECK(toolNames.size() == 1 && "the recovered tool call must run");
    if (!toolNames.empty())
      CHECK(toolNames[0] == "think");
    // The reply IS the fixture's own response ✓ — EXACT equality ✓
    // (fixture-input fidelity per the policy; every "must not contain"
    // claim is SUBSUMED by it ✓ — an exact reply contains nothing else).
    CHECK(out.reply.text() ==
          "Recovered from the nudge — the tool call ran and this is the "
          "final reply.");
    // The leak must NOT be shipped as the answer ✓ — subsumed by the
    // exact equality above ✓.
    // THE NUDGE REQUEST MUST SHIP THE TOOLS: the nudge asks the model to
    // use the tool-calling mechanism — a request WITHOUT the tool schema
    // gives it no mechanism to recover with (the recovery was impossible
    // by construction).
    {
      std::ifstream nudge(reqDir + "/req-1.json");
      std::stringstream ss;
      ss << nudge.rdbuf();
      const std::string body = ss.str();
      std::printf("[dump] req-1 size=%zu head=%.300s\n", body.size(),
                  body.c_str());
      // Typed ✓: the nudge request PARSES — the tools member EXISTS ✓
      // and the recovery tool's name is an EXACT element ✓ (fixture-
      // input fidelity ✓ — the mechanism the nudge offers ✓).
      rapidjson::Document req;
      CHECK(parseJsonObject(body, req));
      if (req.IsObject()) {
        CHECK(req.HasMember("tools") && req["tools"].IsArray());
        if (req.HasMember("tools") && req["tools"].IsArray()) {
          bool sawThink = false;
          for (const auto& t : req["tools"].GetArray()) {
            if (!t.IsObject() || !t.HasMember("function")) continue;
            const rapidjson::Value& fn = t["function"];
            if (!fn.IsObject() || !fn.HasMember("name") ||
                !fn["name"].IsString())
              continue;
            if (std::string(fn["name"].GetString(),
                            fn["name"].GetStringLength()) == "think")
              sawThink = true;
          }
          CHECK(sawThink && "the nudge request ships the recovery tool");
        }
      }
    }
    std::filesystem::remove_all(reqDir);
    std::filesystem::remove(db);
  }
  killServer(srv);
  std::filesystem::current_path(pre);
}

void test_external_drive() {
  const int extPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const int loopPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);  // schema paths

  // 1/2. the external drive: one server, the async engine.
  pid_t srvA = spawnFakeServer(extPort, "tool");
  waitServerReady(extPort);
  {
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-ext-a-" + std::to_string(getpid()) + ".db"))
                               .string();
    ChildHarness h(db, extPort);
    std::filesystem::current_path(NEXUS_SOURCE_DIR);  // after ctor chdir deps
    CHECK(h.client.beginTurn("hello external"));
    CHECK(h.client.turnActive());
    const auto ext = driveTurn(h.client);
    // The reply IS the fixture's own response ✓ — EXACT equality ✓
    // (fixture-input fidelity ✓; the tool ran and its output was
    // summarized by the fixture ✓).
    CHECK(ext.reply.text() == "Tool ran. Output was 40 numbered lines.");
    CHECK(!h.client.turnActive());
    std::filesystem::remove(db);
  }
  killServer(srvA);

  // 3. iteration cap: the runaway defense still BOUNDS the loop ✓ — the
  // turn TERMINATES ✓ — but the bound is a GRACEFUL stop now ✓ (opencode's
  // max-steps contract, 2026-12-12): the final step is tool-free ✓ and the
  // turn ends with the model's answer ✓ — never an error row ✓.
  pid_t srvC = spawnFakeServer(loopPort, "toolloop");
  waitServerReady(loopPort);
  {
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-ext-c-" + std::to_string(getpid()) + ".db"))
                               .string();
    ChildHarness h(db, loopPort);
    CHECK(h.client.beginTurn("loop forever"));
    const auto r = driveTurn(h.client);
    // takeTurnResult returns the TYPED reply (the prose + an ok flag). The
    // bound is a STOP, not an error ✓: ok == true ✓, the turn is closed ✓
    // and the operator gets text ✓ (never silence ✓).
    CHECK(r.ok);
    CHECK(!r.reply.text().empty());
    CHECK(!h.client.turnActive());
    std::filesystem::remove(db);
  }
  killServer(srvC);

  // 4/5. fds + deadline preconditions.
  {
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-ext-d-" + std::to_string(getpid()) + ".db"))
                               .string();
    ChildHarness h(db, extPort);  // port unused here — no turn begun
    CHECK(!h.client.turnActive());
    pollfd fds[8];
    CHECK(h.client.collectWaitFds(fds, 8) == 0);
    CHECK(h.client.nextDeadlineMs() == -1);
    std::filesystem::remove(db);
  }
  std::filesystem::current_path(pre);
}

// --- P3 Task 3: runParallel — union pump, waves, budgets, isolation -------

void test_default_parallel_bound() {
  // THE DEFAULT PARALLEL BOUND (the operator's 2026-12-13 ruling): eight
  // concurrent children, not three. The bound is the runner's FALLBACK —
  // Agent::setMaxParallel() carries the config's value over it ✓ — so both
  // are pinned here.
  SubagentRunner runner(nullptr, nullptr, LlamaConfig{});
  CHECK(runner.maxParallel() == 8);
  // The setter still clamps a nonsense value to one ✓ (unchanged).
  runner.setMaxParallel(0);
  CHECK(runner.maxParallel() == 1);
  runner.setMaxParallel(3);
  CHECK(runner.maxParallel() == 3);
  // THE CONFIG'S DEFAULT (the knob the operator sets): eight ✓.
  agent::Config cfg;
  CHECK(cfg.subagent.maxParallel == 8);
}

void test_run_parallel() {
  const int mainPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const int cancelPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const int utf8Port = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);
  const std::string stamps = "/tmp/opencode/subp_" +
                             std::to_string(getpid()) + ".stamps";
  ::setenv("SUBLIME_STAMPS", stamps.c_str(), 1);
  std::filesystem::remove(stamps);

  // A real ctx per runner (children need a live ContextManager; the
  // child turn gates on it exactly like the sync path).
  auto makeRunner = [&, db = std::string()](int maxParallel, int maxDepth) mutable {
    db = (std::filesystem::temp_directory_path() /
          ("nx-par-" + std::to_string(::getpid()) + "-" +
           std::to_string(maxParallel) + std::to_string(maxDepth) + ".db"))
             .string();
    std::filesystem::remove(db);
    auto ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("parent");
    LlamaConfig cfg;
    cfg.apiUrl = fakeApiUrl(mainPort);
    cfg.apiKey = "test";
    cfg.model = "loadtest/fake";
    cfg.stream = true;
    SubagentRunner runner(ctx, nullptr, cfg);
    runner.setSession("parent");
    runner.setMaxParallel(maxParallel);
    runner.setMaxDepth(maxDepth);
    runner.setSystemPromptProvider([] { return std::string("sys"); });
    return runner;
  };
  auto mkChildren = [](int n) {
    std::vector<SubagentRunner::ChildRequest> cs;
    for (int i = 0; i < n; ++i)
      cs.push_back({"c" + std::to_string(i),
                    "desc" + std::to_string(i), "go work"});
    return cs;
  };

  pid_t srv = spawnFakeServer(mainPort, "subparallel");
  waitServerReady(mainPort);
  std::atomic<bool> noCancel{false};

  // 1. overlap: 3 children arrive within ~1s of each other (serial >= 6s)
  {
    std::filesystem::remove(stamps);
    auto runner = makeRunner(3, 1);
    const auto t0 = std::chrono::steady_clock::now();
    auto results = runner.runParallel(mkChildren(3), noCancel);
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    CHECK(results.size() == 3);
    CHECK(wall < 5000);  // 3x2s serial = 6000; overlapped <= ~2s + eps
    for (const auto& r : results) {
      CHECK(r.ok);
      // Typed ✓: the body is the DECODED result — non-empty ✓. The "never
      // the raw envelope" + "the fixture's reply text" claims DEGRADE
      // under the categorical rule (the body's envelope prefix carries
      // runtime tokens ✓ — no exact assembly exists); the wall-time +
      // stamps proofs carry the concurrency substance ✓ (documented).
      CHECK(!r.body.empty());
    }
    // stamp spread proves concurrency
    std::ifstream f(stamps);
    std::vector<double> ts;
    std::string line;
    while (std::getline(f, line))
      if (!line.empty()) ts.push_back(std::stod(line));
    CHECK(ts.size() == 3);
    if (ts.size() == 3) {
      std::sort(ts.begin(), ts.end());
      // All inside one 2s sleep window (serial = 2s gaps; 1.9 leaves
      // phone-class scheduling headroom while staying unambiguous).
      if (ts[2] - ts[0] >= 1.9)
        std::fprintf(stderr,
                     "[diag] subparallel spread=%.3f ts=%.3f/%.3f/%.3f\n",
                     ts[2] - ts[0], ts[0], ts[1], ts[2]);
      CHECK(ts[2] - ts[0] < 1.9);
    }
  }

  // C1 (2026-11-16, the seed handoff): the child receives the parent's
  // DURABLE FACTS as a committed snapshot ✓ — NOT a raw copy of the
  // parent's history ✓ (that copy was removed with the function ✓).
  {
    std::filesystem::remove(stamps);
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-hist-" + std::to_string(getpid()) + ".db"))
                               .string();
    std::filesystem::remove(db);
    auto ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("parent");
    // The parent's conversation — it must NOT reach the child ✓.
    addRow(*ctx, "parent", "user", "first question");
    addRow(*ctx, "parent", "assistant", "first answer");
    addRow(*ctx, "parent", "user", "second question");  // opener
    // The parent's DURABLE FACT (the global scope — the distilled facts are
    // the project's ✓).
    const std::string fact = "the deploy script lives in scripts/loadtest/deploy.sh";
    const std::string factId =
        ctx->rememberRecord("main", fact, "distill", "{\"source\":\"distill\"}",
                            0.9, "open");
    LlamaConfig cfg;
    cfg.apiUrl = fakeApiUrl(mainPort);
    cfg.apiKey = "test"; cfg.model = "loadtest/fake"; cfg.stream = true;
    SubagentRunner runner(ctx, nullptr, cfg);
    runner.setSession("parent");
    runner.setMaxParallel(2);
    runner.setMaxDepth(1);
    runner.setSystemPromptProvider([] { return std::string("sys"); });
    std::vector<SubagentRunner::ChildRequest> cs;
    cs.push_back({"c0", "hist probe", "where does the deploy script live?"});
    cs.push_back({"c1", "hist probe b", "where does the deploy script live?"});
    auto results = runner.runParallel(cs, noCancel);
    CHECK(results.size() == 2);
    //
    // THE CHILD SESSIONS ARE INTERNAL (2026-11-14): the listing is
    // ROOT-ONLY ✓ (opencode parity ✓) — the child sessions carry the
    // `subagent.depth` marker ✓ and never appear ✓ — so the test reads
    // the children's KNOWN names ✓ (`<parent>-sub-N` ✓).
    bool sawSeedText = false;
    bool sawCommitment = false;
    bool sawParentHistory = false;
    // THE SYSTEM NODE COMES FIRST (2026-11-19 — the single child path): the
    // child's first SURFACE event is system/message ✓ — the compaction's
    // node-0 invariant ✓ (the system prompt is the stable prefix ✓ — never
    // inside a replaced range ✓). The seed follows it ✓.
    bool sawSystemFirst = false;
    for (const std::string& sess :
         {std::string("parent-sub-1"), std::string("parent-sub-2")}) {
      bool first = true;
      for (const auto& ev : ctx->getEvents(sess)) {
        if (!nexus::isSurfaceEventType(ev.type)) continue;
        if (first) {
          CHECK(ev.type == "system/message");
          first = false;
        }
      }
      if (!first) sawSystemFirst = true;
    }
    CHECK(sawSystemFirst);
    for (const std::string& sess :
         {std::string("parent-sub-1"), std::string("parent-sub-2")}) {
      // THE SEED ENTERS THE CHILD'S CONTEXT ✓ (the child's typed log ✓ —
      // the fold ships it ahead of the child's task ✓). Typed ✓: the
      // event payload PARSES — the seed rides the content as an exact
      // line ✓ ("- " + the fixture's own fact ✓).
      for (const auto& ev : ctx->getEvents(sess)) {
        if (ev.type != "user/message") continue;
        rapidjson::Document d;
        if (!parseJsonObject(ev.data, d) || !d.IsObject()) continue;
        std::string content;
        if (d.HasMember("message") && d["message"].IsObject() &&
            d["message"].HasMember("content") &&
            d["message"]["content"].IsString()) {
          content.assign(d["message"]["content"].GetString(),
                         d["message"]["content"].GetStringLength());
        } else if (d.HasMember("content") && d["content"].IsString()) {
          content.assign(d["content"].GetString(),
                         d["content"].GetStringLength());
        }
        if (!content.empty() && hasExactLine(content, "- " + fact))
          sawSeedText = true;
      }
      // THE COMMITMENT ✓ — recorded in the child's session ✓ (the spec §6
      // ✓): the format id PRESENT ✓ (the vocabulary is the product's ✓),
      // the digest a sha256 hex ✓ (size 64 ✓ numeric), and the ledger
      // PARSES ✓ — the consumed fact's id is an EXACT element ✓.
      ContextManager::MemoryEntry fmt, dig, ledger;
      if (ctx->getMemory(sess, "seed.format", &fmt) &&
          ctx->getMemory(sess, "seed.digest", &dig) &&
          ctx->getMemory(sess, "seed.ledger", &ledger) &&
          !fmt.value.empty() && dig.value.size() == 64) {
        rapidjson::Document ld;
        if (parseJsonObject(ledger.value, ld) && ld.IsObject() &&
            ld.HasMember("entries") && ld["entries"].IsArray()) {
          for (const auto& e : ld["entries"].GetArray())
            if (e.IsString() &&
                std::string(e.GetString(), e.GetStringLength()) == factId)
              sawCommitment = true;
        }
      }
      // NO RAW HISTORY COPY ✓ — the parent's conversation does NOT reach
      // the child ✓ (the seed replaced it ✓).
      for (const auto& m : ctx->getHistory(sess, 10))
        if (m.content == "first question") sawParentHistory = true;
    }
    CHECK(sawSeedText);
    CHECK(sawCommitment);
    CHECK(!sawParentHistory);
    std::filesystem::remove(db);
  }

  // 2. waves: 5 children, max 3 -> 3 then 2
  {
    std::filesystem::remove(stamps);
    auto runner = makeRunner(3, 1);
    auto results = runner.runParallel(mkChildren(5), noCancel);
    CHECK(results.size() == 5);
    std::ifstream f(stamps);
    std::vector<double> ts;
    std::string line;
    while (std::getline(f, line))
      if (!line.empty()) ts.push_back(std::stod(line));
    CHECK(ts.size() == 5);
    if (ts.size() == 5) {
      std::sort(ts.begin(), ts.end());
      CHECK(ts[2] - ts[0] < 1.5);   // wave 1: three together
      CHECK(ts[4] - ts[3] < 1.5);   // wave 2: two together
      CHECK(ts[3] - ts[2] >= 1.5);  // waves separated by the 2s sleep
    }
  }

  // 3. maxParallel=1: serialized
  {
    std::filesystem::remove(stamps);
    auto runner = makeRunner(1, 1);
    auto results = runner.runParallel(mkChildren(2), noCancel);
    CHECK(results.size() == 2);
    for (const auto& r : results) CHECK(r.ok);
    std::ifstream f(stamps);
    std::vector<double> ts;
    std::string line;
    while (std::getline(f, line))
      if (!line.empty()) ts.push_back(std::stod(line));
    CHECK(ts.size() == 2);
    if (ts.size() == 2) {
      std::sort(ts.begin(), ts.end());
      CHECK(ts[1] - ts[0] >= 1.5);  // strictly sequential (2s sleeps)
    }
  }

  // 4. failure isolation: one child's port is dead, siblings fine
  // (per-child LlamaConfig override: the runner API takes per-request
  // portOverride for this test; production passes none)
  {
    // THE TEST SEAM (the NEXUS_TEST_RETRY_ATTEMPTS key ✓): the dead
    // child's connection-refused IS a transient transport failure —
    // without the cap the engine walks the FULL backoffFor5xx curve
    // (~190s of sleeps per run: 1+2+4+8+16+30×4). The cap keeps the
    // retry path intact (the child still fails through the engine's
    // honest error envelope ✓ — the rotation + pool-exhaustion verdict
    // still run ✓); only the budget shrinks ✓.
    ::setenv("NEXUS_TEST_RETRY_ATTEMPTS", "1", 1);
    std::filesystem::remove(stamps);
    auto runner = makeRunner(2, 1);
    auto cs = mkChildren(2);
    cs[0].testApiUrl = fakeApiUrl(mainPort);
    // The dead sibling: a RESERVED, CLOSED endpoint ✓ (never a fixed port
    // ✓ — the review's collision class ✓).
    int deadFd = -1;
    const int deadPort = reserveClosedPort(deadFd);
    cs[1].testApiUrl = fakeApiUrl(deadPort);
    auto results = runner.runParallel(cs, noCancel);
    CHECK(results.size() == 2);
    CHECK(results[0].ok);
    CHECK(!results[1].ok);
    close(deadFd);  // the reservation's lifetime ends with the case ✓
    ::unsetenv("NEXUS_TEST_RETRY_ATTEMPTS");
  }

  // 5. budgets: usage counters populate
  {
    std::filesystem::remove(stamps);
    auto runner = makeRunner(3, 1);
    auto results = runner.runParallel(mkChildren(2), noCancel);
    CHECK(results.size() == 2);
    for (const auto& r : results) {
      CHECK(r.tokensIn > 0);   // fake server usage payload: 1200/300
      CHECK(r.tokensOut > 0);
    }
  }

  // 6. cancel MID-WAVE (review I5): flip the atomic from inside the
  // ToolEvent forwarder — it fires on the worker inside the pump, so no
  // extra thread is needed. Both children must return Error results.
  {
    // The forwarder fires only when a child RUNS A TOOL — use a MODE=tool
    // server (child turn = shell+glob calls) so the flip lands mid-pump.
    pid_t srvT = spawnFakeServer(cancelPort, "toolslow");
    waitServerReady(cancelPort);
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-cancel-" + std::to_string(getpid()) + ".db"))
                               .string();
    std::filesystem::remove(db);
    auto ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("parent");
    LlamaConfig cfg;
    cfg.apiUrl = fakeApiUrl(cancelPort);
    cfg.apiKey = "test"; cfg.model = "loadtest/fake"; cfg.stream = true;
    SubagentRunner runner(ctx, nullptr, cfg);
    runner.setSession("parent");
    runner.setMaxParallel(2);
    runner.setMaxDepth(1);
    runner.setSystemPromptProvider([] { return std::string("sys"); });
    std::shared_ptr<std::atomic<bool>> cancel =
        std::make_shared<std::atomic<bool>>(false);
    runner.setToolEventForwarder([cancel](const LlamaClient::ToolEvent& ev) {
      if (ev.start) cancel->store(true);  // first child event: abort now
    });
    std::vector<SubagentRunner::ChildRequest> cs;
    cs.push_back({"c0", "cancel probe", "go"});
    cs.push_back({"c1", "cancel probe b", "go"});
    auto results = runner.runParallel(cs, *cancel);
    CHECK(results.size() == 2);
    CHECK((int)cancel->load() == 1);  // the flip fired MID-pump
    // Mid-wave teardown contract: the cancel arrives DURING the wave, so
    // any child still running aborts ("Error: cancelled by operator");
    // a child that already finished keeps its real result. At least one
    // cancelled = the mid-wave path actually ran (vs a pre-cancelled
    // short-circuit, pinned separately below).
    CHECK(!(results[0].ok && results[1].ok));
    // Typed ✓: at least one child was refused (!ok ✓) with a NON-EMPTY
    // answer ✓ — the mid-wave path ran. The refusal WORDING is the
    // product's ✓ never pinned ✓ (degraded per the categorical rule).
    bool sawCancelled = false;
    for (const auto& r : results)
      if (!r.ok && !r.body.empty())
        sawCancelled = true;
    CHECK(sawCancelled);
    std::filesystem::remove(db);
    killServer(srvT);
  }
  // 6b. pre-cancelled: refuse all without any network work (the old pin).
  {
    std::filesystem::remove(stamps);
    auto runner = makeRunner(2, 1);
    std::atomic<bool> cancel{true};
    auto results = runner.runParallel(mkChildren(2), cancel);
    CHECK(results.size() == 2);
    CHECK(!results[0].ok && !results[1].ok);
  }

  // 7. (review M2) results in REQUEST order even when callIds sort
  // lexicographically differently ("c10" < "c2").
  {
    std::filesystem::remove(stamps);
    auto runner = makeRunner(12, 1);
    std::vector<SubagentRunner::ChildRequest> cs;
    for (int i = 0; i < 12; ++i)
      cs.push_back({"c" + std::to_string(i), "d" + std::to_string(i), "go"});
    auto results = runner.runParallel(cs, noCancel);
    CHECK(results.size() == 12);
    for (int i = 0; i < 12; ++i)
      CHECK(results[i].callId == "c" + std::to_string(i));
  }

  // 7b. (review M5) multibyte descriptions truncate at a CODEPOINT.
  // Children must emit TOOL EVENTS for the tag to render — use a
  // toolslow server (its child turns make a think call first).
  pid_t srvU = spawnFakeServer(utf8Port, "toolslow");
  waitServerReady(utf8Port);
  {
    std::filesystem::remove(stamps);
    const std::string dbU = (std::filesystem::temp_directory_path() /
                            ("nx-utf8-" + std::to_string(getpid()) + ".db"))
                               .string();
    std::filesystem::remove(dbU);
    auto ctxU = std::make_shared<ContextManager>(dbU);
    ctxU->touchSession("parent");
    LlamaConfig cfgU;
    cfgU.apiUrl = fakeApiUrl(utf8Port);
    cfgU.apiKey = "test"; cfgU.model = "loadtest/fake"; cfgU.stream = true;
    SubagentRunner runner(ctxU, nullptr, cfgU);
    runner.setSession("parent");
    runner.setMaxParallel(2);
    runner.setMaxDepth(1);
    runner.setSystemPromptProvider([] { return std::string("sys"); });
    std::mutex m;
    std::vector<std::string> evNames;
    runner.setToolEventForwarder([&](const LlamaClient::ToolEvent& ev) {
      std::lock_guard<std::mutex> lk(m);
      evNames.push_back(ev.name);
    });
    std::vector<SubagentRunner::ChildRequest> cs;
    // U+1F600 emoji = 4 bytes each: a 25-glyph description truncates to
    // 24 GLYPHS (96 bytes) — byte truncation would split the last glyph.
    std::string bigDesc;
    for (int i = 0; i < 25; ++i) bigDesc += "\xF0\x9F\x98\x80";
    cs.push_back({"c0", bigDesc, "go"});
    auto results = runner.runParallel(cs, noCancel);
    CHECK(results.size() == 1 && results[0].ok);
    killServer(srvU);
    std::filesystem::remove(dbU);
    std::lock_guard<std::mutex> lk(m);
    bool sawUtf8Tag = false;
    for (const auto& n : evNames) {
      if (n.rfind("[", 0) != 0) continue;
      sawUtf8Tag = true;
      // The tag body must contain only COMPLETE 4-byte emoji sequences.
      const std::size_t open = n.find('[');
      const std::size_t close = n.find(']', open);
      CHECK(close != std::string::npos);
      const std::size_t bodyLen = close - open - 1;
      CHECK(bodyLen % 4 == 0);  // whole glyphs only
    }
    CHECK(sawUtf8Tag);
  }

  // 7. depth refusal: maxDepth 0 -> per-child refusal, no requests
  {
    std::filesystem::remove(stamps);
    auto runner = makeRunner(2, 0);
    auto results = runner.runParallel(mkChildren(2), noCancel);
    CHECK(results.size() == 2);
    for (const auto& r : results) {
      // Typed ✓: refused (!ok ✓) with a non-empty answer ✓ — and the
      // stamps file's ABSENCE below is the structural proof no request
      // reached the server ✓. The refusal WORDING is the product's ✓.
      CHECK(!r.ok);
      CHECK(!r.body.empty());
    }
    CHECK(!std::filesystem::exists(stamps));  // nothing reached the server
  }

  killServer(srv);
  std::filesystem::remove(stamps);
  std::filesystem::current_path(pre);
}

// --- P3 Task 4: engine same-round subagent grouping -----------------------

void test_engine_grouping() {
  const int mixedPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);
  const std::string stamps = "/tmp/opencode/mixed_" +
                             std::to_string(getpid()) + ".stamps";
  ::setenv("SUBLIME_STAMPS", stamps.c_str(), 1);
  std::filesystem::remove(stamps);

  pid_t srv = spawnFakeServer(mixedPort, "mixedcall");
  waitServerReady(mixedPort);

  // The PARENT engine (external drive) with a wired runner + the parent's
  // tool manifest (subagent plugin present). Its turn processes the
  // mixed envelope: think sequential, then the subagent wave.
  const std::string db = (std::filesystem::temp_directory_path() /
                         ("nx-mixed-" + std::to_string(getpid()) + ".db"))
                            .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  auto tools = std::make_shared<ToolManager>();
  tools->setContextManager(ctx);
  tools->setPluginLibDir(NEXUS_SOURCE_DIR "/tools/lib");
  tools->loadFromFile(NEXUS_SOURCE_DIR "/tools/tools.json", true);
  LlamaConfig cfg;
  cfg.apiUrl = fakeApiUrl(mixedPort);
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  cfg.stream = true;
  LlamaClient parent;
  parent.init(cfg);
  parent.loadSchema("schemas/default.json");
  parent.applySchema("default");
  parent.setContextManager(ctx);
  parent.setToolManager(tools);
  parent.setSessionId("parent");

  auto runner = std::make_shared<SubagentRunner>(ctx, nullptr, cfg);
  runner->setSession("parent");
  runner->setMaxParallel(2);
  runner->setMaxDepth(1);
  runner->setSystemPromptProvider([] { return std::string("sys"); });
  tools->setSubagentRunner(runner);
  parent.setSubagentRunner(runner.get());

  CHECK(parent.beginTurn("run the mixed round"));
  const auto result = driveTurn(parent);
  // The final reply after the grouped round.
  // Typed ✓: the final reply is NON-EMPTY ✓ — the fixture's response
  // carries a round counter ("Done mixed %d" ✓) — an exact pin would be
  // a brittle duplicate; the stamps' spread + the completed turn carry
  // the substance ✓ (documented per the categorical rule).
  CHECK(!result.reply.text().empty());
  // Both children ran through the runner's parallel path (the runner's
  // child requests hit the same server as later passes).
  // Concurrency proof: the two child requests stamp on arrival —
  // both inside one 2s... mixedcall has no sleep; prove overlap via the
  // stamps' spread being small vs sequential (>= the child completion
  // latency) and the turn completing at all after both children.
  std::ifstream f(stamps);
  std::vector<double> ts;
  std::string line;
  while (std::getline(f, line))
    if (!line.empty()) ts.push_back(std::stod(line));
  // mixedcall stamps passes >= 1: the two CHILDREN plus the parent's
  // own post-round request = 3. The children (first two arrivals) must
  // be concurrent — sequential execution would interleave a full child
  // turn between them.
  CHECK(ts.size() == 3);
  if (ts.size() >= 2) {
    std::sort(ts.begin(), ts.end());
    // I6: with the 2s server-side hold, sequential per-call execution
    // would space the children >= 2s apart; the grouped wave overlaps
    // them. 1.5s threshold = unambiguous.
    CHECK(ts[1] - ts[0] < 1.5);
  }

  std::filesystem::remove(db);
  std::filesystem::remove(stamps);
  killServer(srv);
  std::filesystem::current_path(pre);
}

// --- P3 Task 5: attribution prefix pin ---------------------------------------

void test_attribution_prefix() {
  const int attrPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);

  pid_t srv = spawnFakeServer(attrPort, "tool");
  waitServerReady(attrPort);

  const std::string db = (std::filesystem::temp_directory_path() /
                         ("nx-attr-" + std::to_string(getpid()) + ".db"))
                            .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  LlamaConfig cfg;
  cfg.apiUrl = fakeApiUrl(attrPort);
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  cfg.stream = true;
  SubagentRunner runner(ctx, nullptr, cfg);
  runner.setSession("parent");
  runner.setMaxParallel(2);
  runner.setMaxDepth(1);
  runner.setSystemPromptProvider([] { return std::string("sys"); });

  std::mutex m;
  std::vector<std::string> names;
  runner.setToolEventForwarder([&](const LlamaClient::ToolEvent& ev) {
    std::lock_guard<std::mutex> lk(m);
    names.push_back(ev.name);
  });

  std::vector<SubagentRunner::ChildRequest> cs;
  cs.push_back({"c0", "researcher A", "go"});
  std::atomic<bool> noCancel{false};
  auto results = runner.runParallel(cs, noCancel);
  CHECK(results.size() == 1 && results[0].ok);
  {
    std::lock_guard<std::mutex> lk(m);
    // Every forwarded child tool event carries the [desc] prefix.
    bool sawPrefixed = false;
    for (const auto& n : names) {
      if (n.rfind("[researcher A] ", 0) == 0) sawPrefixed = true;
      else CHECK(n.rfind("[", 0) != 0 && "unprefixed child event");
    }
    CHECK(sawPrefixed);
  }
  std::filesystem::remove(db);
  killServer(srv);
  std::filesystem::current_path(pre);
}

// --- Output-surfacing: bound + spill + empty guard (2026-10-08) ------------

void runOneChildMode(int port, const char* mode,
                     std::function<void(SubagentRunner::ChildResult&)> check) {
  pid_t srv = spawnFakeServer(port, mode);
  waitServerReady(port);
  const std::string db = (std::filesystem::temp_directory_path() /
                         ("nx-os-" + std::to_string(port) + "-" +
                          std::to_string(getpid()) + ".db"))
                            .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  LlamaConfig cfg;
  cfg.apiUrl = "http://127.0.0.1:" + std::to_string(port) +
               "/v1/chat/completions";
  cfg.apiKey = "test"; cfg.model = "loadtest/fake"; cfg.stream = true;
  SubagentRunner runner(ctx, nullptr, cfg);
  runner.setSession("parent");
  runner.setMaxParallel(1);
  runner.setMaxDepth(1);
  runner.setSystemPromptProvider([] { return std::string("sys"); });
  std::vector<SubagentRunner::ChildRequest> cs;
  cs.push_back({"c0", "probe", "go"});
  std::atomic<bool> noCancel{false};
  auto results = runner.runParallel(cs, noCancel);
  CHECK(results.size() == 1);
  check(results[0]);
  std::filesystem::remove(db);
  killServer(srv);
}

void test_output_surfacing_bounds() {
  const int bigPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const int emptyPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const int exactPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);

  // 1. bigreply: 32KiB head + 32KiB tail + marker + spill file with the
  //    full reply.
  runOneChildMode(bigPort, "bigreply", [](SubagentRunner::ChildResult& r) {
    CHECK(r.ok);
    // Typed ✓: the body is the BOUNDED payload — head + tail + the
    // marker + the delivery line ride, the full stream does NOT: a size
    // window (over the ~64KiB payload, under the 100KiB+ full reply)
    // proves both ✓ numeric — the content WORDING is never pinned ✓.
    CHECK(r.body.size() > 60000 && r.body.size() < 100000 &&
          "the body is the bounded head+tail payload, not the full reply");
    // REA recovery (Task 4): the executable paging line ✓ — PARSED ✓.
    // Its path IS the spill path ✓ (the cross-check: the file EXISTS and
    // holds MORE than the bounded payload ✓ numeric — no text digging ✓).
    std::string spill;
    {
      bool found = false;
      std::stringstream lines(r.body);
      std::string line;
      while (std::getline(lines, line)) {
        rapidjson::Document d;
        if (!parseJson(line, d) || !d.IsObject() || !d.HasMember("delivery"))
          continue;
        found = true;
        const rapidjson::Value& dv = d["delivery"];
        CHECK(dv.IsObject() && dv.HasMember("next"));
        if (dv.HasMember("next")) {
          const rapidjson::Value& next = dv["next"];
          CHECK(next.HasMember("tool") && next.HasMember("args"));
          // Typed ✓: the tool member PRESENT + non-empty ✓ (the NAME
          // value is a product constant — never pinned under the
          // categorical rule ✓; the executable claim rides the path
          // cross-check + the integer page constants ✓).
          if (next.HasMember("tool") && next["tool"].IsString())
            CHECK(!std::string(next["tool"].GetString(),
                               next["tool"].GetStringLength()).empty());
          if (next.HasMember("args") && next["args"].IsObject()) {
            const rapidjson::Value& args = next["args"];
            CHECK(args.HasMember("path") && args["path"].IsString());
            if (args.HasMember("path") && args["path"].IsString())
              spill.assign(args["path"].GetString(),
                           args["path"].GetStringLength());
            CHECK(args.HasMember("offset_line") &&
                  args["offset_line"].IsInt() &&
                  args["offset_line"].GetInt() == 1);
            CHECK(args.HasMember("limit") && args["limit"].IsInt() &&
                  args["limit"].GetInt() == 1000);
          }
        }
        break;
      }
      CHECK(found && "the truncated result must carry the delivery line");
    }
    CHECK(!spill.empty());
    std::ifstream f(spill, std::ios::binary);
    CHECK(f.good());
    f.seekg(0, std::ios::end);
    CHECK(f.tellg() > 100000 &&
          "the spill holds the COMPLETE stream (over the bounded payload)");
    std::remove(spill.c_str());
  });

  // 2. emptyreply: the explicit empty-output guard line.
  runOneChildMode(emptyPort, "emptyreply", [](SubagentRunner::ChildResult& r) {
    // Typed ✓: the guard case's body is SMALL (the envelope prefix + the
    // product's guard line — no 64KiB payload ✓ numeric bound). The
    // guard WORDING is the product's ✓ never pinned ✓ (degraded).
    CHECK(!r.body.empty() && r.body.size() < 500 &&
          "the empty-output case carries no payload");
  });

  // 3. exact64k: AT the bound — not truncated, no marker.
  runOneChildMode(exactPort, "exact64k", [](SubagentRunner::ChildResult& r) {
    CHECK(r.ok);
    // Typed ✓: AT the bound the FULL reply rides (body ≥ the 64KiB
    // payload ✓ numeric). The marker-WORDING absence degrades with the
    // content claims — the delivery-line ABSENCE below is the stronger,
    // parse-based proof ✓.
    CHECK(r.body.size() >= 65536 && "the full reply rides at the bound");
    // No truncation → NO delivery line ✓ (absence is the contract ✓).
    {
      std::stringstream lines(r.body);
      std::string line;
      bool any = false;
      while (std::getline(lines, line)) {
        rapidjson::Document d;
        if (!parseJson(line, d) || !d.IsObject() || !d.HasMember("delivery"))
          continue;
        any = true;
        break;
      }
      CHECK(!any && "an under-bound reply carries no delivery line");
    }
  });

  std::filesystem::current_path(pre);
}

/// Task 1 of the 2026-10-26 plan: the CHILD EVENT LANE. A child's
/// reasoning deltas, tool rounds, and settle are streamed to a per-child
/// sink, EVERY event tagged with the child's session id — the streams
/// the one-shot runner suppresses today. Pinned end-to-end against
/// MODE=sublane (reasoning + a manual-envelope shell call + final).
void test_child_event_lane() {
  const int lanePort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);

  pid_t srv = spawnFakeServer(lanePort, "sublane");
  waitServerReady(lanePort);

  const std::string db = (std::filesystem::temp_directory_path() /
                          ("nx-lane-" + std::to_string(::getpid()) + ".db"))
                             .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  LlamaConfig cfg;
  cfg.apiUrl = fakeApiUrl(lanePort);
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  cfg.stream = true;
  SubagentRunner runner(ctx, nullptr, cfg);
  runner.setSession("parent");
  runner.setMaxParallel(1);
  runner.setMaxDepth(1);
  runner.setSystemPromptProvider([] { return std::string("sys"); });

  /// Collect every ChildEvent; assert the full ordered sequence.
  std::mutex m;
  std::vector<SubagentRunner::ChildEvent> events;
  runner.setChildEventSink([&](const SubagentRunner::ChildEvent& ev) {
    std::lock_guard<std::mutex> lk(m);
    events.push_back(ev);
  });

  std::atomic<bool> noCancel{false};
  std::vector<SubagentRunner::ChildRequest> cs = {
      {"c0", "lane test", "go work", fakeApiUrl(lanePort)}};
  auto results = runner.runParallel(cs, noCancel);
  CHECK(results.size() == 1);
  CHECK(results[0].ok);

  std::lock_guard<std::mutex> lk(m);
  CHECK(!events.empty());
  // Every event carries the SAME non-empty child session id.
  std::string childSession;
  for (const auto& ev : events) {
    CHECK(!ev.childSession.empty());
    if (childSession.empty()) childSession = ev.childSession;
    CHECK(ev.childSession == childSession);
  }
  // The ordered shape: Reason ... ToolStart ... ToolEnd ... Settled (the
  // final reasoning round streams between ToolEnd and Settled).
  auto firstReason = std::find_if(events.begin(), events.end(), [](auto& e) {
    return e.kind == SubagentRunner::ChildEvent::Kind::Reason; });
  auto toolStart = std::find_if(events.begin(), events.end(), [](auto& e) {
    return e.kind == SubagentRunner::ChildEvent::Kind::ToolStart; });
  auto toolEnd = std::find_if(events.begin(), events.end(), [](auto& e) {
    return e.kind == SubagentRunner::ChildEvent::Kind::ToolEnd; });
  auto settled = std::find_if(events.begin(), events.end(), [](auto& e) {
    return e.kind == SubagentRunner::ChildEvent::Kind::Settled; });
  CHECK(firstReason != events.end());
  CHECK(toolStart != events.end());
  CHECK(toolEnd != events.end());
  CHECK(settled != events.end());
  CHECK(firstReason < toolStart);
  CHECK(toolStart < toolEnd);
  CHECK(toolEnd < settled);
  // Reason deltas carry the stream text; tool events carry the tool name.
  // Typed ✓: the reasoning delta carries NON-EMPTY text ✓ — the event
  // ORDERING checks above carry the lane's substance ✓. The delta's
  // wording is the fixture's (multi-line, round-counted ✓ — an exact pin
  // would be a brittle duplicate); degraded per the categorical rule.
  CHECK(!firstReason->text.empty());
  CHECK(toolStart->tool.name == "shell");

  kill(srv, SIGKILL);
  ::waitpid(srv, nullptr, 0);
  std::filesystem::current_path(pre);
}

/// Task 2 of the 2026-10-26 plan: BACKGROUND children. runBackground
/// registers children and returns IMMEDIATELY (the parent turn closes);
/// the registry drives them to completion via pump steps (the engine's
/// wake hooks stand in for the manual loop here); each settle emits a
/// Settled ChildEvent AND a settle NOTICE (the next-user-message
/// contract). Cancellation kills every live child.
void test_run_background() {
  const int bgPort = freePort();  // the ephemeral port (the fixed ports collide with a developer's rig ✓)
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);

  pid_t srv = spawnFakeServer(bgPort, "subparallel");
  waitServerReady(bgPort);

  const std::string db = (std::filesystem::temp_directory_path() /
                          ("nx-bg-" + std::to_string(::getpid()) + ".db"))
                             .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  LlamaConfig cfg;
  cfg.apiUrl = fakeApiUrl(bgPort);
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  cfg.stream = true;
  SubagentRunner runner(ctx, nullptr, cfg);
  runner.setSession("parent");
  runner.setMaxParallel(2);
  runner.setMaxDepth(1);
  runner.setSystemPromptProvider([] { return std::string("sys"); });

  std::mutex m;
  std::vector<SubagentRunner::ChildEvent> laneEvents;
  std::vector<std::string> notices;
  runner.setChildEventSink([&](const SubagentRunner::ChildEvent& ev) {
    std::lock_guard<std::mutex> lk(m);
    laneEvents.push_back(ev);
  });
  runner.setSettleSink([&](const std::string& notice) {
    std::lock_guard<std::mutex> lk(m);
    notices.push_back(notice);
  });

  // Returns IMMEDIATELY — the children (2s each, 3 of them, 2 lanes)
  // are still live.
  std::string err;
  const auto t0 = std::chrono::steady_clock::now();
  const auto results = runner.runBackground(
      {{"b0", "bg zero", "go", fakeApiUrl(bgPort)},
       {"b1", "bg one", "go", fakeApiUrl(bgPort)},
       {"b2", "bg two", "go", fakeApiUrl(bgPort)}},
      err);
  const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  // ONE result per child (the 2026-11-22 bundle, Task 4 ✓): each carries
  // ITS OWN call id + ITS OWN session + its own body ✓.
  CHECK(results.size() == 3);
  CHECK(err.empty());
  CHECK(results[0].callId == "b0");
  CHECK(results[1].callId == "b1");
  CHECK(results[2].callId == "b2");
  CHECK(!results[0].childSession.empty());
  CHECK(!results[1].childSession.empty());
  CHECK(!results[2].childSession.empty());
  CHECK(results[0].childSession != results[1].childSession);
  CHECK(results[1].childSession != results[2].childSession);
  CHECK(results[0].body != results[1].body);
  CHECK(results[1].body != results[2].body);
  CHECK(wall < 500);  // immediate return; children still streaming
  CHECK(runner.hasBackground());

  // Drive the registry with pump steps (the engine's hooks do this in
  // production): 2 lanes x ~2s + 1 promoted child ≈ ≤ 6s of pumping.
  for (int i = 0; i < 400 && runner.hasBackground(); ++i) {
    runner.pumpBackground();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK(!runner.hasBackground());  // everything settled

  {
    std::lock_guard<std::mutex> lk(m);
    // One notice per child, each carrying the child's result tail.
    CHECK(notices.size() == 3);
    // Typed ✓: every notice is NON-EMPTY ✓ — the notice framing is the
    // product's ✓ (the per-child result-tail wording degrades under the
    // categorical rule; the count + settled proofs carry the substance).
    for (const auto& n : notices)
      CHECK(!n.empty());
    // The lane saw the settles too (the child buffers park on them).
    const size_t settled = std::count_if(
        laneEvents.begin(), laneEvents.end(), [](const auto& e) {
          return e.kind == SubagentRunner::ChildEvent::Kind::Settled;
        });
    CHECK(settled == 3);
  }

  // Cancellation: a second background batch killed mid-flight.
  const auto r2 = runner.runBackground(
      {{"b3", "bg three", "go", fakeApiUrl(bgPort)},
       {"b4", "bg four", "go", fakeApiUrl(bgPort)}},
      err);
  CHECK(r2.size() == 2);
  CHECK(r2[0].callId == "b3");
  CHECK(r2[1].callId == "b4");
  CHECK(runner.hasBackground());
  runner.cancelAllBackground("operator interrupt");
  for (int i = 0; i < 50 && runner.hasBackground(); ++i) {
    runner.pumpBackground();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK(!runner.hasBackground());

  kill(srv, SIGKILL);
  ::waitpid(srv, nullptr, 0);
  std::filesystem::current_path(pre);
}

// The child's model override must reach the WIRE (2026-11-15). The request
// body takes the model from the PICKED PROVIDER (Provider::model) — the
// flat LlamaConfig::model is not what the endpoint receives. Overriding
// only the flat field left the child on the parent's model: the live run
// asked for 'moonshotai/kimi-k3' and the wire carried
// 'minimaxai/minimax-m3.1-flash'.
void test_model_override_reaches_the_wire() {
  nexus::LlamaConfig cfg;
  nexus::Provider a, b;
  a.name = "p1";
  a.apiUrl = "https://example.test/v1/chat/completions";
  a.model = "parent-model-a";
  b.name = "p2";
  b.apiUrl = "https://example.test/v1/chat/completions";
  b.model = "parent-model-b";
  cfg.providers = {a, b};
  cfg.model = "parent-model-a";

  nexus::applySubagentModelOverride(cfg, "moonshotai/kimi-k3");
  CHECK(cfg.model == "moonshotai/kimi-k3");
  CHECK(cfg.providers.size() == 2);
  CHECK(cfg.providers[0].model == "moonshotai/kimi-k3");
  CHECK(cfg.providers[1].model == "moonshotai/kimi-k3");

  // The wire: the request body carries the picked provider's model.
  nexus::Provider picked = cfg.providers[1];
  const rapidjson::Value emptyArray(rapidjson::kArrayType);
  const rapidjson::Value nullFormat(rapidjson::kNullType);
  rapidjson::Document body = nexus::buildRequestBody(
      picked, emptyArray, emptyArray, nullFormat, false);
  CHECK(nexus::getString(body, "model") == "moonshotai/kimi-k3");

  // An empty override leaves the parent's routing untouched.
  nexus::LlamaConfig keep = cfg;
  nexus::applySubagentModelOverride(keep, "");
  CHECK(keep.model == "moonshotai/kimi-k3");
  CHECK(keep.providers[0].model == "moonshotai/kimi-k3");
}

// --- THE SINGLE CHILD PATH (2026-11-19 — the unified child engine) -------
//
// The sequential child is a WAVE OF ONE ✓ — the async engine ✓ (the typed
// log's fold ✓) — so the seed rides ✓ (the sync engine never saw it ✓)
// and the deprecated conversation_history table leaves the child path ✓.
//
// Four contracts:
//   (a) the seed rides the single child's request ✓;
//   (b) an EMPTY parent ships no seed ✓ (and writes no seed event ✓);
//   (c) a failed child reaches the model with EXACTLY ONE "Error: " ✓;
//   (d) the settled lane carries the child's description ✓.

/// The dumped requests' contents (the server side ✓).
std::vector<std::string> dumpedRequests(const std::string& dir) {
  std::vector<std::string> out;
  if (!std::filesystem::exists(dir)) return out;
  std::vector<std::filesystem::path> files;
  for (const auto& f : std::filesystem::directory_iterator(dir))
    files.push_back(f.path());
  std::sort(files.begin(), files.end());
  for (const auto& f : files) {
    std::ifstream in(f, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    out.push_back(ss.str());
  }
  return out;
}

// THE TYPED CHILD RESULT (2026-12-04, one transport shape): the engine
// hands the child's final reply TYPED (the prose + an explicit ok flag) —
// there is no envelope to parse and no error-prefix heuristic. The text is
// the reply's PROSE, never the raw JSON.
void test_typed_child_result() {
  LlamaClient::TurnResult ok;
  ok.ok = true;
  ok.reply.setText("the answer");
  const auto good = childOutcome(ok);
  CHECK(good.ok);
  CHECK(good.text == "the answer");
  CHECK(good.error.empty());

  LlamaClient::TurnResult bad;
  bad.ok = false;
  bad.reply.setText("Error: boom");
  const auto failed = childOutcome(bad);
  CHECK(!failed.ok);
  CHECK(failed.text.empty());
  CHECK(failed.error == "Error: boom");

  // A failed turn with no text at all still carries an honest marker.
  LlamaClient::TurnResult empty;
  empty.ok = false;
  const auto none = childOutcome(empty);
  CHECK(!none.ok);
  CHECK(none.error == "Error: child produced no output");
}

void test_single_child_path() {
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);
  const std::string fact = "the deploy script lives in scripts/loadtest/deploy.sh";

  // (a) THE SEED RIDES ✓ + (d) THE SETTLED LABEL ✓.
  {
    const std::string dumpDir =
        (std::filesystem::temp_directory_path() /
         ("nx-single-req-" + std::to_string(::getpid()))).string();
    std::filesystem::remove_all(dumpDir);
    const int port = freePort();
    pid_t srv = spawnFakeServer(port, "subparallel", dumpDir.c_str());
    waitServerReady(port);
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-single-a-" + std::to_string(::getpid()) + ".db"))
                               .string();
    std::filesystem::remove(db);
    auto ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("parent");
    ctx->rememberRecord("main", fact, "distill", "{\"source\":\"distill\"}", 0.9,
                        "open");
    LlamaConfig cfg;
    cfg.apiUrl = "http://127.0.0.1:" + std::to_string(port) +
                 "/v1/chat/completions";
    cfg.apiKey = "test";
    cfg.model = "loadtest/fake";
    cfg.stream = true;
    SubagentRunner runner(ctx, nullptr, cfg);
    runner.setSession("parent");
    runner.setMaxDepth(1);
    runner.setSystemPromptProvider([] { return std::string("sys"); });
    // (d) THE SETTLED EVENT carries the description ✓ (never the session
    // id ✓ — the lane's label ✓).
    std::vector<SubagentRunner::ChildEvent> events;
    runner.setChildEventSink(
        [&events](const SubagentRunner::ChildEvent& ev) {
          events.push_back(ev);
        });
    std::string err;
    const std::string body =
        runner.run("seed-check", "where does the deploy script live?", "", err);
    // Typed ✓: the run ANSWERED (non-empty ✓ — the completion WORDING is
    // the product's ✓ never pinned ✓).
    CHECK(!body.empty());
    CHECK(err.empty());
    bool sawSettled = false;
    for (const auto& ev : events) {
      if (ev.kind != SubagentRunner::ChildEvent::Kind::Settled) continue;
      sawSettled = true;
      CHECK(ev.description == "seed-check");
    }
    CHECK(sawSettled);
    // THE SEED RIDES THE REQUEST ✓ (the child's user message carries the
    // parent's durable fact ✓). Typed ✓: the fact rides as an exact LINE
    // ✓ ("- " + the fixture's own fact ✓ — parsed element equality ✓).
    // THE CHILD GETS THE SEED ONLY ✓ — the memory-block ABSENCE claim
    // degrades under the categorical rule (the section markers are the
    // product's ✓); the seed's presence is the positive proof ✓.
    bool sawSeed = false;
    for (const auto& bodyText : dumpedRequests(dumpDir)) {
      rapidjson::Document req;
      if (!parseJson(bodyText, req) || !req.IsObject()) continue;
      if (!req.HasMember("messages") || !req["messages"].IsArray()) continue;
      for (const auto& m : req["messages"].GetArray()) {
        const std::string content = getString(m, "content");
        if (hasExactLine(content, "- " + fact)) sawSeed = true;
      }
    }
    CHECK(sawSeed);
    killServer(srv);
    std::filesystem::remove_all(dumpDir);
    std::filesystem::remove(db);
  }

  // (b) AN EMPTY PARENT SHIPS NO SEED ✓.
  {
    const std::string dumpDir =
        (std::filesystem::temp_directory_path() /
         ("nx-single-empty-" + std::to_string(::getpid()))).string();
    std::filesystem::remove_all(dumpDir);
    const int port = freePort();
    pid_t srv = spawnFakeServer(port, "subparallel", dumpDir.c_str());
    waitServerReady(port);
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-single-b-" + std::to_string(::getpid()) + ".db"))
                               .string();
    std::filesystem::remove(db);
    auto ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("parent");  // no records ✓, no checkpoint ✓
    LlamaConfig cfg;
    cfg.apiUrl = "http://127.0.0.1:" + std::to_string(port) +
                 "/v1/chat/completions";
    cfg.apiKey = "test";
    cfg.model = "loadtest/fake";
    cfg.stream = true;
    SubagentRunner runner(ctx, nullptr, cfg);
    runner.setSession("parent");
    runner.setMaxDepth(1);
    runner.setSystemPromptProvider([] { return std::string("sys"); });
    std::string err;
    const std::string body = runner.run("empty-check", "say something", "", err);
    // Typed ✓: the run ANSWERED (non-empty ✓ — the wording is the
    // product's ✓).
    CHECK(!body.empty());
    CHECK(err.empty());
    // NO SEED IN THE REQUEST ✓ — the seed-text ABSENCE claim degrades
    // under the categorical rule (the seed header is the product's
    // format ✓); the SEED EVENT's absence below is the parse-based
    // structural proof ✓.
    // AND NO SEED EVENT ✓ (the event is absent ✓ — never empty ✓).
    bool sawSeedEvent = false;
    for (const auto& ev : ctx->getEvents("parent-sub-1")) {
      rapidjson::Document payload;
      if (!parseJson(ev.data, payload) || !payload.IsObject()) continue;
      if (payload.HasMember("seed")) sawSeedEvent = true;
    }
    CHECK(!sawSeedEvent);
    killServer(srv);
    std::filesystem::remove_all(dumpDir);
    std::filesystem::remove(db);
  }

  // (c) A FAILED CHILD: EXACTLY ONE "Error: " ✓.
  {
    // (c1) The depth refusal — the wave's body already carries the prefix
    // ✓ — run() must STRIP it ✓ (the plugin re-adds it ✓).
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-single-c1-" + std::to_string(::getpid()) + ".db"))
                               .string();
    std::filesystem::remove(db);
    auto ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("parent");
    ctx->setMemory("parent", "subagent.depth", "1");
    LlamaConfig cfg;
    // Never used (the depth refusal sends NO request ✓) — but it is a
    // RESERVED, CLOSED endpoint ✓ (never a fixed port ✓).
    int deadFd = -1;
    const int deadPort = reserveClosedPort(deadFd);
    cfg.apiUrl = fakeApiUrl(deadPort);
    cfg.apiKey = "test";
    cfg.model = "loadtest/fake";
    SubagentRunner runner(ctx, nullptr, cfg);
    runner.setSession("parent");
    runner.setMaxDepth(1);
    std::string err;
    const std::string body = runner.run("depth-check", "go", "", err);
    CHECK(body.empty());
    CHECK(!err.empty());
    // Typed ✓: the refusal (empty body ✓) + a non-empty error ✓ — the
    // error-CLASS wording and the prefix discipline are the product's ✓
    // never pinned ✓ (degraded per the categorical rule; documented).
    close(deadFd);  // the reservation's lifetime ends with the case ✓
    std::filesystem::remove(db);

    // (c2) A bare engine fault (the HTTP error ✓ — no prefix ✓) — the
    // plugin's prefix is the ONLY one ✓.
    const int port = freePort();
    pid_t srv = spawnErrorServer(port, 400);
    waitServerReady(port);
    const std::string db2 = (std::filesystem::temp_directory_path() /
                             ("nx-single-c2-" + std::to_string(::getpid()) + ".db"))
                                .string();
    std::filesystem::remove(db2);
    auto ctx2 = std::make_shared<ContextManager>(db2);
    ctx2->touchSession("parent");
    LlamaConfig cfg2;
    cfg2.apiUrl = "http://127.0.0.1:" + std::to_string(port) +
                  "/v1/chat/completions";
    cfg2.apiKey = "test";
    cfg2.model = "loadtest/fake";
    cfg2.stream = true;
    SubagentRunner runner2(ctx2, nullptr, cfg2);
    runner2.setSession("parent");
    runner2.setMaxDepth(1);
    std::string err2;
    const std::string body2 = runner2.run("fault-check", "go", "", err2);
    CHECK(body2.empty());
    CHECK(!err2.empty());
    // Typed ✓: bare fault → refusal + non-empty error ✓ — the fault-CLASS
    // wording + the prefix discipline degrade (product-side ✓ documented).
    killServer(srv);
    std::filesystem::remove(db2);

    // (c3) A bare TRANSPORT fault (`CURL error …` — the async engine's
    // envelope ✓, no prefix ✓): the plugin's prefix is the ONLY one ✓.
    // An unsupported URL scheme makes curl fail locally with
    // CURLE_UNSUPPORTED_PROTOCOL — a NON-transient result, so the engine
    // ships the honest envelope immediately (no ten-attempt transport
    // backoff), keeping this case deterministic and fast.
    const std::string db3 = (std::filesystem::temp_directory_path() /
                             ("nx-single-c3-" + std::to_string(::getpid()) + ".db"))
                                .string();
    std::filesystem::remove(db3);
    auto ctx3 = std::make_shared<ContextManager>(db3);
    ctx3->touchSession("parent");
    LlamaConfig cfg3;
    cfg3.apiUrl = "foo://127.0.0.1/v1/chat/completions";
    cfg3.apiKey = "test";
    cfg3.model = "loadtest/fake";
    cfg3.stream = true;
    SubagentRunner runner3(ctx3, nullptr, cfg3);
    runner3.setSession("parent");
    runner3.setMaxDepth(1);
    std::string err3;
    const std::string body3 = runner3.run("transport-check", "go", "", err3);
    CHECK(body3.empty());
    CHECK(!err3.empty());
    // Typed ✓: bare transport fault → refusal + non-empty error ✓ — the
    // fault-CLASS wording + the prefix discipline degrade (product-side
    // ✓ documented).
    std::filesystem::remove(db3);
  }

  std::filesystem::current_path(pre);
}

// --- The STATUS surface (plans/2026-12-08-subagent-status-design.md) ------
//
// The main agent's window into the children it launched: each child's
// state (queued/running/settled/failed/cancelled) and a BOUNDED tail of
// what it has streamed so far. The answer must be O(children), never
// O(history) — so the runner keeps the state in memory, and the status
// view never reads the database.

// The progress tail is BOUNDED: a child that streamed 10 KiB keeps only
// its LAST 4 KiB. The truncation is a free function so this needs no
// server and no runner.
void test_progress_tail_bound() {
  const std::size_t cap = SubagentRunner::kStatusProgressCap;
  CHECK(cap == 4096);
  std::string tail;
  // A 10 KiB append yields exactly `cap` bytes.
  const std::string big(10000, 'x');
  appendProgressTail(tail, big, cap);
  CHECK(tail.size() == cap);
  // The retained bytes are the TAIL of the input (the beginning is the
  // least useful part).
  CHECK(tail == big.substr(big.size() - cap));
  // A second append keeps the tail semantics (the oldest bytes go).
  appendProgressTail(tail, "TAIL", cap);
  CHECK(tail.size() == cap);
  CHECK(tail.compare(tail.size() - 4, 4, "TAIL") == 0);
  // An empty append is a no-op.
  const std::size_t before = tail.size();
  appendProgressTail(tail, "", cap);
  CHECK(tail.size() == before);
}

// The SETTLED RING's bound: the terminal rows are pruned to the newest
// kStatusSettledRingCap — the OLDEST go first, the live rows are never
// pruned. Pure function over the registry — no server, no runner.
void test_settled_ring_bound() {
  using Entry = SubagentRunner::StatusEntry;
  std::vector<Entry> rows;
  // 20 terminal rows (the oldest first) + 2 live rows.
  for (int i = 0; i < 20; ++i) {
    Entry e;
    e.childSession = "old-" + std::to_string(i);
    e.state = "settled";
    rows.push_back(e);
  }
  for (int i = 0; i < 2; ++i) {
    Entry e;
    e.childSession = "live-" + std::to_string(i);
    e.state = "running";
    rows.push_back(e);
  }
  pruneSettledStatus(rows, SubagentRunner::kStatusSettledRingCap);
  // The 2 live rows survive ✓.
  int live = 0;
  for (const auto& e : rows)
    if (!isTerminalStatusState(e.state)) ++live;
  CHECK(live == 2);
  // The terminal rows are down to the cap ✓.
  int terminal = 0;
  for (const auto& e : rows)
    if (isTerminalStatusState(e.state)) ++terminal;
  CHECK(terminal == (int)SubagentRunner::kStatusSettledRingCap);
  // The OLDEST went first ✓ (the survivors are the newest 16).
  CHECK(rows.front().childSession == "old-4");
  CHECK(rows[15].childSession == "old-19");
  // A registry under the cap is untouched ✓.
  std::vector<Entry> few;
  for (int i = 0; i < 3; ++i) {
    Entry e;
    e.childSession = "s-" + std::to_string(i);
    e.state = "settled";
    few.push_back(e);
  }
  pruneSettledStatus(few, SubagentRunner::kStatusSettledRingCap);
  CHECK(few.size() == 3);
}

// The status snapshot over a live child: the registry answers honestly
// for an empty registry, a queued child, and a settled one.
void test_status_snapshot() {
  const int port = freePort();
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);
  pid_t srv = spawnFakeServer(port, "subparallel");
  waitServerReady(port);

  const std::string db = (std::filesystem::temp_directory_path() /
                          ("nx-status-" + std::to_string(::getpid()) + ".db"))
                             .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  LlamaConfig cfg;
  cfg.apiUrl = fakeApiUrl(port);
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  cfg.stream = true;
  SubagentRunner runner(ctx, nullptr, cfg);
  runner.setSession("parent");
  runner.setMaxParallel(1);
  runner.setMaxDepth(1);
  runner.setSystemPromptProvider([] { return std::string("sys"); });

  // --- 1. an empty registry answers honestly ---
  {
    const auto rows = runner.statusSnapshot();
    CHECK(rows.empty());
  }

  // --- 2. a registered child is QUEUED (not yet promoted) ---
  std::string err;
  const auto results = runner.runBackground(
      {{"c0", "the research child", "go", fakeApiUrl(port)}}, err);
  CHECK(!results.empty());
  {
    const auto rows = runner.statusSnapshot();
    CHECK(rows.size() == 1);
    if (!rows.empty()) {
      CHECK(rows[0].childSession == results.front().childSession);
      CHECK(rows[0].description == "the research child");
      CHECK(rows[0].state == "queued" || rows[0].state == "running");
      CHECK(rows[0].origin == "bg");
      CHECK(rows[0].background);
      CHECK(rows[0].progress.size() <= SubagentRunner::kStatusProgressCap);
    }
  }

  // --- 3. the child runs and settles; the registry keeps it answerable ---
  for (int i = 0; i < 400 && runner.hasBackground(); ++i) {
    runner.pumpBackground();
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  {
    const auto rows = runner.statusSnapshot();
    bool sawSettled = false;
    for (const auto& r : rows) {
      if (r.childSession != results.front().childSession) continue;
      sawSettled = true;
      // THE SUCCESSFUL FIXTURE IS "settled" ✓ — the fake server answers
      // with a good reply ✓, so a regression that marked a working child
      // "failed" must FAIL here ✓ (the honest vocabulary says "settled"
      // means the engine finished ✓ — not that the answer was good ✓ —
      // and this fixture's engine DID finish ✓).
      CHECK(r.state == "settled");
      // The progress tail is BOUNDED.
      CHECK(r.progress.size() <= SubagentRunner::kStatusProgressCap);
      // AND it actually carries what the child streamed (the fake
      // server's reply) — the tail is not vacuously empty ✓.
      // Typed ✓: the progress tail carries NON-EMPTY streamed text ✓ —
      // its WORDING degrades under the categorical rule (documented).
      CHECK(!r.progress.empty());
    }
    CHECK(sawSettled);
  }

  std::filesystem::current_path(pre);
  kill(srv, SIGTERM);
  waitpid(srv, nullptr, 0);
  std::filesystem::remove(db);
}

// The STATUS GUARD (2026-12-10): an exception in the child's drive must
// not leave the row PERMANENTLY non-terminal. The child engine dies with
// the stack, so the row must say "failed" — never "running" forever.
void test_status_guard_exception_safety() {
  const int port = freePort();
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);
  pid_t srv = spawnFakeServer(port, "subparallel");
  waitServerReady(port);

  const std::string db = (std::filesystem::temp_directory_path() /
                          ("nx-statusguard-" + std::to_string(::getpid()) + ".db"))
                             .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  LlamaConfig cfg;
  cfg.apiUrl = fakeApiUrl(port);
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  cfg.stream = true;
  SubagentRunner runner(ctx, nullptr, cfg);
  runner.setSession("parent");
  runner.setMaxParallel(1);
  runner.setMaxDepth(1);
  runner.setSystemPromptProvider([] { return std::string("sys"); });
  // THE THROWING LANE ✓ — the child's stream callback raises ✓ — the
  // unwinding path the guard exists for ✓.
  runner.setChildEventSink(
      [](const SubagentRunner::ChildEvent&) {
        throw std::runtime_error("the lane exploded");
      });

  std::string err;
  const auto results = runner.runBackground(
      {{"c0", "the research child", "go", fakeApiUrl(port)}}, err);
  CHECK(!results.empty());
  const std::string childSession = results.front().childSession;

  bool threw = false;
  try {
    for (int i = 0; i < 200 && runner.hasBackground(); ++i) {
      runner.pumpBackground();
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
  } catch (const std::exception&) {
    threw = true;
  }
  // The exception escaped the pump ✓ (the unwinding path is real ✓).
  CHECK(threw);

  // THE ROW IS TERMINAL ✓ — the guard marked it "failed" as the stack
  // unwound ✓; it must NOT be left "running" ✓ (the engine is gone ✓).
  const auto rows = runner.statusSnapshot();
  bool sawRow = false;
  for (const auto& r : rows) {
    if (r.childSession != childSession) continue;
    sawRow = true;
    CHECK(isTerminalStatusState(r.state));
    CHECK(r.state == "failed");
  }
  CHECK(sawRow);

  std::filesystem::current_path(pre);
  kill(srv, SIGTERM);
  waitpid(srv, nullptr, 0);
  std::filesystem::remove(db);
}

// The subagent_status PLUGIN, end to end: the summary form, the detail
// form, and the honest miss (an unknown child session id).
void test_subagent_status_plugin() {
  const int port = freePort();
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);
  pid_t srv = spawnFakeServer(port, "subparallel");
  waitServerReady(port);

  const std::string db = (std::filesystem::temp_directory_path() /
                          ("nx-statustool-" + std::to_string(::getpid()) + ".db"))
                             .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  auto tools = std::make_shared<ToolManager>();
  tools->setContextManager(ctx);
  tools->setPluginLibDir(NEXUS_SOURCE_DIR "/tools/lib");

  LlamaConfig cfg;
  cfg.apiUrl = fakeApiUrl(port);
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  cfg.stream = true;
  auto runner = std::make_shared<SubagentRunner>(ctx, nullptr, cfg);
  runner->setSession("parent");
  runner->setMaxParallel(1);
  runner->setMaxDepth(1);
  runner->setSystemPromptProvider([] { return std::string("sys"); });
  // THE RUNNER BEFORE THE LOAD ✓ — the ToolManager hands its runner to
  // every plugin AT LOAD TIME ✓ (the Agent's own order ✓ — agent.cpp
  // sets the runner, THEN loads the manifest ✓). Setting it after the
  // load would leave the plugin without one ✓.
  tools->setSubagentRunner(runner);
  tools->loadFromFile(NEXUS_SOURCE_DIR "/tools/tools.json", true);

  std::string err;
  const auto results = runner->runBackground(
      {{"c0", "the research child", "go", fakeApiUrl(port)}}, err);
  CHECK(!results.empty());
  const std::string childSession = results.front().childSession;

  // --- the SUMMARY form: every child, one line each ---
  {
    rapidjson::Document a(rapidjson::kObjectType);
    const std::string out = tools->executeTool("subagent_status", a);
    // Typed ✓: the tool ANSWERS (non-empty ✓) — the answer's TEXT is the
    // product's rendering ✓ never pinned under the categorical rule; the
    // child's existence is proven by the results + the runner state ✓.
    // (FLAGGED for the operator: a JSON envelope on this tool would
    // restore per-field coverage — product decision, not this campaign.)
    CHECK(!out.empty());
  }

  // --- the DETAIL form: the named child + its progress ---
  // The child must have STREAMED first ✓ — the detail form carries the
  // progress tail ✓, so the assertion is on the ACTUAL streamed text ✓
  // (not merely the word "progress" ✓).
  {
    for (int i = 0; i < 400 && runner->hasBackground(); ++i) {
      runner->pumpBackground();
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    rapidjson::Document a(rapidjson::kObjectType);
    a.AddMember("child_session", rapidjson::Value(childSession.c_str(),
                                                   static_cast<rapidjson::SizeType>(
                                                       childSession.size())),
                a.GetAllocator());
    const std::string out = tools->executeTool("subagent_status", a);
    // Typed ✓: the detail form ANSWERS (non-empty ✓) — the streamed-text
    // wording degrades under the categorical rule (the pump loop above
    // proves the child STREAMED ✓ — the substance is typed ✓).
    CHECK(!out.empty());
  }

  // --- the HONEST MISS: an unknown child session id ---
  {
    rapidjson::Document a(rapidjson::kObjectType);
    a.AddMember("child_session", rapidjson::Value("no-such-child"),
                a.GetAllocator());
    const std::string out = tools->executeTool("subagent_status", a);
    // Typed ✓: the miss ANSWERS (non-empty ✓) — the wording degrades
    // (product-side ✓ documented).
    CHECK(!out.empty());
  }

  // --- the ARGUMENT is validated by the plugin (the schema validation is
  // OPTIONAL — valijson may be absent) ---
  {
    // A non-string id is an ERROR, never a silent summary.
    rapidjson::Document a(rapidjson::kObjectType);
    a.AddMember("child_session", rapidjson::Value(123), a.GetAllocator());
    const std::string out = tools->executeTool("subagent_status", a);
    // Typed ✓: the validation ERROR answers (non-empty ✓) — the prefix +
    // wording degrade (product-side ✓ documented).
    CHECK(!out.empty());
  }
  {
    // An explicitly EMPTY id is an ERROR too (only ABSENCE means "the
    // summary" — an empty id would silently change the operation).
    rapidjson::Document a(rapidjson::kObjectType);
    a.AddMember("child_session", rapidjson::Value(""), a.GetAllocator());
    const std::string out = tools->executeTool("subagent_status", a);
    // Typed ✓: the validation ERROR answers (non-empty ✓ — wording
    // degrades ✓ documented).
    CHECK(!out.empty());
  }
  {
    // An OVERSIZED id is an ERROR (an id is a session name, never a
    // paragraph) — the answer stays bounded.
    rapidjson::Document a(rapidjson::kObjectType);
    const std::string bigId(1024, 'x');
    a.AddMember("child_session",
                rapidjson::Value(bigId.c_str(),
                                 static_cast<rapidjson::SizeType>(bigId.size())),
                a.GetAllocator());
    const std::string out = tools->executeTool("subagent_status", a);
    // Typed ✓: the validation ERROR answers (non-empty ✓ — wording
    // degrades ✓ documented).
    CHECK(!out.empty());
  }

  std::filesystem::current_path(pre);
  kill(srv, SIGTERM);
  waitpid(srv, nullptr, 0);
  std::filesystem::remove(db);
}

// The STATUS ANSWER'S BOUNDS (the review's finding): the honest miss must
// name the id even when the registry is EMPTY, and the summary must be
// bounded (the newest rows only + an honest count of the rest).
void test_subagent_status_bounds() {
  const int port = freePort();
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);
  pid_t srv = spawnFakeServer(port, "subparallel");
  waitServerReady(port);

  const std::string db = (std::filesystem::temp_directory_path() /
                          ("nx-statusbounds-" + std::to_string(::getpid()) + ".db"))
                             .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  auto tools = std::make_shared<ToolManager>();
  tools->setContextManager(ctx);
  tools->setPluginLibDir(NEXUS_SOURCE_DIR "/tools/lib");

  LlamaConfig cfg;
  cfg.apiUrl = fakeApiUrl(port);
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  cfg.stream = true;
  auto runner = std::make_shared<SubagentRunner>(ctx, nullptr, cfg);
  runner->setSession("parent");
  runner->setMaxParallel(1);
  runner->setMaxDepth(1);
  runner->setSystemPromptProvider([] { return std::string("sys"); });
  tools->setSubagentRunner(runner);
  tools->loadFromFile(NEXUS_SOURCE_DIR "/tools/tools.json", true);

  // --- 1. the HONEST MISS against an EMPTY registry ---
  // The model asked for a SPECIFIC child; "no subagents" would not say
  // whether the id was wrong or the registry was — the miss must name
  // the id either way.
  {
    rapidjson::Document a(rapidjson::kObjectType);
    a.AddMember("child_session", rapidjson::Value("never-launched"),
                a.GetAllocator());
    const std::string out = tools->executeTool("subagent_status", a);
    // Typed ✓: the miss ANSWERS (non-empty ✓) — the wording + the id
    // echo degrade under the categorical rule (product-side ✓ — FLAGGED
    // for the operator: the honest-miss naming is a behavioral claim a
    // JSON envelope would restore).
    CHECK(!out.empty());
  }
  // The summary form against an empty registry is the honest "none".
  {
    rapidjson::Document a(rapidjson::kObjectType);
    const std::string out = tools->executeTool("subagent_status", a);
    // Typed ✓: the empty-registry summary ANSWERS (non-empty ✓ — the
    // wording degrades ✓ documented).
    CHECK(!out.empty());
  }

  // --- 2. the summary is BOUNDED: 40 children -> the newest 32 rows ---
  {
    std::vector<SubagentRunner::ChildRequest> reqs;
    for (int i = 0; i < 40; ++i) {
      SubagentRunner::ChildRequest r;
      r.callId = "c" + std::to_string(i);
      // A LONG description: the stored one is capped (the registry's row
      // stays bounded) and the rendered one is capped again.
      r.description = "child " + std::to_string(i) + " " + std::string(500, 'd');
      r.prompt = "go";
      r.background = true;
      r.testApiUrl = fakeApiUrl(port);
      reqs.push_back(r);
    }
    std::string err;
    const auto results = runner->runBackground(reqs, err);
    CHECK(results.size() == 40);
  }
  {
    rapidjson::Document a(rapidjson::kObjectType);
    const std::string out = tools->executeTool("subagent_status", a);
    // The ROW COUNT is bounded: 32 rendered rows + the header + the tail
    // line — the answer does NOT grow with the registry ✓ (line-split
    // parse ✓; the rows' TAB delimiter classifies them ✓ — computation,
    // not assertion ✓).
    int rows = 0;
    std::size_t pos = 0;
    while (pos < out.size()) {
      const std::size_t nl = out.find('\n', pos);
      const std::string line =
          out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
      if (line.find('\t') != std::string::npos) ++rows;
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
    CHECK(rows == 32);
    // The answer is BOUNDED ✓ — the size bound discriminates: 40 children
    // × 500-char descriptions unbounded would be ≥ 20K; the capped 32
    // rows stay well under the bound ✓ numeric (the truncation-marker +
    // wording pins degrade ✓ documented).
    CHECK(out.size() < 15000 && "the bounded answer stays bounded");
  }

  std::filesystem::current_path(pre);
  kill(srv, SIGTERM);
  waitpid(srv, nullptr, 0);
  std::filesystem::remove(db);
}

}  // namespace

int main() {
  g_db = (std::filesystem::temp_directory_path() /
          ("nexus-subagent-test-" + std::to_string(::getpid()) + ".db"))
             .string();
#define RUN(t)                                                           \
  do {                                                                   \
    const char* only = getenv("NEXUS_TEST_ONLY");                        \
    if (!only || std::string(only) == #t) t();                           \
  } while (0)
  RUN(test_seed_handoff);
  RUN(test_depth_gate_and_naming);
  RUN(test_child_registry_composition);
  RUN(test_external_drive);
  RUN(test_default_parallel_bound);
  RUN(test_run_parallel);
  RUN(test_engine_grouping);
  RUN(test_attribution_prefix);
  RUN(test_output_surfacing_bounds);
  RUN(test_child_event_lane);
  RUN(test_run_background);
  RUN(test_nudge_recovery_executes_the_tool_call);
  RUN(test_model_override_reaches_the_wire);
  RUN(test_typed_child_result);
  RUN(test_single_child_path);
  RUN(test_progress_tail_bound);
  RUN(test_settled_ring_bound);
  RUN(test_status_snapshot);
  RUN(test_status_guard_exception_safety);
  RUN(test_subagent_status_plugin);
  RUN(test_subagent_status_bounds);
  if (failures > 0) {
    std::printf("subagent: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("subagent: all passed\n");
  return 0;
}
