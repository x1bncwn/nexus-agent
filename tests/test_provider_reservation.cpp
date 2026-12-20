// THE PROVIDER RESERVATION, END TO END (the operator's rule, 2026-12-17).
//
// THE DEFECT (the operator's own DB, read-only): the agent and its subagent
// children each build their OWN LlamaClient + rotator from the SAME config,
// so every child started on pool index 0 — ALL SIX children hit
// "nim-pool-2" (the three-provider chat pool's first entry) at once. The
// endpoint's concurrency limit answered 429, every child walked the pool on
// its own, and the turn died with "stream stalled (no data for 240s); all
// providers exhausted".
//
// THE FIX: the reservation is PROCESS-WIDE — every client built from the
// same pool shares ONE lease, so a worker NEVER takes the provider another
// worker is using. The pool is the CONCURRENCY BOUND: a worker that finds
// every provider held WAITS for a release.
//
// THE TEST: two clients over a TWO-provider pool, each with its own request
// on the wire at the same time (the fake servers PARK their replies, so
// both requests are in flight by construction — no timing assumption). The
// two requests MUST land on DIFFERENT providers.
//
//   - BEFORE the fix: both clients picked index 0 → server A saw 2
//     requests, server B saw 0.
//   - AFTER the fix: server A saw 1 request, server B saw 1.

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

/// A tiny OpenAI-shaped HTTP server: counts the requests and PARKS every
/// reply on a barrier, so the request stays on the wire until the test
/// releases it (the "two requests in flight at once" precondition).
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
    const int fd = listenFd_;
    th_ = std::thread([this, fd] { serve(fd); });
    return true;
  }

  void stop() {
    stop_.store(true);
    {
      std::lock_guard<std::mutex> lk(m_);
      released_ = true;
    }
    cv_.notify_all();
    if (listenFd_ >= 0) {
      shutdown(listenFd_, SHUT_RDWR);
      close(listenFd_);
      listenFd_ = -1;
    }
    if (th_.joinable()) th_.join();
  }

  int port() const { return port_; }
  int requests() const { return requests_.load(); }

  /// Wait until the server HAS a request (it is on the wire and its reply
  /// is parked). False on timeout.
  bool waitRequest(int timeoutMs = 10000) {
    std::unique_lock<std::mutex> lk(m_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                        [this] { return requests_.load() > 0 || stop_.load(); }) &&
           requests_.load() > 0;
  }

  /// Release the parked replies.
  void releaseReplies() {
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
      requests_.fetch_add(1);
      // THE BARRIER — the request is on the wire and the reply is parked.
      {
        std::unique_lock<std::mutex> lk(m_);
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

  int listenFd_ = -1;   ///< owned by the MAIN thread only
  int port_ = 0;
  std::atomic<int> requests_{0};
  std::atomic<bool> stop_{false};
  std::mutex m_;
  std::condition_variable cv_;
  bool released_ = false;
  std::thread th_;
};

/// One worker: a client + its own dispatch loop, driven by a mailbox.
struct Worker {
  nexus::LlamaClient client;
  std::shared_ptr<nexus::ContextManager> ctx;
  std::shared_ptr<nexus::ToolManager> tools;
  concurrency::Tid tid{};
  std::thread thd;
  std::atomic<bool> running{true};
  std::atomic<int> replies{0};
  std::atomic<int> busyEdges{0};
};

}  // namespace

