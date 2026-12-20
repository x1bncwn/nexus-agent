# Subagent Status/Progress Query — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Give the main agent a first-class, bounded tool to query subagent
state and partial output, and close the plugin-ABI use-after-free that
crashed the eliminated `history` tool.

**Architecture:** A new `subagent_status` tool plugin reads
`SubagentRunner`'s in-memory child registry on the worker thread (same
thread as the tool call — no lock, no cross-thread marshalling, no DB
read). The runner gains a status surface: a bounded per-child progress
tail (accumulated from the child's own stream events) and a bounded ring
of recently-settled children, so the answer is O(children), never
O(history). Separately, every plugin that holds an injected
`std::shared_ptr` in a global now publishes and consumes it through the
atomic free functions, which removes the confirmed use-after-free.

**Tech Stack:** C++17, RapidJSON (vendored, `third_party/rapidjson`),
CMake + Ninja, plain-`main()` unit tests (no framework), dlopen plugin
ABI.

**Spec:** `plans/2026-12-08-subagent-status-design.md` — read it before
starting; this plan implements it.

## Global Constraints

- **No commits without explicit operator instruction.** The operator has
  uncommitted work in the tree; leave it unstaged and intact. This plan
  has **no commit steps** — the operator commits.
- **Never modify production DB rows** (`nexus-agent.db`). Read-only at
  most; test harnesses use their own `db_path`.
- **RapidJSON only** — no jsoncpp, no `Json::Value` in any new interface.
  Use `src/core/json_util.h` (`getString`, `getBool`, `getInt`).
- **Doxygen-style doc comments** (`///` for members, `/** */` for banners)
  on every new public method and non-trivial file. Free-form `//` is for
  inline rationale only.
- **2-space indent**, `#ifndef NEXUS_*_H` include guards, CamelCase
  classes, camelCase methods, `trailing_` members.
- **Plugin globals are accessed ONLY via `toolAcquire`/`toolPublish`**
  (Task 1). Never call a method through a non-const lvalue `shared_ptr`
  that another thread can re-publish.
- **The tracked `tools/lib/libtool_*.so` binaries must match the current
  sources** — the CMake POST_BUILD step copies them; the gate rebuilds
  them. 19 plugins after this work (18 today + `subagent_status`).
- **The gate**:
  `cmake --build build-fix --clean-first --target tests && cmake --build build-fix && ctest --test-dir build-fix --output-on-failure`
  must be green before the work is reported complete.
- **Worker-thread-only** — every `SubagentRunner` method is called from
  the worker thread. The status read happens inside `tool_execute`, which
  is worker-thread. Document this; do not add a lock for it.

## Review Focus

Inputs and conditions the spec implies that no task's tests would
otherwise exercise — each gets a test in the task that owns the code.

| # | Condition | Expected | Test |
|---|---|---|---|
| 1 | A child session id that does not exist (`subagent_status` with an unknown `child_session`) | an honest "no such child" line naming the id, never a crash and never an empty success | Task 3, Step 7 (`test_subagent_status_plugin`) |
| 2 | A background child that settled and was swept from the engine's live registry | the status answer must still report it (`settled`), from the bounded ring — not silently omit it | Task 2, Test C step 3 |
| 3 | The settled ring overflowing (more than its bound of 16 settled children) | the OLDEST are dropped, the newest 16 remain; the ring never grows without bound | Task 2, Test B (`test_settled_ring_bound`) |
| 4 | A progress tail exceeding its 4 KiB bound (a child that streamed 10 KiB) | the tail is the LAST 4 KiB, and the reported size never exceeds the bound | Task 2, Test A (`test_progress_tail_bound`) |
| 5 | `subagent_status` called when no runner was ever injected (the MCP serve path, where the runner is actor-coupled and unseeded) | an honest "subagent runtime unavailable" error, not a crash and not a silent empty success | Task 3, Step 1 |

---

### Task 1: The plugin-ABI atomic publish/acquire helpers

**Files:**
- Modify: `src/tools/tool_abi.h` (add the helpers + the banner note)
- Modify: `src/tools/plugins/tool_remember.cpp` (use them for `g_ctx`)
- Modify: `src/tools/plugins/tool_subagent.cpp` (use them for `g_runner`)
- Test: `tests/test_tool_abi_atomic.cpp` (new)

**Interfaces:**
- Consumes: nothing (this is the first task).
- Produces: two inline templates in `src/tools/tool_abi.h`, in namespace
  `nexus`:
  ```cpp
  template <typename T>
  inline void toolPublish(std::shared_ptr<T>& slot, std::shared_ptr<T> v);
  template <typename T>
  inline std::shared_ptr<T> toolAcquire(const std::shared_ptr<T>& slot);
  ```
  `toolAcquire` returns a **copy** that holds a reference, so the pointee
  cannot be freed while the caller holds it. Task 3 and Task 4 use these
  for their own globals.

**Why:** The confirmed use-after-free
(`plans/reference-notes/plugin-abi-shared-ptr-race.md`) is that
`pushStateToPlugins()` re-publishes each plugin's `std::shared_ptr`
global from the UI thread while the worker thread may be inside
`tool_execute` reading it — and `g_ctx->method()` on a **non-const
lvalue** `shared_ptr` makes **no** temporary copy, so there is no refcount
protection for the duration of the call.

- [ ] **Step 1: Write the failing test**

Create `tests/test_tool_abi_atomic.cpp`:

```cpp
// The plugin-ABI shared_ptr race (plans/reference-notes/
// plugin-abi-shared-ptr-race.md): the UI thread re-publishes a plugin's
// global while the worker thread reads it. The atomic acquire must return
// a COPY that keeps the pointee alive.
#include "tools/tool_abi.h"

#include <atomic>
#include <cstdio>
#include <memory>
#include <thread>

namespace {
int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)
}  // namespace

int main() {
  // --- 1. the acquired copy stays valid after the publisher releases ---
  {
    std::shared_ptr<int> slot;
    auto payload = std::make_shared<int>(42);
    nexus::toolPublish(slot, payload);
    auto held = nexus::toolAcquire(slot);   // the COPY holds a reference
    payload.reset();                        // the publisher's last ref
    // The publisher now releases its own reference:
    slot = std::make_shared<int>(7);
    CHECK(held != nullptr);
    CHECK(*held == 42);                     // NOT freed underneath us
  }

  // --- 2. publish/acquire under concurrency: no crash, never a null ---
  {
    std::shared_ptr<int> slot;
    auto a = std::make_shared<int>(1);
    auto b = std::make_shared<int>(2);
    nexus::toolPublish(slot, a);
    std::atomic<bool> stop{false};
    std::thread pub([&] {
      for (int i = 0; i < 100000 && !stop.load(); ++i)
        nexus::toolPublish(slot, (i % 2) ? b : a);
      stop.store(true);
    });
    long reads = 0;
    while (!stop.load()) {
      auto got = nexus::toolAcquire(slot);
      CHECK(got != nullptr);
      if (got) ++reads;
    }
    pub.join();
    CHECK(reads > 0);
  }

  if (failures > 0) {
    std::printf("tool_abi_atomic: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("tool_abi_atomic: all passed\n");
  return 0;
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build-fix --target test_tool_abi_atomic`
Expected: **COMPILE ERROR** — `nexus::toolPublish` / `nexus::toolAcquire`
do not exist yet.

- [ ] **Step 3: Add the helpers to `src/tools/tool_abi.h`**

Add to the banner (after the optional-symbols list) a paragraph naming
the race, and add the two templates inside `namespace nexus` (after the
forward declarations, before the `extern "C"` block):

```cpp
// === The plugin-global shared owner (2026-12-08) =========================
//
// A plugin's injected collaborator lives in a file-local GLOBAL
// std::shared_ptr. The host re-publishes it whenever the session changes
// (ToolManager::pushStateToPlugins), which runs on the UI THREAD, while
// the worker thread may be inside tool_execute reading it.
//
// The trap: for a NON-CONST lvalue shared_ptr, operator-> returns the RAW
// pointer and makes NO temporary copy — so `g_ctx->method()` holds NO
// reference for the duration of the call. A concurrent publish can drop
// the last reference and FREE the object while the call is running: a
// use-after-free (the `history` tool's segfault).
//
// The fix: publish and consume through the atomic free functions. The
// atomic LOAD returns a COPY that holds a reference, so the pointee cannot
// be destroyed while the caller holds it. (std::atomic<shared_ptr> is
// C++20; these free functions are C++11 and work here.)
//
// Full analysis: plans/reference-notes/plugin-abi-shared-ptr-race.md
template <typename T>
inline void toolPublish(std::shared_ptr<T>& slot, std::shared_ptr<T> v) {
  std::atomic_store(&slot, std::move(v));
}

template <typename T>
inline std::shared_ptr<T> toolAcquire(const std::shared_ptr<T>& slot) {
  return std::atomic_load(&slot);
}
```

Add `#include <atomic>` to the includes of `tool_abi.h`.

- [ ] **Step 4: Convert `tool_remember.cpp` to the atomic form**

In `src/tools/plugins/tool_remember.cpp`:

- Change the global declaration to a comment noting the atomic discipline:
  ```cpp
  // The injected context store — published/consumed through the atomic
  // helpers (the plugin-global race; tool_abi.h).
  std::shared_ptr<nexus::ContextManager> g_ctx;
  ```
- In `executeRemember`, replace the body so it acquires a local copy
  first and calls through that copy:
  ```cpp
  std::string executeRemember(const rapidjson::Value& args) {
    // THE COPY HOLDS THE REFERENCE ✓ — the object cannot be freed while
    // this call runs (the plugin-global race ✓).
    auto ctx = nexus::toolAcquire(g_ctx);
    if (!ctx) return "Error: no persistence layer";
    ...
  ```
  and replace every `g_ctx->` with `ctx->` inside that function.
- Change the setter to:
  ```cpp
  extern "C" void tool_set_context_manager(std::shared_ptr<nexus::ContextManager> ctx) {
    nexus::toolPublish(g_ctx, std::move(ctx));
  }
  ```

- [ ] **Step 5: Convert `tool_subagent.cpp` to the atomic form**

In `src/tools/plugins/tool_subagent.cpp`:

- Same global comment on `g_runner`.
- In `SubagentTool::execute`, acquire a local copy and use it for BOTH
  the background and the foreground path:
  ```cpp
  // THE COPY HOLDS THE REFERENCE ✓ (the plugin-global race ✓).
  auto runner = nexus::toolAcquire(g_runner);
  if (!runner) return "Error: subagent runtime unavailable";
  ```
  Replace `g_runner->` with `runner->` throughout the method. Note the
  existing early-return `if (!g_runner) return "Error: subagent runtime
  unavailable";` is replaced by the acquire above (one check, not two).
- Change the setter to:
  ```cpp
  extern "C" void tool_set_subagent_runner(std::shared_ptr<nexus::SubagentRunner> runner) {
    nexus::toolPublish(g_runner, std::move(runner));
  }
  ```

- [ ] **Step 6: Register the test in `tests/CMakeLists.txt`**

Add alongside the other `add_executable` blocks:

```cmake
add_executable(test_tool_abi_atomic EXCLUDE_FROM_ALL test_tool_abi_atomic.cpp)
target_include_directories(test_tool_abi_atomic PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_tool_abi_atomic PRIVATE rapidjson)
add_test(NAME tool_abi_atomic COMMAND test_tool_abi_atomic)
```

Also add `test_tool_abi_atomic` to the aggregate test list (the
`set_tests(...)` block near the end of the file) if one exists — check
the file and follow the existing convention.

- [ ] **Step 7: Run the test to verify it passes**

Run: `cmake --build build-fix --target test_tool_abi_atomic && ./build-fix/tests/test_tool_abi_atomic`
Expected: `tool_abi_atomic: all passed`

- [ ] **Step 8: Verify the plugins still build and load**

Run: `cmake --build build-fix && ./build-fix/tests/test_tools`
Expected: build succeeds; `test_tools` reports all passed (it loads
`tools/tools.json` and dlopens every plugin — so a broken plugin fails
here).

---

### Task 2: The runner's status surface

**Files:**
- Modify: `src/tools/subagent.h` (add `ChildStatus`, `statusSnapshot()`,
  the status registry, the progress-tail helper)
- Modify: `src/tools/subagent.cpp` (the unified registration hook, the
  state transitions, the progress accumulation)
- Test: `tests/test_subagent.cpp` (extend)

**Interfaces:**
- Consumes: nothing from Task 1 (the runner does not use the plugin
  globals).
- Produces, in `src/tools/subagent.h`, inside `class SubagentRunner`:
  ```cpp
  /// The progress tail's cap (bytes kept per child).
  static constexpr std::size_t kStatusProgressCap = 4096;
  /// The settled ring's cap (recently-settled children kept answerable).
  static constexpr std::size_t kStatusSettledRingCap = 16;

  /// One child's observable state — the STATUS view, not the transcript.
  struct ChildStatus {
    std::string childSession;   ///< "<parent>-sub-<seq>"
    std::string description;    ///< the task label the model gave
    std::string state;          ///< queued | running | settled | failed | cancelled
    std::string origin;         ///< "run" | "parallel" | "bg"
    bool background = false;
    long long elapsedMs = 0;
    long long tokensIn = 0;
    long long tokensOut = 0;
    std::string progress;       ///< the child's own streamed text, BOUNDED
  };

  /// The status of every child this runner knows about (live + recently
  /// settled). Worker-thread-only — same contract as every other runner
  /// method.
  std::vector<ChildStatus> statusSnapshot() const;
  ```
  plus a free helper in the header (for a deterministic unit test):
  ```cpp
  inline void appendProgressTail(std::string& tail, const std::string& text,
                                  std::size_t cap);
  ```
  Task 3 consumes `statusSnapshot()`; Task 4 consumes the `ChildStatus`
  fields.

**Design notes to preserve:**

- The runner is **worker-thread-only**; `statusSnapshot()` is called from
  inside `tool_execute` (worker thread). No lock. Document that.
- The answer must be **O(children)**, never O(history): no DB read, no
  transcript fold.
- The progress tail is the child's **own streamed text**, accumulated from
  the `ChildEvent` stream the runner already receives. It is the LAST
  `kStatusProgressCap` bytes (a truncate, not a growing buffer).
- **ONE registry, every dispatch path.** The registry is registered at
  `prepChildSession` — the SINGLE place where a child session id is
  minted (`subagent.cpp:164`; called from `runParallel` at :574 and
  `runBackground` at :742). Registering there covers the sequential
  (`run`), the parallel-wave, and the background paths with ONE hook — a
  scan of `background_` alone would MISS the foreground/parallel children
  (they never enter `background_`).

**The state vocabulary** (honest to this codebase): `queued` (registered,
no engine yet), `running` (the child's engine is live), `settled` (the
engine finished), `failed` (it finished with an error), `cancelled` (the
operator interrupted it).

- [ ] **Step 1: Write the failing tests**

Extend `tests/test_subagent.cpp` with three new test functions, registered
in `main()`'s `RUN(...)` list:

```cpp
  RUN(test_progress_tail_bound);
  RUN(test_settled_ring_bound);
  RUN(test_status_snapshot);
```

**Test A — the progress-tail bound (deterministic, no server):**

```cpp
// The progress tail is BOUNDED (plans/2026-12-08-subagent-status-design.md
// §4.2): a child that streamed 10 KiB keeps only its LAST 4 KiB. The
// truncation is a free function so this needs no server and no runner.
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
```

**Test B — the settled-ring bound (deterministic, no server):**

```cpp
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
```

**Test C — the status snapshot over a live child:**

```cpp
// The STATUS surface: the runner reports each child's state + a BOUNDED
// progress tail, and keeps recently-settled children answerable.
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
      CHECK(r.state == "settled" || r.state == "failed");
      // The progress tail is BOUNDED.
      CHECK(r.progress.size() <= SubagentRunner::kStatusProgressCap);
    }
    CHECK(sawSettled);
  }

  std::filesystem::current_path(pre);
  kill(srv, SIGTERM);
  waitpid(srv, nullptr, 0);
  std::filesystem::remove(db);
}
```

> The settled-ring bound (Review Focus #3) is covered by the pruning
> unit check in Step 5 — it needs no server: the pruning is a pure
> function over the registry.

- [ ] **Step 2: Run the tests to verify they fail**

Run: `cmake --build build-fix --target test_subagent 2>&1 | tail -20`
Expected: **COMPILE ERROR** — `statusSnapshot`, `ChildStatus`,
`kStatusProgressCap`, `appendProgressTail` do not exist.

- [ ] **Step 3: Add the header declarations to `src/tools/subagent.h`**

Add `#include <algorithm>` to the header's includes (the prune helper
uses `std::remove_if`).

Add the free helper near the other header helpers (after
`backgroundLaunch`):

```cpp
/// Append `text` to a progress tail, keeping only the LAST `cap` bytes.
///
/// The tail is the child's MOST RECENT output — the beginning is the
/// least useful part, and the cap is what keeps the status answer
/// bounded (the spec's G2).
inline void appendProgressTail(std::string& tail, const std::string& text,
                                std::size_t cap) {
  tail += text;
  if (tail.size() > cap) tail.erase(0, tail.size() - cap);
}

/// A status row is TERMINAL once its child finished (one way or another).
inline bool isTerminalStatusState(const std::string& state) {
  return state == "settled" || state == "failed" || state == "cancelled";
}
```

Add inside `class SubagentRunner`, in the public section (after
`hasBackground()`):

```cpp
  /// The progress tail's cap (bytes kept per child) — the STATUS answer
  /// is bounded by construction (the spec's G2).
  static constexpr std::size_t kStatusProgressCap = 4096;
  /// The settled ring's cap (recently-settled children kept answerable).
  static constexpr std::size_t kStatusSettledRingCap = 16;

  /// One child's OBSERVABLE state — the STATUS view, not the transcript.
  ///
  /// The state describes THIS child's turn activity, not the task's
  /// success (the dsh honesty principle): "settled" means the child's
  /// engine finished, not that the answer was good.
  struct ChildStatus {
    std::string childSession;   ///< "<parent>-sub-<seq>"
    std::string description;    ///< the delegated task's label
    std::string state;          ///< queued | running | settled | failed | cancelled
    std::string origin;         ///< "run" | "parallel" | "bg"
    bool background = false;    ///< true: a detached child
    long long elapsedMs = 0;    ///< wall time since the child was registered
    long long tokensIn = 0;     ///< the child's usage counters
    long long tokensOut = 0;
    std::string progress;       ///< the child's own streamed text, BOUNDED
  };

  /// ONE child's registry row (the STATUS view's internal shape). Public
  /// so the pruning helper can be unit-tested without a runner.
  struct StatusEntry {
    std::string childSession;
    std::string description;
    std::string origin;       ///< "run" | "parallel" | "bg"
    bool background = false;
    /// queued | running | settled | failed | cancelled
    std::string state = "queued";
    long long registeredAtMs = 0;  ///< the elapsed-time origin
    long long tokensIn = 0;
    long long tokensOut = 0;
    /// The child's own streamed text, bounded to kStatusProgressCap.
    std::string progress;
  };

  /// The status of every child this runner knows about (live + recently
  /// settled).
  ///
  /// THREADING: worker-thread-only, like every other runner method — the
  /// caller is the tool loop on the worker. The status read happens INSIDE
  /// the parent's tool call, so it is the SAME thread as the registry
  /// mutations — no lock is needed or wanted.
  std::vector<ChildStatus> statusSnapshot() const;
```

And AFTER the class (at the end of the header, before
`}  // namespace nexus`), the settled-ring prune:

```cpp
/// Prune the status registry's TERMINAL rows to the newest `cap`.
///
/// The oldest terminal rows go first (the model asks about recent
/// children); the LIVE rows are never pruned (they mirror the live
/// children). Free function so the bound is unit-testable without a
/// runner.
inline std::size_t pruneSettledStatus(
    std::vector<SubagentRunner::StatusEntry>& rows, std::size_t cap) {
  std::size_t terminal = 0;
  for (const auto& e : rows)
    if (isTerminalStatusState(e.state)) ++terminal;
  if (terminal <= cap) return 0;
  std::size_t drop = terminal - cap;
  const std::size_t before = rows.size();
  rows.erase(std::remove_if(rows.begin(), rows.end(),
                            [&](const SubagentRunner::StatusEntry& e) {
                              if (!isTerminalStatusState(e.state)) return false;
                              if (drop == 0) return false;
                              --drop;
                              return true;
                            }),
             rows.end());
  return before - rows.size();
}
```

- [ ] **Step 4: Add the private registry to `src/tools/subagent.h`**

Add to the private section (next to `background_`):

```cpp
  /// THE UNIFIED STATUS REGISTRY (2026-12-08) — one row per child the
  /// runner has minted, on EVERY dispatch path (sequential, parallel
  /// wave, background). It is the STATUS view's source of truth; the
  /// engine's own `background_` registry is a separate concern (the live
  /// children the pump drives).
  ///
  /// Bounded: the terminal (settled) rows are pruned to the newest
  /// kStatusSettledRingCap; the live rows mirror the live children.
  std::vector<StatusEntry> status_;

  /// Register a child in the status registry (the ONE registration hook:
  /// `prepChildSession` — the single place a child session id is minted).
  void registerStatus(const std::string& childSession,
                      const std::string& description, const std::string& origin,
                      bool background);
  /// Move a child to a terminal state ("settled" / "failed" /
  /// "cancelled") and prune the settled ring.
  void finishStatus(const std::string& childSession, const std::string& state);
  /// Mark a child as running (its engine is live).
  void markStatusRunning(const std::string& childSession);
  /// The runner's OWN tap on the child's stream: accumulate the bounded
  /// progress tail and the usage counters.
  void accumulateStatus(const ChildEvent& ev);
  /// The child's event sink WITH the runner's own status tap chained on:
  /// the UI's lane sees the event AND the runner accumulates the progress
  /// tail (the status view must not depend on the UI thread).
  std::function<void(const ChildEvent&)> statusAwareSink();
```

- [ ] **Step 5: Implement the registry in `src/tools/subagent.cpp`**

Add the file-local helper (in the anonymous namespace, next to
`beginChild`):

```cpp
/// Chain the runner's OWN status tap onto the child's event sink: the
/// UI's lane sees the event AND the runner accumulates the bounded
/// progress tail (the status view must not depend on the UI thread).
std::function<void(const SubagentRunner::ChildEvent&)>
chainStatusTap(
    const std::function<void(const SubagentRunner::ChildEvent&)>& sink,
    const std::function<void(const SubagentRunner::ChildEvent&)>& tap) {
  if (!tap) return sink;
  return [sink, tap](const SubagentRunner::ChildEvent& ev) {
    tap(ev);
    if (sink) sink(ev);
  };
}
```

Implement the runner's private methods:

```cpp
void SubagentRunner::registerStatus(const std::string& childSession,
                                    const std::string& description,
                                    const std::string& origin, bool background) {
  StatusEntry e;
  e.childSession = childSession;
  e.description = description;
  e.origin = origin;
  e.background = background;
  e.state = "queued";
  e.registeredAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
  status_.push_back(std::move(e));
}

void SubagentRunner::markStatusRunning(const std::string& childSession) {
  for (auto& e : status_)
    if (e.childSession == childSession && e.state == "queued")
      e.state = "running";
}

void SubagentRunner::finishStatus(const std::string& childSession,
                                  const std::string& state) {
  for (auto& e : status_)
    if (e.childSession == childSession) e.state = state;
  // THE SETTLED RING'S BOUND ✓ — the terminal rows are pruned to the
  // newest kStatusSettledRingCap ✓ (the oldest go first ✓). The live
  // rows are NEVER pruned ✓ (they mirror the live children ✓).
  pruneSettledStatus(status_, kStatusSettledRingCap);
}

void SubagentRunner::accumulateStatus(const ChildEvent& ev) {
  // ONLY the child's ANSWER counts ✓ — the reasoning deltas are the
  // child's THINKING ✓, not its output ✓ (the model wants the answer ✓).
  if (ev.kind != ChildEvent::Kind::Text &&
      ev.kind != ChildEvent::Kind::Usage)
    return;
  for (auto& e : status_) {
    if (e.childSession != ev.childSession) continue;
    if (ev.kind == ChildEvent::Kind::Text)
      appendProgressTail(e.progress, ev.text, kStatusProgressCap);
    else {
      e.tokensIn = ev.usage.inputTokens;
      e.tokensOut = ev.usage.outputTokens;
    }
    return;
  }
}

std::function<void(const SubagentRunner::ChildEvent&)>
SubagentRunner::statusAwareSink() {
  return chainStatusTap(childEventSink_, [this](const ChildEvent& ev) {
    accumulateStatus(ev);
  });
}
```

And `statusSnapshot()`:

```cpp
std::vector<SubagentRunner::ChildStatus> SubagentRunner::statusSnapshot()
    const {
  const long long nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
  std::vector<ChildStatus> out;
  out.reserve(status_.size());
  for (const auto& e : status_) {
    ChildStatus s;
    s.childSession = e.childSession;
    s.description = e.description;
    s.origin = e.origin;
    s.state = e.state;
    s.background = e.background;
    s.elapsedMs = e.registeredAtMs > 0 ? nowMs - e.registeredAtMs : 0;
    s.tokensIn = e.tokensIn;
    s.tokensOut = e.tokensOut;
    s.progress = e.progress;
    out.push_back(std::move(s));
  }
  return out;
}
```

- [ ] **Step 6: Wire the registration hook and the state transitions**

**(a) The registration hook — `prepChildSession`.** Add a `description`
parameter to `prepChildSession` (private; both callers are in this file)
and register the child right after the session id is minted:

```cpp
std::string SubagentRunner::prepChildSession(int childDepth, long long& seeded,
                                             const std::string& tag,
                                             const std::string& task,
                                             const std::string& description,
                                             std::string& error) {
  ...
  const std::string child = nextChildSession(error);
  if (child.empty()) return {};
  // THE UNIFIED REGISTRATION HOOK ✓ (2026-12-08) — the ONE place a child
  // session id is minted ✓, so EVERY dispatch path (sequential ✓,
  // parallel wave ✓, background ✓) lands in the status registry ✓.
  registerStatus(child, description, tag, tag == "bg");
  ...
}
```

Update the header's declaration of `prepChildSession` to match (add the
`description` parameter).

