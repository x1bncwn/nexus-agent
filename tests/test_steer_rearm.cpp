// THE STEER-AT-TURN-CLOSE RE-ARM (the 2026-12-10 live-test finding).
//
// THE DEFECT: a steer (the operator's Ctrl+S, or a background child's
// settle notice) that arrives while the FINAL request is in flight is
// drained at the turn close: the request's phase goes back to BuildingBody
// and the dispatch loop must RE-KICK it (the request's next step is a
// fresh HTTP attempt carrying the steer).
//
// A BuildingBody request has NO curl handle in the multi -- so NOTHING
// woke the single blocking wait: the agent parked until the wait's
// 1-hour safety net expired. The UI stayed busy and the operator's next
// prompt sat in the queue forever. The live rig caught it: the app was
// busy with "queued (1)" and the server saw no further request.
//
// THE FIX: the wait's budget is capped to 0 when a request is parked at
// BuildingBody (a pending re-kick), so the loop re-drives it at once
// instead of parking.
//
// THE TEST — DETERMINISTIC BY CONSTRUCTION (2026-12-10): the fake server
// PARKS its first reply on a condition-variable BARRIER ✓ — it signals
// "the request is here" and waits for an explicit release ✓. So the test
// queues the steer while the request is DEFINITELY in flight ✓ (the
// request's body was built ✓ — it is on the wire ✓ — and the reply has
// not been sent ✓), which is exactly the close-boundary drain ✓. No
// timing assumption ✓ — no sleep-based race ✓.
//
// The test asserts:
//   - the server sees a SECOND request (the re-arm happened),
//   - the busy edge CLOSES (the turn ended — the user-visible symptom),
//   - the reply sink fires (the answer after the steer).

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/context_manager.h"
#include "core/llama_client.h"
#include "core/messagequeue.hpp"
#include "core/prompt_request.h"
#include "tools/tool_manager.h"

