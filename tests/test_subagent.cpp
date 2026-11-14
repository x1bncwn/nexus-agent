// Subagent port tests (plans/2026-09-22 #6) — the pure-logic half: history
// boundary + seed copy (INSERT...SELECT), depth gate via KV, child-session
// naming, and the filtered child tool registry. No network, no TUI: the
// child LLM loop itself is live-checked against the fake SSE server.

#include <algorithm>
#include <atomic>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <thread>
#include <vector>

#include "core/context_manager.h"
#include "core/llama_client.h"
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

void seedTurn(ContextManager& ctx, const std::string& session,
              const std::string& prompt, const std::string& reply) {
  // Engine's row shapes: user prompt row, assistant reply row. Tool-result
  // rows use role=user with the "Tool results:" prefix.
  addRow(ctx, session, "user", prompt);
  addRow(ctx, session, "assistant", reply);
}

void test_boundary_and_copy() {
  std::string path = g_db;
  ContextManager ctx(path);

  // Completed turn 1 + the CURRENT (in-flight) turn's opener.
  seedTurn(ctx, "parent", "first question", "first answer");
  addRow(ctx, "parent", "user", "Tool results: shell ok");   // in-turn
  addRow(ctx, "parent", "assistant", "partial tool talk");
  addRow(ctx, "parent", "user", "second question");           // opener

  // The boundary is the CURRENT opener ("second question") — tool-result
  // rows must NOT be mistaken for turn openers.
  const long long b = ctx.lastUserPromptRowId("parent");
  assert(b > 0);

  // Child seed: strictly below the opener = the ENTIRE completed first
  // turn, tool middles included (dsh: everything up to the last turn end —
  // the in-flight turn's opener and after are excluded).
  const long long copied = ctx.copyHistoryToSession("parent", "child", b);
  assert(copied == 4 && "seed = the balanced completed-turn prefix");
  auto hist = ctx.getHistory("child", 10);
  assert(hist.size() == 4);
  assert(hist[0].role == "user" && hist[0].content == "first question");
  assert(hist[1].role == "assistant" && hist[1].content == "first answer");
  assert(hist[2].content == "Tool results: shell ok" && "tool middles carry");
  assert(hist[3].content == "partial tool talk");

  // An empty session: no boundary, no seed (fork starts fresh — dsh rule).
  assert(ctx.lastUserPromptRowId("empty-session") == -1);

  // Session with ONLY tool-result rows: no real prompt -> -1.
  addRow(ctx, "toolsonly", "user", "Tool results: x");
  assert(ctx.lastUserPromptRowId("toolsonly") == -1);

  // Copy with a boundary beyond all rows copies the whole session.
  assert(ctx.copyHistoryToSession("parent", "child2", b + 100) == 5);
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
  const Json::Value tools = tm.getToolsJson(true);
  std::set<std::string> names;
  for (const auto& t : tools)
    names.insert(t["function"]["name"].asString());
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
/// ~3s). Replaces fixed 700ms sleeps that flake on slow days.
void waitServerReady(int port) {
  for (int i = 0; i < 60; ++i) {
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
}

/// Fork+exec a fake SSE server on `port`; returns the pid (0 = failed).
pid_t spawnFakeServer(int port, const char* mode) {
  const pid_t pid = fork();
  if (pid != 0) return pid;  // parent (or -1)
  std::string p = std::to_string(port);
  std::string m = mode;
  std::string script = std::string(NEXUS_SOURCE_DIR) +
                       "/scripts/loadtest/fake_sse_server.py";
  const char* argv[] = {"/usr/bin/python3", script.c_str(), nullptr};
  setenv("PORT", p.c_str(), 1);
  setenv("MODE", m.c_str(), 1);
  execvp(argv[0], const_cast<char* const*>(argv));
  _exit(127);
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
/// miniature for a single child).
std::string driveTurn(LlamaClient& c) {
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

void test_external_drive() {
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);  // schema paths

  // 1/2. parity + multi-iteration vs the sync path, one server each.
  pid_t srvA = spawnFakeServer(8091, "tool");
  pid_t srvB = spawnFakeServer(8092, "tool");
  waitServerReady(8092);
  {
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-ext-a-" + std::to_string(getpid()) + ".db"))
                               .string();
    ChildHarness h(db, 8091);
    std::filesystem::current_path(NEXUS_SOURCE_DIR);  // after ctor chdir deps
    CHECK(h.client.beginTurn("hello external"));
    CHECK(h.client.turnActive());
    const std::string ext = driveTurn(h.client);
    CHECK(ext.find("Tool ran.") != std::string::npos);
    CHECK(!h.client.turnActive());

    ChildHarness h2(db, 8092);
    const std::string sync = h2.client.generate("hello sync");
    CHECK(sync.find("Tool ran.") != std::string::npos);
    std::filesystem::remove(db);
  }
  killServer(srvA);
  killServer(srvB);

  // 3. iteration cap: never-final envelopes surface the bound error.
  pid_t srvC = spawnFakeServer(8093, "toolloop");
  waitServerReady(8093);
  {
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-ext-c-" + std::to_string(getpid()) + ".db"))
                               .string();
    ChildHarness h(db, 8093);
    CHECK(h.client.beginTurn("loop forever"));
    const std::string r = driveTurn(h.client);
    // takeTurnResult returns the strict-ENVELOPE string (the async Done
    // contract); the cap error rides inside its messages[] text.
    CHECK(r.find("Error:") != std::string::npos);
    CHECK(r.find("maximum iterations") != std::string::npos);
    std::filesystem::remove(db);
  }
  killServer(srvC);

  // 4/5. fds + deadline preconditions.
  {
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-ext-d-" + std::to_string(getpid()) + ".db"))
                               .string();
    ChildHarness h(db, 8091);  // port unused here — no turn begun
    CHECK(!h.client.turnActive());
    pollfd fds[8];
    CHECK(h.client.collectWaitFds(fds, 8) == 0);
    CHECK(h.client.nextDeadlineMs() == -1);
    std::filesystem::remove(db);
  }
  std::filesystem::current_path(pre);
}

// --- P3 Task 3: runParallel — union pump, waves, budgets, isolation -------

void test_run_parallel() {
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
    cfg.apiUrl = "http://127.0.0.1:8094/v1/chat/completions";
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

  pid_t srv = spawnFakeServer(8094, "subparallel");
  waitServerReady(8094);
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
      // DECODED message text only — never the raw envelope JSON (the
      // operator can't read it and the model echoes it).
      CHECK(r.body.find("{\"messages\"") == std::string::npos);
      CHECK(r.body.find("subchild reply") != std::string::npos);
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
      CHECK(ts[2] - ts[0] < 1.9);
    }
  }

  // C1 (review): children inherit the parent's completed-turn history.
  {
    std::filesystem::remove(stamps);
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-hist-" + std::to_string(getpid()) + ".db"))
                               .string();
    std::filesystem::remove(db);
    auto ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("parent");
    addRow(*ctx, "parent", "user", "first question");
    addRow(*ctx, "parent", "assistant", "first answer");
    addRow(*ctx, "parent", "user", "second question");  // opener
    LlamaConfig cfg;
    cfg.apiUrl = "http://127.0.0.1:8094/v1/chat/completions";
    cfg.apiKey = "test"; cfg.model = "loadtest/fake"; cfg.stream = true;
    SubagentRunner runner(ctx, nullptr, cfg);
    runner.setSession("parent");
    runner.setMaxParallel(2);
    runner.setMaxDepth(1);
    runner.setSystemPromptProvider([] { return std::string("sys"); });
    std::vector<SubagentRunner::ChildRequest> cs;
    cs.push_back({"c0", "hist probe", "go"});
    cs.push_back({"c1", "hist probe b", "go"});
    auto results = runner.runParallel(cs, noCancel);
    CHECK(results.size() == 2);
    // Both child sessions must carry the seeded completed turn: find
    // any child session with the boundary copy present.
    //
    // THE CHILD SESSIONS ARE INTERNAL (2026-11-14): the listing is
    // ROOT-ONLY ✓ (opencode parity ✓) — the child sessions carry the
    // `subagent.depth` marker ✓ and never appear ✓ — so the test reads
    // the children's KNOWN names ✓ (`<parent>-sub-N` ✓).
    bool foundSeeded = false;
    for (const std::string& sess :
         {std::string("parent-sub-1"), std::string("parent-sub-2")}) {
      for (const auto& m : ctx->getHistory(sess, 10))
        if (m.content == "first question") foundSeeded = true;
    }
    CHECK(foundSeeded);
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
    std::filesystem::remove(stamps);
    auto runner = makeRunner(2, 1);
    auto cs = mkChildren(2);
    cs[0].testApiUrl = "http://127.0.0.1:8094/v1/chat/completions";
    cs[1].testApiUrl = "http://127.0.0.1:59999/v1/chat/completions";
    auto results = runner.runParallel(cs, noCancel);
    CHECK(results.size() == 2);
    CHECK(results[0].ok);
    CHECK(!results[1].ok);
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
    pid_t srvT = spawnFakeServer(8098, "toolslow");
    waitServerReady(8098);
    const std::string db = (std::filesystem::temp_directory_path() /
                            ("nx-cancel-" + std::to_string(getpid()) + ".db"))
                               .string();
    std::filesystem::remove(db);
    auto ctx = std::make_shared<ContextManager>(db);
    ctx->touchSession("parent");
    LlamaConfig cfg;
    cfg.apiUrl = "http://127.0.0.1:8098/v1/chat/completions";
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
    bool sawCancelled = false;
    for (const auto& r : results)
      if (!r.ok && r.body.find("cancelled") != std::string::npos)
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
  pid_t srvU = spawnFakeServer(8099, "toolslow");
  waitServerReady(8099);
  {
    std::filesystem::remove(stamps);
    const std::string dbU = (std::filesystem::temp_directory_path() /
                            ("nx-utf8-" + std::to_string(getpid()) + ".db"))
                               .string();
    std::filesystem::remove(dbU);
    auto ctxU = std::make_shared<ContextManager>(dbU);
    ctxU->touchSession("parent");
    LlamaConfig cfgU;
    cfgU.apiUrl = "http://127.0.0.1:8099/v1/chat/completions";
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
      CHECK(!r.ok);
      CHECK(r.body.find("depth") != std::string::npos);
    }
    CHECK(!std::filesystem::exists(stamps));  // nothing reached the server
  }

  killServer(srv);
  std::filesystem::remove(stamps);
  std::filesystem::current_path(pre);
}

// --- P3 Task 4: engine same-round subagent grouping -----------------------

void test_engine_grouping() {
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);
  const std::string stamps = "/tmp/opencode/mixed_" +
                             std::to_string(getpid()) + ".stamps";
  ::setenv("SUBLIME_STAMPS", stamps.c_str(), 1);
  std::filesystem::remove(stamps);

  pid_t srv = spawnFakeServer(8095, "mixedcall");
  waitServerReady(8095);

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
  cfg.apiUrl = "http://127.0.0.1:8095/v1/chat/completions";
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
  const std::string result = driveTurn(parent);
  // The final reply after the grouped round.
  CHECK(result.find("Done mixed") != std::string::npos);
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
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);

  pid_t srv = spawnFakeServer(8097, "tool");
  waitServerReady(8097);

  const std::string db = (std::filesystem::temp_directory_path() /
                         ("nx-attr-" + std::to_string(getpid()) + ".db"))
                            .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  LlamaConfig cfg;
  cfg.apiUrl = "http://127.0.0.1:8097/v1/chat/completions";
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
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);

  // 1. bigreply: 32KiB head + 32KiB tail + marker + spill file with the
  //    full reply.
  runOneChildMode(8096, "bigreply", [](SubagentRunner::ChildResult& r) {
    CHECK(r.ok);
    CHECK(r.body.find("HEAD-") != std::string::npos);   // 32KiB head kept
    CHECK(r.body.find("-TAIL") != std::string::npos);   // 32KiB tail kept
    CHECK(r.body.find("subagent reply truncated; full reply:") !=
          std::string::npos);
    std::size_t p = r.body.find("full reply: ") +
                    std::string("full reply: ").size();
    std::size_t e = r.body.find(']', p);
    if (e == std::string::npos) e = r.body.find('\n', p);
    if (e == std::string::npos) e = r.body.size();
    std::string spill = r.body.substr(p, e - p);
    std::ifstream f(spill, std::ios::binary);
    CHECK(f.good());
    std::stringstream ss;
    ss << f.rdbuf();
    CHECK(ss.str().find("HEAD-") != std::string::npos &&
          ss.str().find("-TAIL") != std::string::npos &&
          ss.str().size() > 100000);
    std::remove(spill.c_str());
  });

  // 2. emptyreply: the explicit empty-output guard line.
  runOneChildMode(8100, "emptyreply", [](SubagentRunner::ChildResult& r) {
    CHECK(r.body.find("(subagent returned no output)") != std::string::npos);
  });

  // 3. exact64k: AT the bound — not truncated, no marker.
  runOneChildMode(8101, "exact64k", [](SubagentRunner::ChildResult& r) {
    CHECK(r.ok);
    CHECK(r.body.find("EXACT-H-") != std::string::npos);
    CHECK(r.body.find("-EXACT-T") != std::string::npos);
    CHECK(r.body.find("subagent reply truncated") == std::string::npos);
  });

  std::filesystem::current_path(pre);
}