Callers:
- `runParallel` (subagent.cpp:573):
  ```cpp
  const std::string childSession =
      prepChildSession(childDepth, seeded,
                       children[i].origin.empty() ? "parallel"
                                                  : children[i].origin,
                       children[i].prompt, children[i].description, err);
  ```
- `runBackground` (subagent.cpp:741):
  ```cpp
  const std::string childSession =
      prepChildSession(childDepth, seeded, "bg", c.prompt, c.description, err);
  ```

**(b) The progress tap — the two `beginChild` call sites.** Both pass
`childEventSink_`; both must pass the runner's OWN chained sink:

- `runParallel` (subagent.cpp:585):
  ```cpp
  auto client = beginChild(children[i], parentConfig_, ctx_, skills_,
                           pluginLibDir_, systemPromptProvider_,
                           toolEventForwarder_, statusAwareSink(),
                           permissionForwarder_, gatedTools_,
                           childSession, &err);
  ```
- `pumpBackground` (subagent.cpp:787):
  ```cpp
  auto client = beginChild(bc.req, parentConfig_, ctx_, skills_,
                           pluginLibDir_, systemPromptProvider_,
                           toolEventForwarder_, statusAwareSink(),
                           permissionForwarder_, gatedTools_,
                           bc.childSession, &err);
  ```

