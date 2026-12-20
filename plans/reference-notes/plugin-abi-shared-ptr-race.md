# The plugin-ABI shared_ptr race (the `history` segfault's true defect class)

**Status:** CONFIRMED by a deterministic repro (2026-12-08). This is the
defect class the eliminated `history` tool carried — and it is still live in
two other plugins.

## The pattern

Every nexus tool plugin holds its injected collaborators in a file-local
global `std::shared_ptr`, written by an optional ABI setter and read by
`tool_execute`:

```cpp
namespace {
std::shared_ptr<nexus::ContextManager> g_ctx;   // the plugin's global
}
extern "C" void tool_set_context_manager(std::shared_ptr<nexus::ContextManager> ctx) {
  g_ctx = std::move(ctx);                        // NON-atomic assignment
}
extern "C" std::string tool_execute(const rapidjson::Value& args) {
  if (!g_ctx) return "Error: no persistence layer";
  const auto events = g_ctx->getEvents(session);  // <-- reads the global
  ...
}
```

The setter is invoked by `ToolManager::pushStateToPlugins()`
(`src/tools/tool_manager.cpp`):

```cpp
if (ctxManager_) {
  using SetCtx = void (*)(std::shared_ptr<ContextManager>);
  if (auto s = (SetCtx)dlsym(h, "tool_set_context_manager"))
    if (!dlerror()) s(ctxManager_);       // writes the plugin's global
}
```

## WHY IT IS A RACE (the part that is easy to miss)

Two independent facts combine:

1. **`pushStateToPlugins()` does NOT take `ToolManager::mutex_`.**
   `executeTool()` DOES hold `mutex_` for the whole plugin execution
   (`std::lock_guard<std::mutex> lock(mutex_);` at the top of
   `executeTool`, released only after `it->second.execute(args)` returns).
   The setter path has no such lock, so the write is NOT serialized against
   the read.

2. **`pushStateToPlugins()` runs on the UI thread.**
   `Agent::setSession()` calls it (`src/agent.cpp`), and `setSession()` is
   invoked from `src/main.cpp` on the UI thread — the `/session NAME` slash
   command (main.cpp:4468), the session picker's pick action (main.cpp:4583),
   and the session rename/delete paths. Meanwhile the worker thread may be
   inside `tool_execute` in a plugin, reading that same global.

So: UI thread assigns `g_ctx` while the worker thread reads `g_ctx`.

## Why it is a USE-AFTER-FREE, not just a torn read

For a **non-const lvalue** `std::shared_ptr`, `operator->` returns the raw
pointer and makes **no temporary copy**. `g_ctx->getEvents(...)` therefore
holds **no reference** to the object for the duration of the call — there is
no refcount protection at all.

Consequence: the UI thread's assignment releases the last reference, the
`ContextManager` is **destroyed**, and the worker thread keeps executing
`getEvents()` against freed memory. That is a segfault with no warning.

The race window is the whole duration of the call. `getEvents()` on a large
session is a long SQLite read (the production session had 424 events) — a
wide window, which is why the crash was reachable in the field but hard to
reproduce on demand.

## The deterministic proof

`/tmp/opencode/perf/race_uaf.cpp` reproduces the pattern with no sanitizer
(TSan's shadow mapping fails in this environment:
`FATAL: ThreadSanitizer: unexpected memory mapping`). The payload is
allocated with a **poisoning deleter**; when the writer's release drops the
last reference the deleter memsets the object's bytes to `0xAB`. If the
reader then reads `0xAB`, the object was freed underneath it — proof, not
inference.

```
reads=8469802  destructions=100000  USE-AFTER-FREE DETECTED=2148
RESULT: RACE CONFIRMED
```