namespace {

int failures = 0;

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

/// THE MAILBOX ADMISSION CONTRACT ✓ — after `spawn()` returns, the child's
/// mailbox EXISTS ✓ and a `send()` can never be dropped ✓.
///
/// WHY IT MATTERS: `spawn()` used to publish the child's thread id (the
/// promise) and create the child's mailbox AFTERWARD ✓ — so the parent,
/// released by the promise ✓, could call `send()` before the mailbox
/// existed ✓ → `send()` found no mailbox ✓ → **the message was DROPPED**
/// ✓ (silently ✓ — it returns false ✓ and the caller usually ignores it
/// ✓). The prompt never arrived ✓ → the worker waited forever ✓ → the
/// turn never started ✓ ("requests=0, busy edges=0" ✓).
///
/// THE PIN: concurrent spawners ✓ (the contended global mutex widens the
/// window ✓) × many rounds ✓ — before the fix, a loss is not "unlikely" ✓
/// (measured: 54% of the sends ✓) ✓; after the fix, ZERO ✓.
int mailboxAdmissionLosses(int workers, int rounds) {
  std::atomic<int> lost{0};
  std::vector<std::thread> pool;
  for (int w = 0; w < workers; ++w) {
    pool.emplace_back([&] {
      for (int i = 0; i < rounds; ++i) {
        std::mutex gateM;
        std::condition_variable gateCv;
        bool go = false;
        bool finish = false;
        auto [tid, th] = concurrency::spawn([&] {
          std::unique_lock<std::mutex> lk(gateM);
          gateCv.wait(lk, [&] { return go; });
          lk.unlock();
          std::unique_lock<std::mutex> lk2(gateM);
          gateCv.wait(lk2, [&] { return finish; });
        });
        {
          std::lock_guard<std::mutex> lk(gateM);
          go = true;
        }
        gateCv.notify_all();
        // THE CALL UNDER TEST ✓ — the same shape the prompt uses ✓.
        if (!concurrency::send(tid, 1)) lost.fetch_add(1);
        {
          std::lock_guard<std::mutex> lk(gateM);
          finish = true;
        }
        gateCv.notify_all();
        if (th.joinable()) th.join();
      }
    });
  }
  for (auto& t : pool) t.join();
  return lost.load();
}

/// A tiny OpenAI-shaped HTTP server: counts the requests, PARKS the first
/// reply on a barrier (so the steer can be queued while that request is
/// in flight), and answers every request with a plain final message.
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
    // THE THREAD'S OWN COPY OF THE DESCRIPTOR ✓ — the main thread closes
    // it during stop() ✓, so the server thread must NOT read the member
    // (that read would be a data race ✓).
    const int fd = listenFd_;
    th_ = std::thread([this, fd] { serve(fd); });
    return true;
  }

  void stop() {
    stop_.store(true);
    {
      // WAKE THE BARRIER ✓ — a parked reply must not outlive the test ✓.
      std::lock_guard<std::mutex> lk(m_);
      released_ = true;
    }
    cv_.notify_all();
    if (listenFd_ >= 0) {
      // shutdown() wakes the blocked accept() ✓; close() then releases
      // the descriptor ✓.
      shutdown(listenFd_, SHUT_RDWR);
      close(listenFd_);
      listenFd_ = -1;
    }
    if (th_.joinable()) th_.join();
  }

  int port() const { return port_; }
  int requests() const { return requests_.load(); }

  /// Wait until the server HAS the first request (it is on the wire and
  /// its reply is parked). False on timeout.
  bool waitFirstRequest(int timeoutMs = 10000) {
    std::unique_lock<std::mutex> lk(m_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                        [this] { return firstRequestSeen_ || stop_.load(); }) &&
           firstRequestSeen_;
  }

  /// Release the parked first reply.
  void releaseFirstReply() {
    {
      std::lock_guard<std::mutex> lk(m_);
      released_ = true;
    }
    cv_.notify_all();
  }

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
        if (want && buf.size() >= buf.find("\r\n\r\n") + 4 + want) break;
      }
      const int n = requests_.fetch_add(1) + 1;
      if (n == 1) {
        // THE BARRIER ✓ — the request is on the wire ✓ and the reply is
        // PARKED ✓, so the test can queue the steer with certainty ✓.
        std::unique_lock<std::mutex> lk(m_);
        firstRequestSeen_ = true;
        cv_.notify_all();
        cv_.wait_for(lk, std::chrono::seconds(30),
                     [this] { return released_ || stop_.load(); });
      }
      if (stop_.load()) {
        close(conn);
        break;
      }
      const std::string body =
          "{\"id\":\"chatcmpl-test\",\"object\":\"chat.completion\","
          "\"created\":0,\"model\":\"test\",\"choices\":[{\"index\":0,"
          "\"message\":{\"role\":\"assistant\",\"content\":\"the answer\"},"
          "\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":10,"
          "\"completion_tokens\":5,\"total_tokens\":15}}";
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

  int listenFd_ = -1;   ///< owned by the MAIN thread only ✓
  int port_ = 0;
  std::atomic<int> requests_{0};
  std::atomic<bool> stop_{false};
  std::mutex m_;
  std::condition_variable cv_;
  bool firstRequestSeen_ = false;
  bool released_ = false;
  std::thread th_;
};

}  // namespace