**(c) The state transitions.**

- `runParallel` — after `lc.client` is set (the engine is live):
  ```cpp
  if (!lc.client) {
    finishStatus(lc.childSession, "failed");
    ... (the existing error body)
  } else {
    markStatusRunning(lc.childSession);
  }
  ```
- `runParallel` — at the settle point (the `!lc.client->pumpActiveTurn()`
  branch), after the outcome is known:
  ```cpp
  finishStatus(lc.childSession, outcome.ok ? "settled" : "failed");
  ```
  and on the cancel path (`cancel.load()` branch):
  ```cpp
  finishStatus(lc.childSession, "cancelled");
  ```
- `pumpBackground` — on promote (the `if (client)` branch):
  `markStatusRunning(bc.childSession);`
- `pumpBackground` — on promote failure: `finishStatus(bc.childSession, "failed");`
- `pumpBackground` — on `bc.cancelRequested`: `finishStatus(bc.childSession, "cancelled");`
- `pumpBackground` — on the global cancel: `finishStatus(bc.childSession, "cancelled");`
- `pumpBackground` — at the settle point:
  `finishStatus(bc.childSession, ok ? "settled" : "failed");`

> The engine's own `background_` sweep is **UNCHANGED** — the status
> registry is a separate view (a sweep there would drop the settled rows
> the model is asking about).