4 of 5 runs detected it (the first run's timing missed the window). The
variation is itself evidence of a timing-dependent race.

## The fix

Use the atomic free functions on the shared_ptr — C++11-safe, unlike
`std::atomic<std::shared_ptr>` (C++20):

```cpp
// publish
std::atomic_store(&g_ctx, std::move(ctx));
// consume — the COPY is what protects the object for the call's duration
auto ctx = std::atomic_load(&g_ctx);
if (!ctx) return "Error: no persistence layer";
const auto events = ctx->getEvents(session);   // safe: `ctx` holds a ref
```

`std::atomic_load` returns a **copy** that holds a reference, so the object
cannot be destroyed while the call is in flight. This fixes both halves:
the data race on the pointer, and the missing refcount protection.

## Affected plugins (as of 2026-12-11)

| Plugin | Global | Setter | Status |
|---|---|---|---|
| `tool_history` | `g_ctx` | `tool_set_context_manager` | **ELIMINATED** (operator ruling 2026-12-07) |
| `tool_remember` | `g_ctx` | `tool_set_context_manager` | **FIXED (2026-12-08)** — atomic publish/consume ✓ |
| `tool_subagent` | `g_runner` | `tool_set_subagent_runner` | **FIXED (2026-12-08)** — atomic publish/consume ✓ |
| `tool_subagent_status` | `g_runner` | `tool_set_subagent_runner` | **born fixed** (2026-12-08) ✓ |
| `tool_job_list` | `g_jobs` | `tool_set_job_registry` | **FIXED (2026-12-11)** — the audit's D2 finding ✓ |
| `tool_job_kill` | `g_jobs` | `tool_set_job_registry` | **FIXED (2026-12-11)** — the audit's D2 finding ✓ |
| `tool_job_output` | `g_jobs` | `tool_set_job_registry` | **FIXED (2026-12-11)** — the audit's D2 finding ✓ |
| `tool_shell` | `g_jobs` | `tool_set_job_registry` | **FIXED (2026-12-11)** — the audit's D2 finding ✓ |
| `tool_skill` | `g_skills` | `tool_set_skill_manager` | **FIXED (2026-12-11)** — the audit's D2 finding ✓ |

### The 2026-12-11 hardening: `PluginOwner<T>` (the trap is a COMPILE ERROR)

The first fix used the free-function pair above. That worked, but the
**defect class survived for three months** in four plugins — because the
trap (`g_jobs->listJobs(...)`) was still *writable*: a plain
`std::shared_ptr` global accepts it, and only a source-grep or a careful
review catches it. The operator's rule ("no string matching in the tests")
also rules out the grep guard.

The durable fix makes the trap **unwritable**. The injected collaborator
now lives in a `PluginOwner<T>` (`src/tools/tool_abi.h`) — a type with
**NO `operator->`**:

```cpp
template <typename T>
class PluginOwner {
 public:
  void publish(std::shared_ptr<T> value) {
    std::atomic_store(&slot_, std::move(value));
  }
  std::shared_ptr<T> acquire() const { return std::atomic_load(&slot_); }
 private:
  std::shared_ptr<T> slot_;
};
```

A method call straight through the injected owner (`g_jobs.listJobs(...)`)
**does not compile**. The compiler is the oracle — a build failure, not a
runtime race and not a grep.

**THE ABI IS UNCHANGED**: the host's `dlsym` setter signature is still
`void(*)(std::shared_ptr<T>)`; the wrapper publishes it atomically. The
`toolPublish`/`toolAcquire` free functions were removed — every plugin now
calls `g_jobs.publish(...)` / `g_jobs.acquire()`.

### The test's teeth (2026-12-11, REWRITTEN)

A test that only proves "a shared_ptr copy keeps an object alive" does
not pin the ATOMICITY — a non-atomic `slot = v` / `return slot;` pair
would pass it. The test now pins three properties, each with its own
fixture:

1. **LIFETIME** — a POISONING deleter (the payload's destructor flips a
   flag): the acquired copy keeps the pointee alive after the publisher
   drops its own reference and swaps the slot; the object is freed only
   when the copy lets go.
2. **ATOMICITY** — the publisher installs a FRESH object every round and
   drops its own reference immediately, so an object's lifetime depends
   entirely on the slot + the consumers' copies. Each object carries its
   OWN liveness flag, so the consumer can ask "is my object still
   alive?" without a global counter. With the helpers mutated to plain
   assignment/copy, the consumer's reference increment is lost to the
   publisher's decrement and the test SEGFAULTS (3/3 runs); the real
   helpers pass.
3. **THE PLUGIN OWNER — the compile-time guard** — a SFINAE probe
   (`HasArrowOperator`) plus three **`static_assert`s** pin that
   `PluginOwner` exposes NO `operator->`. Reintroducing the overload
   **BREAKS THE BUILD** with a named message (mutation-verified: the
   build fails with all three asserts firing). This replaced the old
   source-level grep guard, which (a) violated the operator's
   no-string-matching rule and (b) could be defeated by a COMMENT.

**THE REAL-PLUGIN FIXTURE** — the test also dlopens the REAL plugin
binaries (`tools/lib/libtool_remember.so`) and drives the REAL race: a
publisher thread swaps the injected owner while the worker calls the tool
— the same interleaving `ToolManager::pushStateToPlugins` creates. The
fixture asserts no torn slot (a null owner after the first publish would
be a torn read) and that the frees actually happened (otherwise the
fixture proved nothing).

(TSan is unavailable in this environment — "unexpected memory mapping" —
so the atomicity fixture is built to make the failure OBSERVABLE
instead: the use-after-free is the crash it actually is.)

### A NOTE ON THE POISONING DELETER

The deleter must NOT memset the object's bytes. The `ContextManager` owns
a SQLite handle and a mutex; poisoning the bytes corrupts the heap's own
metadata and the process ABORTS with "corrupted double-linked list" — a
crash in the FREE, which is the WRONG signal (the reader is what must
crash). The liveness flag is the observable; the bytes stay intact.


`tool_ask_user`, `tool_self_prompt` hold function pointers / non-shared_ptr
state and are not affected by this particular race (the ask handler and
self-prompt handler are plain function pointers plus a `void*`). The
`tool_job_*` plugins and `tool_skill` DO hold an injected owner and were
fixed on 2026-12-11 (the audit's D2 finding — they had survived the
first fix untouched).

## Why the elimination alone was not enough

Removing `history` removed the one plugin that did a LONG read through the
racy pointer — which is why the crash became unreproducible — but the
defect class itself survives in `tool_remember` and `tool_subagent`. The
operator's open question ("harden the surviving `remember` plugin's
identical unsynchronized `g_ctx` static?") should be answered **yes**, and
the new subagent-status plugin must not be born with the same defect.

## Portable lesson

For any C++ plugin boundary where a shared owner is re-published on one
thread and used on another: **always consume via an atomic load that yields
a local copy**, and never call a method through a non-const lvalue
`shared_ptr` if the object can be republished concurrently. The `->` on a
non-const lvalue is the silent trap — it looks like it holds a reference
and it does not.

**AND — the stronger form** — when the trap can be made *unwritable*, do
it: put the owner behind a type with no `operator->`, so the defect becomes
a compile error instead of a race. A convention ("always call through the
acquired copy") is enforced by review and decays; a type is enforced by
the compiler. The measured payoff here: the same defect class survived
three months and four plugins under the convention, and cannot recur
under the type.
