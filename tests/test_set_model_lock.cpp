// THE CATALOG RESOLVE MUST NOT HOLD mutex_ (the 2026-12-15 audit, P1 #3).
//
// THE DEFECT: LlamaClient::setModel (called from the model picker on the
// UI thread) held mutex_ across resolveCatalogForModel — a BLOCKING
// network fetch (models.dev, up to the 25 s single-flight wait on a
// refresh). Picking a model missing from the local catalog froze the UI
// for the fetch's duration AND blocked the worker from taking the lock
// (the in-flight turn's usage was not recorded until the fetch returned).
// AGENTS.md's contract is explicit: curl/network calls must not be made
// while holding LlamaClient::mutex_.
//
// THE FIX: a resolver SEAM (setCatalogResolver — the same member-hook
// pattern as the sinks) + snapshot/release/resolve/re-acquire in setModel,
// with a model-changed re-check after the gap (a concurrent setModel for a
// DIFFERENT model must win: the stale resolution is dropped, its state
// reset is not re-applied over the winner's).
//
// THE PINS (deterministic — the fake resolver is a condition-variable
// barrier, the same construction test_steer_rearm uses):
//   1. CONTENTION: while the resolver is BLOCKED inside setModel, the
//      test's try_lock on the client's mutex_ SUCCEEDS — the lock is NOT
//      held across the resolve. (Before the fix this try_lock times out:
//      setModel holds the lock for the resolver's whole duration.)
//   2. COMPLETION: after the resolver returns, the resolved window is
//      installed (getMaxContextTokens reflects the resolver's value).
//   3. THE RE-CHECK: setModel(A) parked in the resolver; setModel(B)
//      completes; A's resolver returns → A must NOT clobber B — the
//      model stays B and A's window is not installed over B's.
//
// Thread-safe seams only; no network, no TUI (loopback-free — the fake
// resolver never touches curl).

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/llama_client.h"

namespace {

int failures = 0;

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

/// A controllable fake resolver: parks the CALLING thread (setModel's)
/// on the barrier until released, then returns the scripted window.
struct GateResolver {
  std::mutex m;
  std::condition_variable cv;
  bool entered = false;
  bool release = false;
  long long window = 40000;
  std::atomic<int> calls{0};
  std::string lastModel;

  long long resolve(const std::string& model, const std::string&) {
    ++calls;
    {
      std::lock_guard<std::mutex> lk(m);
      lastModel = model;
      entered = true;
    }
    cv.notify_all();
    std::unique_lock<std::mutex> lk(m);
    cv.wait(lk, [&] { return release; });
    return window;
  }

  bool waitEntered(int ms) {
    std::unique_lock<std::mutex> lk(m);
    return cv.wait_for(lk, std::chrono::milliseconds(ms),
                       [&] { return entered; });
  }

  void letGo() {
    {
      std::lock_guard<std::mutex> lk(m);
      release = true;
    }
    cv.notify_all();
  }
};

nexus::LlamaConfig baseConfig() {
  nexus::LlamaConfig cfg;
  cfg.apiUrl = "http://127.0.0.1:9/v1/chat/completions";  // never dialed
  cfg.apiKey = "test";
  cfg.model = "model-a";
  // NO explicit window: the precedence is pool floor → explicit
  // inference.max_context_tokens → catalog — an explicit value would
  // outrank the resolver BY DESIGN, and these pins verify the RESOLVER's
  // value installs (the no-pool, no-override path).
  cfg.memoryCapture = false;
  return cfg;
}

void test_resolve_does_not_hold_mutex() {
  nexus::LlamaClient client;
  client.init(baseConfig());

  GateResolver gate;
  client.setCatalogResolver(
      [&gate](const std::string& model, const std::string& provider) {
        return gate.resolve(model, provider);
      });

  // setModel on a worker thread: it must PARK INSIDE the resolver while
  // the mutex_ stays FREE.
  std::thread worker([&] { client.setModel("model-a"); });

  CHECK(gate.waitEntered(5000) && "the resolver must be reached");
  // THE PIN: the lock is free WHILE the resolver is parked. try_lock is
  // itself the probe (a successful try_lock both proves it and frees it).
  bool acquired = false;
  for (int i = 0; i < 50 && !acquired; ++i) {
    acquired = client.tryLockMutexForTest();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(acquired &&
        "mutex_ must NOT be held across the (blocking) catalog resolve");
  if (acquired) client.unlockMutexForTest();

  gate.letGo();
  worker.join();
  CHECK(gate.calls.load() == 1);
}

void test_resolution_installs_after_release() {
  nexus::LlamaClient client;
  client.init(baseConfig());

  GateResolver gate;
  gate.window = 131072;
  client.setCatalogResolver(
      [&gate](const std::string&, const std::string&) {
        return gate.resolve("", "");
      });

  std::thread worker([&] { client.setModel("model-b"); });
  CHECK(gate.waitEntered(5000));
  gate.letGo();
  worker.join();
  // THE PIN: the resolver's window is what ships.
  CHECK(client.getMaxContextTokens() == 131072);
  CHECK(client.getModel() == "model-b");
}

void test_stale_resolution_does_not_clobber_newer_model() {
  nexus::LlamaClient client;
  client.init(baseConfig());

  // The resolver blocks for A, then for B; each release hands back that
  // call's scripted window (A: 4096, B: 262144).
  struct SeqGate {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::string> entered;
    std::vector<long long> windows;
    std::size_t released = 0;
  } gate;
  gate.windows = {4096, 262144};

  std::atomic<int> calls{0};
  client.setCatalogResolver(
      [&](const std::string& model, const std::string&) {
        int idx;
        {
          std::lock_guard<std::mutex> lk(gate.m);
          gate.entered.push_back(model);
          idx = (int)gate.entered.size() - 1;
        }
        gate.cv.notify_all();
        // Wait until THIS call is released (release them in order).
        std::unique_lock<std::mutex> lk(gate.m);
        gate.cv.wait(lk, [&] { return gate.released > (std::size_t)idx; });
        return gate.windows[(std::size_t)idx];
      });

  // A first, THEN B — A parks in the resolver, B parks behind it.
  std::thread workerA([&] { client.setModel("model-a"); });
  {
    std::unique_lock<std::mutex> lk(gate.m);
    gate.cv.wait_for(lk, std::chrono::milliseconds(5000),
                     [&] { return gate.entered.size() >= 1; });
  }
  std::thread workerB([&] { client.setModel("model-b"); });
  {
    std::unique_lock<std::mutex> lk(gate.m);
    gate.cv.wait_for(lk, std::chrono::milliseconds(5000),
                     [&] { return gate.entered.size() >= 2; });
  }
  // Release B first: it completes and installs the B window.
  {
    std::lock_guard<std::mutex> lk(gate.m);
    gate.released = 2;  // B (index 1) released; A (index 0) released too
  }
  gate.cv.notify_all();
  workerB.join();
  workerA.join();

  // THE PIN: B wins. The model is B; the window is B's (262144), NOT A's
  // 4096 — A's post-gap install is suppressed by the model-changed
  // re-check.
  CHECK(client.getModel() == "model-b");
  CHECK(client.getMaxContextTokens() == 262144);
}

}  // namespace

int main() {
  test_resolve_does_not_hold_mutex();
  test_resolution_installs_after_release();
  test_stale_resolution_does_not_clobber_newer_model();
  if (failures) {
    std::printf("set_model_lock: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("set_model_lock: all passed\n");
  return 0;
}