- [ ] **Step 7: Run the tests to verify they pass**

Run: `cmake --build build-fix --target test_subagent && ./build-fix/tests/test_subagent`
Expected: `subagent: all passed`

> The subagent test suite takes ~270 s (it drives a fake server through
> many turns). Allow the time.

- [ ] **Step 8: Run the whole suite**

Run: `cmake --build build-fix --target tests && ctest --test-dir build-fix --output-on-failure`
Expected: all pass (the count grows by the new test).

---

### Task 3: The `subagent_status` tool plugin

**Files:**
- Create: `src/tools/plugins/tool_subagent_status.cpp`
- Modify: `tools/tools.json` (the manifest entry)
- Modify: `CMakeLists.txt` (the plugin target)
- Test: `tests/test_tools.cpp` (extend)

**Interfaces:**
- Consumes: `SubagentRunner::statusSnapshot()` and
  `SubagentRunner::ChildStatus` from Task 2; `toolAcquire` /
  `toolPublish` from Task 1.
- Produces: the model-facing tool `subagent_status`, with the manifest
  entry:
  ```json
  {
    "name": "subagent_status",
    "description": "Check on the subagents you launched: whether each is still running, how long it has been running, and what it has produced so far. Args: {\"child_session\"?: string} — omit it for a summary of every child; pass a child session id (as given in the launch notice) for that child's detail, including the text it has streamed so far. Completion still arrives as a notice — this is for a progress check, not for waiting.",
    "handler": "libtool_subagent_status.so",
    "admin_only": false,
    "parameters": {
      "type": "object",
      "properties": {
        "child_session": {
          "description": "the child's session id (omit = every child)",
          "type": "string"
        }
      },
      "required": [],
      "additionalProperties": false
    }
  }
  ```

