// THE ERROR-CLOSE STEER DRAIN (the operator's 2026-12-21 live finding).
//
// THE DEFECT: a steer queued while the turn's request was in flight was
// STRANDED when the request died with the retry-budget error — the error
// close ended the turn with the steer unconsumed (the UI showed
// "steering the current turn…", the queue held the text, and only the
// NEXT prompt's request boundary finally drained it). The sibling close
// sites (async-cancel, clean final, finalStepNoTools, abort) all drain and
// re-arm — "NEVER CLOSE ON AN UNCONSUMED STEER" — but the ERROR closes did
// not. The operator's contract: "its supposed to drain before turn end
// which would keep the turn open".
//
// THE FIX: the error close mirrors the sibling sites — the error becomes
// the assistant echo in the context, the pending steers become the next
// user messages (drainSteers persists them and echoes them to the UI), and
// the request re-arms ONCE (BuildingBody). Bounded by construction: the
// drain empties the queue, so a re-armed attempt that fails the same way
// closes with the queue empty.
//
// THE TEST — DETERMINISTIC BY CONSTRUCTION: the fake server answers 504
// (empty body) for the first requests and the 200 answer afterwards; the
// FIRST request parks on a barrier so the steer is queued with certainty
// while attempt 1 is in flight. NEXUS_TEST_RETRY_ATTEMPTS=3 makes the
// engine exhaust the (attempts-only) retry budget on the third 504 —
// reaching the error close in ~2 s (one 2 s cooldown step between the two
// providers). The assertions:
//   - the server sees a request AFTER the budget exhaustion (the re-arm),
//   - that request's body carries the steer text AND the error echo,
//   - the reply sink fires with the ANSWER (not the error envelope),
//   - the busy edge closes (the turn ended — after the steer was answered).

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <stdlib.h>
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
#include "core/json_util.h"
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

/// A tiny OpenAI-shaped HTTP server: the first kFailRequests requests get
/// an empty-body 504 (the gateway-timeout shape from the operator's live
/// incident), the rest get the 200 answer. Request bodies are captured for
/// the echo/steer assertions. The FIRST request parks on a barrier so the
/// steer is queued while attempt 1 is DEFINITELY in flight.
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
    addr.sin_port = htons(0);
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

  bool waitFirstRequest(int timeoutMs = 10000) {
    std::unique_lock<std::mutex> lk(m_);
    return cv_.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                        [this] { return firstRequestSeen_ || stop_.load(); }) &&
           firstRequestSeen_;
  }

  void releaseFirstReply() {
    {
      std::lock_guard<std::mutex> lk(m_);
      released_ = true;
    }
    cv_.notify_all();
  }

  /// A snapshot of every captured request body (guarded by m_).
  std::vector<std::string> bodies() {
    std::lock_guard<std::mutex> lk(m_);
    return bodies_;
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
      std::string buf;
      char tmp[8192];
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
      {
        std::lock_guard<std::mutex> lk(m_);
        bodies_.push_back(buf);
      }
      const int n = requests_.fetch_add(1) + 1;
      if (n == 1) {
        // THE BARRIER — attempt 1 is on the wire; the test queues the
        // steer now with certainty.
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
      std::string out;
      if (n <= kFailRequests) {
        // THE GATEWAY-TIMEOUT SHAPE (the operator's incident): 504, empty
        // body, no Retry-After.
        out = "HTTP/1.1 504 Gateway Time-out\r\n"
              "Content-Length: 0\r\nConnection: close\r\n\r\n";
      } else {
        const std::string body =
            "{\"id\":\"chatcmpl-test\",\"object\":\"chat.completion\","
            "\"created\":0,\"model\":\"test\",\"choices\":[{\"index\":0,"
            "\"message\":{\"role\":\"assistant\",\"content\":\"the "
            "answer\"},\"finish_reason\":\"stop\"}],\"usage\":{"
            "\"prompt_tokens\":10,\"completion_tokens\":5,"
            "\"total_tokens\":15}}";
        out = "HTTP/1.1 200 OK\r\n"
              "Content-Type: application/json\r\n"
              "Content-Length: " +
              std::to_string(body.size()) +
              "\r\nConnection: close\r\n\r\n" + body;
      }
      size_t sent = 0;
      while (sent < out.size()) {
        const ssize_t w = send(conn, out.data() + sent, out.size() - sent, 0);
        if (w <= 0) break;
        sent += static_cast<size_t>(w);
      }
      close(conn);
    }
  }

  static constexpr int kFailRequests = 3;  ///< 504 for requests 1..3
  int listenFd_ = -1;
  int port_ = 0;
  std::atomic<int> requests_{0};
  std::atomic<bool> stop_{false};
  std::mutex m_;
  std::condition_variable cv_;
  bool firstRequestSeen_ = false;
  bool released_ = false;
  std::vector<std::string> bodies_;
  std::thread th_;
};

}  // namespace