/// Task 1 of the 2026-10-26 plan: the CHILD EVENT LANE. A child's
/// reasoning deltas, tool rounds, and settle are streamed to a per-child
/// sink, EVERY event tagged with the child's session id — the streams
/// the one-shot runner suppresses today. Pinned end-to-end against
/// MODE=sublane (reasoning + a manual-envelope shell call + final).
void test_child_event_lane() {
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);

  pid_t srv = spawnFakeServer(8095, "sublane");
  waitServerReady(8095);

  const std::string db = (std::filesystem::temp_directory_path() /
                          ("nx-lane-" + std::to_string(::getpid()) + ".db"))
                             .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  LlamaConfig cfg;
  cfg.apiUrl = "http://127.0.0.1:8095/v1/chat/completions";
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
      {"c0", "lane test", "go work", "http://127.0.0.1:8095/v1/chat/completions"}};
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
  CHECK(firstReason->text.find("planning the lane work") != std::string::npos);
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
  const std::string pre = std::filesystem::current_path().string();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);

  pid_t srv = spawnFakeServer(8096, "subparallel");
  waitServerReady(8096);

  const std::string db = (std::filesystem::temp_directory_path() /
                          ("nx-bg-" + std::to_string(::getpid()) + ".db"))
                             .string();
  std::filesystem::remove(db);
  auto ctx = std::make_shared<ContextManager>(db);
  ctx->touchSession("parent");
  LlamaConfig cfg;
  cfg.apiUrl = "http://127.0.0.1:8096/v1/chat/completions";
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
  const std::string result = runner.runBackground(
      {{"b0", "bg zero", "go", "http://127.0.0.1:8096/v1/chat/completions"},
       {"b1", "bg one", "go", "http://127.0.0.1:8096/v1/chat/completions"},
       {"b2", "bg two", "go", "http://127.0.0.1:8096/v1/chat/completions"}},
      err);
  const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  CHECK(!result.empty());
  CHECK(result.find("background") != std::string::npos);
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
    for (const auto& n : notices)
      CHECK(n.find("subchild reply") != std::string::npos);
    // The lane saw the settles too (the child buffers park on them).
    const size_t settled = std::count_if(
        laneEvents.begin(), laneEvents.end(), [](const auto& e) {
          return e.kind == SubagentRunner::ChildEvent::Kind::Settled;
        });
    CHECK(settled == 3);
  }

  // Cancellation: a second background batch killed mid-flight.
  const std::string r2 = runner.runBackground(
      {{"b3", "bg three", "go", "http://127.0.0.1:8096/v1/chat/completions"},
       {"b4", "bg four", "go", "http://127.0.0.1:8096/v1/chat/completions"}},
      err);
  CHECK(!r2.empty());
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

}  // namespace

int main() {
  g_db = (std::filesystem::temp_directory_path() /
          ("nexus-subagent-test-" + std::to_string(::getpid()) + ".db"))
             .string();
  test_boundary_and_copy();
  test_depth_gate_and_naming();
  test_child_registry_composition();
  test_external_drive();
  test_run_parallel();
  test_engine_grouping();
  test_attribution_prefix();
  test_output_surfacing_bounds();
  test_child_event_lane();
  test_run_background();
  if (failures > 0) {
    std::printf("subagent: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("subagent: all passed\n");
  return 0;
}