- [ ] **Step 1: Write the failing test**

Extend `tests/test_tools.cpp`. After the existing manifest assertions
(the `report.loadedNames.size()` check), add:

```cpp
  // --- subagent_status: the tool loads and is callable -------------------
  {
    // No runner is injected in this harness -> the honest error, not a
    // crash and not a silent empty success.
    rapidjson::Document a(rapidjson::kObjectType);
    const std::string r = tm.executeTool("subagent_status", a);
    CHECK(r.find("Error:") == 0);
    CHECK(r.find("subagent runtime unavailable") != std::string::npos);
  }
```

And update the manifest-size assertion: the manifest now declares **19**
tools, so change

```cpp
  CHECK(report.loadedNames.size() >= 18 && "18-tool manifest loaded");
```

to

```cpp
  CHECK(report.loadedNames.size() >= 19 && "19-tool manifest loaded");
```

> The check is `>=` because a plugin may fail to load in a stripped
> environment; the exact count is pinned in `tests/test_mcp_server.cpp`
> for the MCP surface (which is unchanged at 14).

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build-fix --target test_tools && ./build-fix/tests/test_tools`
Expected: FAIL — `subagent_status` is not in the manifest, so
`executeTool("subagent_status", ...)` returns the "unknown tool" string
and the `Error:` prefix assertion fails.

- [ ] **Step 3: Create the plugin**

Create `src/tools/plugins/tool_subagent_status.cpp`. It follows the
shape of `src/tools/plugins/tool_subagent.cpp` (same banner comment
style, same `g_runner` global, same `extern "C"` exports). The body:

```cpp
// subagent_status tool plugin — the ONLY tool path is dynamic (tool_abi.h
// + tools/tools.json; qt-irc-test tool_manager port). Schema and
// description live in tools/tools.json; this file carries execution only.
//
// WHAT IT IS: the main agent's window into the children it launched —
// their STATE (queued/running/settled/failed/cancelled) and, for one
// named child, the text it has streamed so far.
//
// WHY IT EXISTS: the `history` tool was the accidental back door for this
// question (the model read the session transcript to learn what a child
// had done) and it was the crash trigger — see
// plans/reference-notes/plugin-abi-shared-ptr-race.md. This tool answers
// the question DIRECTLY, from the runner's in-memory registry, bounded.
//
// THREADING: tool_execute runs on the WORKER thread — the same thread
// that owns the runner and mutates its registry. The read is therefore
// same-thread and needs no lock.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "tools/subagent.h"