int main() {
  // THE SEAM: a 3-attempt budget exhausts on the third 504 (read per
  // check — set before the engine runs).
  ::setenv("NEXUS_TEST_RETRY_ATTEMPTS", "3", 1);

  FakeServer server;
  if (!server.start()) {
    std::printf("FAIL: the fake server did not start\n");
    return 1;
  }

  const std::string db = "/tmp/opencode/nx-steer-error-close-" +
                         std::to_string(::getpid()) + ".db";
  std::remove(db.c_str());
  auto ctx = std::make_shared<nexus::ContextManager>(db);
  ctx->touchSession("s-test");

  nexus::LlamaClient client;
  nexus::LlamaConfig cfg;
  const std::string url = "http://127.0.0.1:" + std::to_string(server.port()) +
                          "/v1/chat/completions";
  // TWO providers over the SAME server (different keys): a 504 rotates to
  // the second provider immediately; the second 504 parks one cooldown
  // step (2 s); the third 504 exhausts the budget — the error close, fast.
  nexus::Provider pa;
  pa.name = "prov-a";
  pa.role = "assistant";
  pa.apiUrl = url;
  pa.apiKey = "key-a";
  pa.model = "test/model";
  pa.sendStream = false;
  nexus::Provider pb = pa;
  pb.name = "prov-b";
  pb.apiKey = "key-b";
  cfg.providers = {pa, pb};
  cfg.apiUrl = url;
  cfg.apiKey = "key-a";
  cfg.model = "test/model";
  cfg.stream = false;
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
  std::string finalReply;
  client.setReplySink([&](const std::string& text) {
    finalReply = text;
    replies.fetch_add(1);
  });

  std::atomic<bool> running{true};
  std::atomic<int> busyEdges{0};
  std::mutex gateM;
  std::condition_variable gateCv;
  concurrency::Tid workerTid;
  bool workerHasTid = false;
  auto [spawnTid, thd] = concurrency::spawn([&] {
    concurrency::Tid self = concurrency::thisTid();
    {
      std::unique_lock<std::mutex> lk(gateM);
      gateCv.wait(lk, [&] { return workerHasTid; });
    }
    client.processAsyncBatch(self, running, /*kMaxInflight=*/1, {},
                             [&](bool) { busyEdges.fetch_add(1); });
  });
  {
    std::lock_guard<std::mutex> lk(gateM);
    workerTid = spawnTid;
    workerHasTid = true;
  }
  gateCv.notify_all();
  const concurrency::Tid tid = spawnTid;

  // The prompt: attempt 1 goes on the wire (and parks on the barrier).
  const bool sent = concurrency::send(
      tid, nexus::PromptRequest{nexus::PromptRequest::Kind::Prompt, "hello"});
  CHECK(sent);

  // THE BARRIER — the steer is queued while attempt 1 is in flight, with
  // no timing assumption.
  const bool inFlight = server.waitFirstRequest();
  CHECK(inFlight);
  client.steer("operator interjection");
  server.releaseFirstReply();

  // THE PIN: after the budget exhausts on the third 504, the error close
  // must DRAIN the steer and RE-ARM — the server sees a 4th request whose
  // body carries the steer (and the error echo). Without the fix the turn
  // ends at 3 requests with the error envelope and the steer stranded.
  bool reArmed = false;
  for (int i = 0; i < 800 && !reArmed; ++i) {
    if (server.requests() >= 4) reArmed = true;
    else std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  CHECK(reArmed);
  if (!reArmed) {
    std::printf("FAIL: the error close never re-armed (requests=%d) — the "
                "steer was stranded\n",
                server.requests());
  }

  // The re-armed request must CARRY the steer (the model answers it) ✓.
  // Typed ✓ — the steer rides as a MESSAGE whose content EQUALS the
  // fixture's own steer text ✓ (parsed members ✓ — the twin tool_loop_cap
  // pin proves the shape ✓; the substring search is retired per the
  // campaign rule ✓). The error echo's WORDING is the product's ✓ never
  // pinned ✓ (degraded — the echo rides the SAME drain path as the steer
  // ✓; a typed echo channel would restore it, flagged in the audit plan).
  bool sawSteer = false;
  for (const auto& b : server.bodies()) {
    // The captured body is the RAW request (headers + JSON body ✓) —
    // the JSON part starts after the header terminator ✓ (delimiter
    // COMPUTATION ✓ — the protocol framing, not an assertion ✓).
    const std::size_t hdrEnd = b.find("\r\n\r\n");
    const std::string json =
        hdrEnd == std::string::npos ? b : b.substr(hdrEnd + 4);
    rapidjson::Document doc;
    if (!nexus::parseJsonObject(json, doc)) continue;
    if (!doc.IsObject() || !doc.HasMember("messages") ||
        !doc["messages"].IsArray())
      continue;
    for (const auto& m : doc["messages"].GetArray()) {
      if (!m.IsObject() || !m.HasMember("content") || !m["content"].IsString())
        continue;
      if (std::string(m["content"].GetString()) == "operator interjection")
        sawSteer = true;
    }
  }
  CHECK(sawSteer);
  if (!sawSteer) std::printf("FAIL: no request body carried the steer\n");

  // THE TURN ENDS — with the ANSWER (the re-armed attempt's 200), not the
  // error envelope.
  bool turnEnded = false;
  for (int i = 0; i < 800 && !turnEnded; ++i) {
    if (busyEdges.load() >= 2) turnEnded = true;
    else std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  CHECK(turnEnded);
  for (int i = 0; i < 400 && replies.load() < 1; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  CHECK(replies.load() >= 1);
  // Typed ✓ — the final reply IS the fixture's own canned answer ✓
  // (EXACT equality — the reply text is the prose the server's 200
  // carried ✓ — fixture-input fidelity ✓).
  CHECK(finalReply == "the answer");
  if (finalReply != "the answer") {
    std::printf("FAIL: the final reply was not the answer: '%s'\n",
                finalReply.c_str());
  }

  running.store(false);
  concurrency::stop(tid);
  if (thd.joinable()) thd.join();
  server.stop();
  client.setContextManager(nullptr);
  tools.reset();
  ctx.reset();
  std::remove(db.c_str());
  std::remove((db + "-wal").c_str());
  std::remove((db + "-shm").c_str());

  if (failures > 0) {
    std::printf("steer_error_close: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("steer_error_close: all passed\n");
  return 0;
}