int main() {
  // 0. THE MAILBOX ADMISSION CONTRACT ✓ — no prompt may be dropped ✓.
  {
    const int losses = mailboxAdmissionLosses(/*workers=*/4, /*rounds=*/150);
    if (losses != 0)
      std::printf("FAIL: %d send(s) were dropped — spawn() returned before "
                  "the child's mailbox existed\n", losses);
    CHECK(losses == 0);
  }

  FakeServer server;
  if (!server.start()) {
    std::printf("FAIL: the fake server did not start\n");
    return 1;
  }

  const std::string db = "/tmp/opencode/nx-steer-rearm-" +
                         std::to_string(::getpid()) + ".db";
  std::remove(db.c_str());
  auto ctx = std::make_shared<nexus::ContextManager>(db);
  ctx->touchSession("s-test");

  nexus::LlamaClient client;
  nexus::LlamaConfig cfg;
  cfg.apiUrl = "http://127.0.0.1:" + std::to_string(server.port()) +
               "/v1/chat/completions";
  cfg.apiKey = "test";
  cfg.model = "test/model";
  cfg.stream = false;  // the plain JSON reply (no SSE plumbing)
  cfg.maxContextTokens = 128000;
  cfg.maxContextTokensSet = true;
  cfg.memoryCapture = false;
  if (!client.init(cfg)) {
    std::printf("FAIL: the client did not init\n");
    server.stop();
    return 1;
  }
  client.setSessionId("s-test");
  client.setContextManager(ctx);
  auto tools = std::make_shared<nexus::ToolManager>();
  client.setToolManager(tools);

  std::atomic<int> replies{0};
  client.setReplySink([&](const std::string&) { replies.fetch_add(1); });

  std::atomic<bool> running{true};
  std::atomic<int> busyEdges{0};
  // The worker's mailbox Tid: handed over under a gate (the spawned thread
  // may start before spawn() returns).
  std::mutex gateM;
  std::condition_variable gateCv;
  concurrency::Tid workerTid;
  bool workerHasTid = false;
  auto [spawnTid, thd] = concurrency::spawn([&] {
    concurrency::Tid local;
    {
      std::unique_lock<std::mutex> lk(gateM);
      gateCv.wait(lk, [&] { return workerHasTid; });
      local = workerTid;
    }
    client.processAsyncBatch(
        local, running, /*kMaxInflight=*/1, {},
        [&](bool) { busyEdges.fetch_add(1); });
  });
  {
    std::lock_guard<std::mutex> lk(gateM);
    workerTid = spawnTid;
    workerHasTid = true;
  }
  gateCv.notify_all();
  const concurrency::Tid tid = spawnTid;

  // The prompt: request 1 goes on the wire.
  const bool sent = concurrency::send(
      tid, nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt, "hello"});
  std::printf("DIAG: send returned %d\n", sent ? 1 : 0);

  // THE BARRIER ✓ — wait until the server HAS request 1 ✓ (its body was
  // built ✓ — it is on the wire ✓ — and its reply is parked ✓). The steer
  // queued now is therefore drained at the turn CLOSE ✓ — the exact path
  // under test ✓ — with NO timing assumption ✓.
  const bool inFlight = server.waitFirstRequest();
  CHECK(inFlight);
  if (inFlight) {
    // steer() is SYNCHRONOUS ✓ — when it returns, the steer IS queued ✓.
    client.steer("operator interjection");
    // NOW the reply goes out ✓ — the engine parses it ✓ and the close
    // drain runs ✓.
    server.releaseFirstReply();
  } else {
    server.releaseFirstReply();
  }

  // THE RE-ARM: the close-boundary drain must put the request back on the
  // wire. Without the fix the agent parks (no second request, ever).
  bool reArmed = false;
  for (int i = 0; i < 400 && !reArmed; ++i) {
    if (server.requests() >= 2) reArmed = true;
    else std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  CHECK(reArmed);
  if (!reArmed) {
    std::printf("FAIL: the steer-at-turn-close never re-armed (requests=%d)\n",
                server.requests());
  }

  // THE TURN MUST END. The busy edge is the UI's BusyChanged pairing: the
  // first answer is DROPPED (the steer superseded it — the drain path
  // returns before the final is emitted), so the reply sink fires ONCE,
  // with the answer that came back AFTER the steer.
  bool turnEnded = false;
  for (int i = 0; i < 400 && !turnEnded; ++i) {
    if (busyEdges.load() >= 2) turnEnded = true;
    else std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  CHECK(turnEnded);
  if (!turnEnded) {
    std::printf("FAIL: the turn never ended (busy edges=%d, requests=%d)\n",
                busyEdges.load(), server.requests());
  }
  for (int i = 0; i < 200 && replies.load() < 1; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  CHECK(replies.load() >= 1);

  running.store(false);
  concurrency::stop(tid);
  if (thd.joinable()) thd.join();
  server.stop();
  // THE CLEANUP ✓ — the store is closed FIRST ✓ (the WAL sidecars exist
  // only while it is open ✓), then the database + its sidecars go ✓.
  // The client holds its OWN reference to the store ✓ — release it too ✓
  // (otherwise SQLite is still open at the unlink ✓ and the sidecars
  // survive ✓).
  client.setContextManager(nullptr);
  tools.reset();
  ctx.reset();
  std::remove(db.c_str());
  std::remove((db + "-wal").c_str());
  std::remove((db + "-shm").c_str());

  if (failures > 0) {
    std::printf("steer_rearm: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("steer_rearm: all passed\n");
  return 0;
}