#include <algorithm>
#include <cstdio>
#include <sstream>

#include "core/json_util.h"
#include "core/logger.hpp"

namespace {

// The runner — published/consumed through the atomic helpers (the
// plugin-global race; tool_abi.h).
std::shared_ptr<nexus::SubagentRunner> g_runner;

/// Render one child's row: the compact summary form.
std::string renderRow(const nexus::SubagentRunner::ChildStatus& s) {
  std::ostringstream out;
  out << s.childSession << "\t" << s.state << "\t" << s.elapsedMs << "ms\t"
      << s.tokensIn << "/" << s.tokensOut << " tok\t" << s.description;
  return out.str();
}

/// Render one child's DETAIL: the summary plus its progress tail.
std::string renderDetail(const nexus::SubagentRunner::ChildStatus& s) {
  std::string out = renderRow(s);
  out += "\nprogress:\n";
  out += s.progress.empty() ? "(nothing streamed yet)" : s.progress;
  if (!s.progress.empty() && s.progress.back() != '\n') out += "\n";
  return out;
}

std::string executeStatus(const rapidjson::Value& args) {
  // THE COPY HOLDS THE REFERENCE (the plugin-global race) — the runner
  // cannot be freed while this call runs.
  auto runner = nexus::toolAcquire(g_runner);
  if (!runner) return "Error: subagent runtime unavailable";
  const std::string wanted = nexus::getString(args, "child_session");
  const auto rows = runner->statusSnapshot();
  if (rows.empty())
    return "(no subagents)";

  if (wanted.empty()) {
    // THE SUMMARY: every child, one line each.
    std::string out = "subagents (" + std::to_string(rows.size()) + "):\n";
    for (const auto& s : rows) out += renderRow(s) + "\n";
    return out;
  }

  // THE DETAIL: the named child, with its progress tail.
  for (const auto& s : rows) {
    if (s.childSession != wanted) continue;
    return renderDetail(s);
  }
  // HONEST MISS: name the id, list what exists (the model can correct
  // itself — the id came from the launch notice).
  std::string out = "(no such child: " + wanted + ")\nknown children:\n";
  for (const auto& s : rows) out += renderRow(s) + "\n";
  return out;
}

}  // namespace

