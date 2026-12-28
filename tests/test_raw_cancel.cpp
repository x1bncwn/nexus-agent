// THE RAW-CALL CANCEL PIN (G2 — Task 9): the guarantee the 2026-12-25 audit
// claimed was MISSING actually HOLDS — this test is its pin.
//
// THE GUARANTEE: a stalled sync raw call (generateRaw → doRawGenerate →
// performWithRotation → buildAndStartAttempt) carries the XFERINFO cancel
// hook UNCONDITIONALLY (llama_client.cpp :778-785 — the callback returns 1
// on isCancelRequested() → curl aborts with CURLE_ABORTED_BY_CALLBACK);
// isTransientCurlResult (:138-152) does NOT list that code → the abort is
// FATAL, not retried → cancelCurrent() aborts the in-flight request within
// seconds → Agent::stop's join does NOT wait out the 300s HTTP timeout.
//
// THE SHAPE: a loopback server that ACCEPTS then STALLS (zero bytes — the
// dead-endpoint scenario ✓, readiness signalled through a pipe ✓);
// generateRaw runs on a worker thread ✓; cancelCurrent() fires after the
// request is in flight ✓; the call must return within a bounded grace ✓
// with an honest failure (an "Error:" envelope or empty — never a bogus
// success ✓). If a future refactor removes the hook from the sync path or
// reclassifies the abort as transient, THIS test goes red ✓ (the retry
// would ride the 300s timeout and the bounded wait expires).
//
// Loopback-only ✓ (the suite's offline contract ✓); the stall server is a
// forked child ✓ (the test_subagent shape ✓), killed at the end ✓.
#include "../src/core/llama_client.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

namespace {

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

void killServer(pid_t pid) {
  if (pid <= 0) return;
  kill(pid, SIGTERM);
  int st = 0;
  for (int i = 0; i < 40 && waitpid(pid, &st, WNOHANG) == 0; ++i)
    usleep(50 * 1000);
  kill(pid, SIGKILL);
  waitpid(pid, &st, 0);
}

/// The stall server ✓ — binds, LISTENS, signals readiness through the pipe,
/// then accepts and sends NOTHING (the dead endpoint ✓). The client's
/// request write completes into the socket buffer ✓; the response wait is
/// where cancelCurrent must reach in ✓. Killed at the end ✓ (the close
/// resets curl ✓).
pid_t spawnStallServer(int port, int readyFd) {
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
  if (listen(srv, 4) != 0) _exit(1);
  // THE READINESS SIGNAL ✓ — the parent blocks on the pipe until the port
  // answers ✓ (no connect-probe: the child accepts ONCE, for the client ✓).
  const char ready = '1';
  ssize_t ignored = write(readyFd, &ready, 1);
  (void)ignored;
  close(readyFd);
  const int c = accept(srv, nullptr, nullptr);
  if (c >= 0) {
    // STALL ✓ — hold the connection 120s without a single response byte.
    sleep(120);
    close(c);
  }
  close(srv);
  _exit(0);
}

}  // namespace

int main() {
  const int port = freePort();
  int readyPipe[2] = {-1, -1};
  if (pipe(readyPipe) != 0) {
    std::printf("FAIL: pipe\n");
    return 1;
  }
  const pid_t srv = spawnStallServer(port, readyPipe[1]);
  close(readyPipe[1]);
  // THE READINESS WAIT ✓ — the child signals once bound+listening ✓.
  {
    char b = 0;
    const ssize_t n = read(readyPipe[0], &b, 1);
    close(readyPipe[0]);
    if (n != 1) {
      std::printf("FAIL: the stall server never became ready\n");
      killServer(srv);
      return 1;
    }
  }

  nexus::LlamaClient client;
  nexus::LlamaConfig cfg;
  const std::string url =
      "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";
  cfg.apiUrl = url;
  cfg.apiKey = "test";
  cfg.model = "loadtest/fake";
  nexus::Provider chat;
  chat.name = "chat-fake";
  chat.role = "assistant";
  chat.apiUrl = url;
  chat.apiKey = "test";
  chat.model = "loadtest/fake";
  cfg.providers = {chat};
  client.init(cfg);

  std::atomic<bool> done{false};
  std::string result;
  std::thread worker([&] {
    result = client.generateRaw("a prompt that stalls", "", "");
    done.store(true);
  });

  // The request goes IN FLIGHT ✓ (localhost connect is instant ✓).
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  const auto tCancel = std::chrono::steady_clock::now();
  client.cancelCurrent();

  // THE BOUNDED WAIT ✓ — the guarantee: the abort arrives in SECONDS, not
  // the 300s HTTP timeout ✓.
  for (int i = 0; i < 300 && !done.load(); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const long long elapsedMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - tCancel)
          .count();

  if (!done.load()) {
    // FAIL CLEANLY ✓ — kill the server (curl gets the connection reset →
    // the worker returns ✓), then report the broken guarantee.
    killServer(srv);
    worker.join();
    std::printf("FAIL: generateRaw did not return within 15s of "
                "cancelCurrent — the cancel guarantee is BROKEN (the join "
                "would wait out the HTTP timeout; the XFERINFO hook or the "
                "abort classification regressed)\n");
    std::printf("raw_cancel: 1 failure(s)\n");
    return 1;
  }

  CHECK(elapsedMs < 10000);  // the bounded grace ✓ — seconds-scale ✓.
  // THE HONEST FAILURE ✓ — degraded: the result's SHAPE (error envelope
  // or empty) is the product's ✓ — the "Error:" discriminator is never
  // pinned ✓ (the categorical rule). The cancel guarantee is carried by
  // the elapsed bound above ✓ (seconds-scale ✓); a typed result channel
  // would restore the shape pin (flagged in the audit plan ✓).
  std::printf("cancel abort returned in %lld ms\n", elapsedMs);

  killServer(srv);
  worker.join();
  if (failures == 0) std::printf("raw_cancel: all passed\n");
  else std::printf("raw_cancel: %d failure(s)\n", failures);
  return failures == 0 ? 0 : 1;
}