int main() {
  FakeServer serverA;
  FakeServer serverB;
  if (!serverA.start() || !serverB.start()) {
    std::printf("FAIL: the fake servers did not start\n");
    return 1;
  }

  const std::string db = "/tmp/opencode/nx-provider-reservation-" +
                         std::to_string(::getpid()) + ".db";
  std::remove(db.c_str());

  // THE POOL: two providers, two endpoints (the chat pool's shape).
  nexus::LlamaConfig cfg;
  nexus::Provider pa;
  pa.name = "provider-a";
  pa.role = "assistant";
  pa.apiUrl = "http://127.0.0.1:" + std::to_string(serverA.port()) +
              "/v1/chat/completions";
  pa.apiKey = "key-a";
  pa.model = "test/model";
  pa.sendStream = false;
  nexus::Provider pb = pa;
  pb.name = "provider-b";
  pb.apiUrl = "http://127.0.0.1:" + std::to_string(serverB.port()) +
              "/v1/chat/completions";
  pb.apiKey = "key-b";
  cfg.providers = {pa, pb};
  cfg.apiUrl = pa.apiUrl;
  cfg.apiKey = pa.apiKey;
  cfg.model = pa.model;
  cfg.stream = false;
  cfg.maxContextTokens = 128000;
  cfg.maxContextTokensSet = true;
  cfg.memoryCapture = false;

  // TWO CLIENTS over the SAME pool — the agent and one of its children.
  std::vector<std::unique_ptr<Worker>> workers;
  for (int i = 0; i < 2; ++i) {
    auto w = std::make_unique<Worker>();
    w->ctx = std::make_shared<nexus::ContextManager>(db);
    w->ctx->touchSession("s-test-" + std::to_string(i));
    if (!w->client.init(cfg)) {
      std::printf("FAIL: the client did not init\n");
      return 1;
    }
    w->client.setSessionId("s-test-" + std::to_string(i));
    w->client.setContextManager(w->ctx);
    w->tools = std::make_shared<nexus::ToolManager>();
    w->client.setToolManager(w->tools);
    auto* raw = w.get();
    w->client.setReplySink([raw](const std::string&) { raw->replies.fetch_add(1); });

    // THE CHILD'S OWN TID (the MessageQueue contract): spawn()'s return
    // value belongs to the PARENT (it sends to the child with it and stops
    // it with it) — the child never depends on receiving it. The child asks
    // the SINGLETON for its own Tid instead: thisTid() returns the calling
    // thread's mailbox id (the mailbox already exists — spawn's bound lambda
    // created it BEFORE the parent was released ✓, so a parent send() can
    // never be lost ✓). The old gate (a loop-local mutex + condvar handing
    // the parent's Tid to the child) was a DESTROYED-WHILE-HELD race: the
    // iteration ended and destroyed the gate while the child could still be
    // re-acquiring it after the notify — the child then locked REUSED STACK
    // MEMORY and corrupted main's frame (the flaky SIGSEGV inside free()).
    auto [spawnTid, thd] = concurrency::spawn([raw] {
      const concurrency::Tid self = concurrency::thisTid();
      raw->client.processAsyncBatch(
          self, raw->running, /*kMaxInflight=*/1, {},
          [&](bool) { raw->busyEdges.fetch_add(1); });
    });
    w->tid = spawnTid;
    w->thd = std::move(thd);
    workers.push_back(std::move(w));
  }

  // BOTH PROMPTS — one per client.
  for (auto& w : workers) {
    concurrency::send(
        w->tid, nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt, "hello"});
  }

  // BOTH REQUESTS ON THE WIRE (the servers park their replies, so a request
  // that arrives stays in flight until the test releases it).
  const bool sawA = serverA.waitRequest();
  const bool sawB = serverB.waitRequest();
  CHECK(sawA);
  CHECK(sawB);

  // THE PIN: the two workers did NOT collide on one provider.
  std::printf("DIAG: provider-a served %d request(s), provider-b served %d\n",
              serverA.requests(), serverB.requests());
  CHECK(serverA.requests() == 1);
  CHECK(serverB.requests() == 1);

  // Let the turns finish.
  serverA.releaseReplies();
  serverB.releaseReplies();
  for (auto& w : workers) {
    for (int i = 0; i < 400 && w->replies.load() < 1; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    CHECK(w->replies.load() >= 1);
    w->running.store(false);
    concurrency::stop(w->tid);
  }
  for (auto& w : workers) {
    if (w->thd.joinable()) w->thd.join();
    w->client.setContextManager(nullptr);
    w->tools.reset();
    w->ctx.reset();
  }
  workers.clear();
  std::remove(db.c_str());
  std::remove((db + "-wal").c_str());
  std::remove((db + "-shm").c_str());

  if (failures > 0) {
    std::printf("provider_reservation: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("provider_reservation: all passed\n");
  return 0;
}