extern "C" void tool_set_subagent_runner(std::shared_ptr<nexus::SubagentRunner> runner) {
  nexus::toolPublish(g_runner, std::move(runner));
}

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return executeStatus(args);
}
```

- [ ] **Step 4: Add the manifest entry to `tools/tools.json`**

Insert the `subagent_status` entry into the `tools` array, immediately
after the `subagent` entry (so the two related tools sit together). Use
the exact JSON from the Interfaces block above.

- [ ] **Step 5: Add the CMake target**

In `CMakeLists.txt`, next to the other `nexus_tool_plugin(...)` calls
(after the `subagent` one):

```cmake
nexus_tool_plugin(subagent_status src/tools/plugins/tool_subagent_status.cpp)
```

> The plugin links only `rapidjson::rapidjson` (added by the
> `nexus_tool_plugin` function) — the runner's symbols are header-only
> from the plugin's point of view: the plugin only CALLS methods on the
> injected `shared_ptr`, and the ABI crosses by pointer. The plugin does
> NOT need `src/tools/subagent.cpp` compiled in (the host owns the
> runner's implementation). Verify this compiles; if the linker complains
> about a vtable/typeinfo symbol, add `src/tools/subagent.cpp` to the
> plugin's sources — but the expected outcome is that it links cleanly
> because `SubagentRunner`'s methods are non-virtual and the plugin
> never constructs one.

- [ ] **Step 6: Run the test to verify it passes**

Run: `cmake --build build-fix --target test_tools && ./build-fix/tests/test_tools`
Expected: all passed.

- [ ] **Step 7: Add the plugin's end-to-end test (the unknown-child case)**

The plugin needs a runner to be meaningful, and `tests/test_tools.cpp`
has none — so this test goes in `tests/test_subagent.cpp`, which already
builds a real runner AND loads the full manifest (see
`test_engine_grouping`, subagent.cpp:1189-1212: the ToolManager loads
`tools/tools.json` and `tools->setSubagentRunner(runner)`).

Add a test function and register it in `main()`'s `RUN(...)` list:

```cpp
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
  tools->loadFromFile(NEXUS_SOURCE_DIR "/tools/tools.json", true);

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

  std::string err;
  const auto results = runner->runBackground(
      {{"c0", "the research child", "go", fakeApiUrl(port)}}, err);
  CHECK(!results.empty());
  const std::string childSession = results.front().childSession;

  // --- the SUMMARY form: every child, one line each ---
  {
    rapidjson::Document a(rapidjson::kObjectType);
    const std::string out = tools->executeTool("subagent_status", a);
    CHECK(out.find("subagents") != std::string::npos);
    CHECK(out.find(childSession) != std::string::npos);
    CHECK(out.find("the research child") != std::string::npos);
  }

  // --- the DETAIL form: the named child + its progress ---
  {
    rapidjson::Document a(rapidjson::kObjectType);
    a.AddMember("child_session", rapidjson::Value(childSession.c_str(),
                                                   static_cast<rapidjson::SizeType>(
                                                       childSession.size())),
                a.GetAllocator());
    const std::string out = tools->executeTool("subagent_status", a);
    CHECK(out.find(childSession) != std::string::npos);
    CHECK(out.find("progress") != std::string::npos);
  }

  // --- the HONEST MISS: an unknown child session id ---
  {
    rapidjson::Document a(rapidjson::kObjectType);
    a.AddMember("child_session", rapidjson::Value("no-such-child"),
                a.GetAllocator());
    const std::string out = tools->executeTool("subagent_status", a);
    CHECK(out.find("no such child") != std::string::npos);
    CHECK(out.find("no-such-child") != std::string::npos);
  }

  std::filesystem::current_path(pre);
  kill(srv, SIGTERM);
  waitpid(srv, nullptr, 0);
  std::filesystem::remove(db);
}
```

Run: `cmake --build build-fix --target test_subagent && ./build-fix/tests/test_subagent`
Expected: `subagent: all passed`.

> The suite takes ~270 s — allow the time.

---

### Task 4: Documentation, the tracked binaries, and the gate

**Files:**
- Modify: `AGENTS.md` (the new plugin; the race-hardening note; the
  plugin count)
- Modify: `plans/2026-12-04-execution-progress.md` (the ledger: the
  `history` elimination, the crash findings, the race confirmation, this
  feature)
- Modify: `plans/reference-notes/plugin-abi-shared-ptr-race.md` (the
  "affected plugins" table — mark the two survivors as fixed)
- Build: `tools/lib/libtool_subagent_status.so` (the new tracked binary)

**Interfaces:**
- Consumes: everything from Tasks 1–3.
- Produces: the final, green gate.

- [ ] **Step 1: Update `AGENTS.md`**

- In the `src/tools/plugins/` list, add `subagent_status` to the plugin
  enumeration with a one-line description: "subagent_status (the main
  agent's window into its children: state + a bounded progress tail)".
- The plugin count: `AGENTS.md` says "The 18 TRACKED plugin binaries"
  (after the `history` elimination). After this task there are **19**
  (18 + `subagent_status`) — update the count to match reality.
- Add a line to the architecture conventions recording the race and its
  fix, so the next plugin does not reintroduce it:
  ```
  - **Plugin globals are published/consumed atomically** (2026-12-08): a
    plugin's injected `std::shared_ptr` lives in a file-local global; the
    host re-publishes it on the UI thread (`pushStateToPlugins`) while the
    worker may be reading it. `g_ctx->method()` on a non-const lvalue
    makes NO temporary copy → no refcount protection → use-after-free (the
    `history` segfault). Publish with `toolPublish`, consume with
    `toolAcquire` (the atomic load returns a COPY that holds a reference).
    See plans/reference-notes/plugin-abi-shared-ptr-race.md.
  ```

- [ ] **Step 2: Update the ledger and the reference note**

In `plans/2026-12-04-execution-progress.md`, add entries for: the
`history` elimination (the operator's 2026-12-07 ruling), the crash
investigation's outcome (not reproducible in five harnesses; the
silent-`appendEvent` anomaly; the disk-full candidate), the plugin-ABI
race's confirmation (2026-12-08, with the deterministic repro), and the
`subagent_status` feature.

In `plans/reference-notes/plugin-abi-shared-ptr-race.md`, change the
"Affected plugins" table's status column: `tool_remember` and
`tool_subagent` → **FIXED (2026-12-08)** — atomic publish/consume; and
add the new `tool_subagent_status` row as **born fixed**.

- [ ] **Step 3: Rebuild the tracked plugin binaries**

Run: `cmake --build build-fix --clean-first --target tests && cmake --build build-fix`
Expected: the build succeeds and the POST_BUILD step copies the 19 fresh
`.so` files into `tools/lib/`.

- [ ] **Step 4: Verify the tracked binaries match the build**

Run: `ls tools/lib/*.so | wc -l` → expect `19`.
Run: `for f in tools/lib/*.so; do b=build-fix/tools/lib/$(basename $f); cmp -s $f $b || echo "MISMATCH $f"; done` → expect no output.

- [ ] **Step 5: Verify the MCP surface is UNCHANGED (still 14)**

The new tool is deliberately NOT on the MCP serve surface (the serve host
does not seed a runner — the tool would always report "unavailable" there,
and `subagent` is not exposed either). The count is pinned by a test, so
this step is a guard against a manifest edit that leaks the tool onto the
external surface.

Run: `grep -n "defaultExpose" -A 8 src/mcp/mcp_server.cpp` → the default
list must NOT contain `subagent_status` or `subagent`.
Run: `./build-fix/tests/test_mcp_server` → passes, with the curated count
still **14** (the assertion is `tools.Size() == 14` plus the expected-name
list in `tests/test_mcp_server.cpp`).

If the count moved, the fix is `src/mcp/mcp_server.cpp`'s `kDefault` list
— NOT the test.

- [ ] **Step 6: Run the full gate**

Run:
```sh
cmake --build build-fix --clean-first --target tests && \
cmake --build build-fix && \
ctest --test-dir build-fix --output-on-failure
```
Expected: **all tests pass** (74 with the new `tool_abi_atomic` entry).

- [ ] **Step 7: Live-test the new tool**

The tool surface changed, so the fake-server rig must be driven:

- Start the fake server in tool mode
  (`scripts/loadtest/fake_sse_server.py`, `MODE=tool`) on a free port,
  with a config whose `db_path` is under `/tmp/opencode/perf/` (NEVER the
  production DB).
- Drive a prompt that makes the model launch a **background** subagent and
  then call `subagent_status` — the fake server's tool mode must be
  scripted to emit a `subagent` call with `background:true`, then a
  `subagent_status` call.
- Capture the pane and **eyeball** it: the status row must show the
  child's session id, its state, and its elapsed time — and the child's
  own progress text must NOT leak JSON scaffolding into the reply row.

> The existing carrier rigs (`/tmp/opencode/perf/run_carrier.sh native 40`
> and `... schema 40`) also exercise the live-reply extractor wired in the
> same pass — run both and eyeball the reply row (no JSON leaks).

- [ ] **Step 8: Report**

Summarize: the tool's shape, the race fix, the gate result, and the live
verification. **Do not commit** — the operator commits.
