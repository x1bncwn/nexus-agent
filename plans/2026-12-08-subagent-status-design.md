# Subagent status/progress query — design

**Date:** 2026-12-08
**Status:** approved (operator: dedicated `subagent_status` tool + harden all
three plugin globals)
**Relates to:** the elimination of the `history` tool (operator ruling
2026-12-07) and the plugin-ABI race confirmed in
`plans/reference-notes/plugin-abi-shared-ptr-race.md`.

---

## 1. Intent

The main agent has no supported way to ask "is my background subagent still
running, and what has it produced so far?". Today it can only launch a
child and wait for the settle notice. The `history` tool was the accidental
back door — the model reached for it to inspect what a child had done, and
that is exactly the call that segfaulted.

This design replaces that back door with a first-class, purpose-built
surface, and closes the defect class that made the back door dangerous.

## 2. Why the `history` tool was the wrong shape

`history` answered "show me the conversation transcript of session X" by
folding the typed event log and projecting it. Three problems:

1. **It was not what the model wanted.** The model's actual question was
   about *a child it launched* — its state and its partial output — not
   about the conversation record. The model had to guess at session ids
   (`s-20261206-080854-sub-1`) and then parse a transcript to answer a
   status question.
2. **It was unbounded.** A session transcript is O(history); a status
   answer is O(children). The tool could return an entire conversation to
   answer a one-line question.
3. **It was the crash trigger.** See §5.

The status surface must therefore be **child-centric, bounded, and read
from the runner** — not from the database.

## 3. Goals / non-goals

### Goals

- G1. The main agent can ask, in one tool call, for the state of every
  subagent it has running, and for the partial output of a named one.
- G2. The answer is bounded and cheap — a status question must never cost
  more than a few hundred bytes of context.
- G3. The answer comes from the runner (the single source of truth for
  child state), not from the database and not from the UI thread.
- G4. The tool cannot reintroduce the crash class that killed `history`.
- G5. The same crash class is closed in the two plugins that still carry it.

### Non-goals

- N1. Not a continuation/messaging channel (dsh's `send_message`). Our
  children are one-shot; there is nothing to message.
- N2. Not a durable catalog / tree (dsh's `subagent/catalog` events). We
  have a flat, in-memory registry; a durable tree is a much larger feature
  and buys nothing for a status query.
- N3. Not a transcript reader. If the model wants a child's full output,
  that is the settle notice's job (it carries the payload already).
- N4. Not exposed on the MCP serve surface. The serve host does not seed a
  `SubagentRunner` (it is actor-coupled), so the tool would always report
  "unavailable" there. `subagent` itself is not exposed either; this keeps
  the two consistent.

## 4. The design

### 4.1 Shape: a dedicated `subagent_status` tool

A new plugin, `src/tools/plugins/tool_subagent_status.cpp`, handler
`libtool_subagent_status.so`, manifest entry in `tools/tools.json`.

**Why not `action: "status"` on the existing `subagent` tool:**

- `prompt` would become conditionally required — the manifest's `required`
  array is a flat list, and the schema validator (valijson) would reject a
  status call that omits `prompt` unless the schema grew `oneOf`/`anyOf`.
- `llama_client.cpp:3692+` groups **≥2** `subagent` calls in one round into
  a single `runParallel` wave. Two `action:"status"` calls in one round
  would be mis-dispatched as two child spawns unless the engine is taught
  to filter on the action — a change in the hot tool-loop path.
- A distinct tool name is better for model tool-selection: the model does
  not have to guess which action belongs to which mode.

**ABI:** reuses the **existing** `tool_set_subagent_runner` setter. The
`ToolManager` already resolves that symbol for every loaded plugin
(`pushStateToPlugins`, `tool_manager.cpp:546`), so there is **no ABI
change**. The new plugin declares the same optional setter and receives the
same `shared_ptr<SubagentRunner>`.

### 4.2 Data source: the runner, on the worker thread

`SubagentRunner` is the only place that knows child state, and it is
**worker-thread-only** by contract (`src/tools/subagent.h`). A tool call
executes on the worker thread (`ToolManager::executeTool` is called from
the engine's tool loop). Therefore a status read from inside
`tool_execute` is **same-thread** — no lock, no race, no cross-thread
marshalling. This is the property that makes the design cheap.

**What the runner must expose.** Today `background_` is private and holds
only *live* children; `pumpBackground()` **erases settled entries** every
pass (`subagent.cpp:864`). A status query that only saw live children
would answer "running / nothing" and lose the finished ones — exactly the
information the model wants.

So the runner gains a small, explicit status surface:

```cpp
/// One child's observable state — the STATUS view, not the transcript.
struct ChildStatus {
  std::string childSession;   ///< "<parent>-sub-<seq>"
  std::string description;    ///< the task label the model gave
  std::string state;          ///< queued | running | settled | failed | cancelled
  std::string origin;         ///< "run" | "parallel" | "bg" (the dispatch path)
  bool background = false;
  long long elapsedMs = 0;    ///< wall time since the child was registered
  long long tokensIn = 0;     ///< the child's usage counters
  long long tokensOut = 0;
  std::string progress;       ///< the child's own streamed text, BOUNDED
};

/// The status of every child this runner knows about (live + recently
/// settled). Worker-thread-only — same contract as every other runner
/// method.
std::vector<ChildStatus> statusSnapshot() const;
```

Two supporting changes inside the runner:

1. **A settled ring.** `pumpBackground()` erases settled entries; instead
   it moves them into a bounded ring (say the last 16) so a settled child's
   outcome is still answerable for a while. Bounded — the ring never grows
   without limit.
2. **A per-child progress tail.** The child's streamed text currently
   exists only in the UI's `ChildLane` map (main.cpp, UI thread). The
   runner needs its own copy so the status answer can be produced on the
   worker thread without touching the UI or the database. The child's
   stream already flows through the runner's `ChildEvent` sink, so the
   runner can accumulate a **bounded tail** (last ~4 KiB) per child there.

**Bounded by construction.** Progress text is capped; the settled ring is
capped; the number of children is capped by `maxParallel` for live ones.
The tool's output size is therefore O(children × 4 KiB) with a hard
ceiling — never O(history).

### 4.3 State vocabulary

Honest to *this* codebase, not copied from dsh:

| state | meaning |
|---|---|
| `queued` | registered, waiting for a free lane (`maxParallel` bound) |
| `running` | the child's engine is live |
| `settled` | finished; the result is in the settle notice |
| `failed` | finished with an error |
| `cancelled` | the operator interrupted it |

dsh's `running`/`inactive`/`corrupt`/`unsupported`/`unavailable` describe a
*continuable tree* whose descendants may or may not be readable — a
different problem. We borrow the **honesty principle** (status describes
*this child's* turn activity, not the task's success) and the **guidance**
("you will be notified when a child finishes; there is no need to keep
checking"), but not the vocabulary.

### 4.4 The tool's contract

```
subagent_status({ child_session?: string })
```

- **No argument** → the status of every child: a compact table
  (`child_session  state  elapsed  tok_in/out  description`).
- **`child_session`** → that one child's detail, including its bounded
  progress tail (what it has streamed so far).

Output is plain text (like every other tool in this codebase), tab- or
column-aligned, with an explicit "no subagents" line when the registry is
empty. The description tells the model the truth: this is for **checking
progress**, and completion still arrives as a notice — do not poll in a
loop.

### 4.5 Hardening: the plugin-ABI race (G4, G5)

Confirmed by deterministic repro (see
`plans/reference-notes/plugin-abi-shared-ptr-race.md`): the UI thread's
session switch re-publishes each plugin's `std::shared_ptr` global while
the worker thread may be inside `tool_execute` reading it — and because
`g_ctx->method()` on a **non-const lvalue** `shared_ptr` makes **no**
temporary copy, there is **no refcount protection** for the duration of the
call. The object is freed underneath the reader → use-after-free →
segfault. This is the `history` segfault's defect class.

**The fix** — the atomic free functions on `shared_ptr` (C++11-safe;
`std::atomic<std::shared_ptr>` is C++20):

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

**Applied to three plugins** (operator approved "harden all three"):

| plugin | global | setter |
|---|---|---|
| `tool_subagent_status` (new) | `g_runner` | `tool_set_subagent_runner` |
| `tool_subagent` | `g_runner` | `tool_set_subagent_runner` |
| `tool_remember` | `g_ctx` | `tool_set_context_manager` |

A shared helper in `tool_abi.h` keeps the pattern identical in all three
and documents it once:

```cpp
/// Publish/consume a plugin's injected shared owner across threads.
/// The atomic load returns a COPY that holds a reference — the object
/// cannot be freed while the call is in flight (the plugin-ABI race;
/// see plans/reference-notes/plugin-abi-shared-ptr-race.md).
template <typename T>
inline void toolPublish(std::shared_ptr<T>& slot, std::shared_ptr<T> v) {
  std::atomic_store(&slot, std::move(v));
}
template <typename T>
inline std::shared_ptr<T> toolAcquire(const std::shared_ptr<T>& slot) {
  return std::atomic_load(&slot);
}
```

### 4.6 Why not fix it in `ToolManager` instead?

`pushStateToPlugins()` could take `mutex_`, which would serialize the
publish against `executeTool`. **Rejected:** `executeTool` holds `mutex_`
across the *entire* plugin execution — which for `shell` can be minutes —
so the UI thread's session switch would block for the duration of a running
tool. That would turn a data race into a UI freeze. The atomic publish is
the right layer: it makes the handoff safe without coupling the UI thread
to the worker's critical section.

(A second, deeper option — never re-publishing an object that is already
published — would remove the race entirely, but it changes the setter
contract for all plugins and buys nothing over the atomic form.)

## 5. What this replaces, and why the crash class mattered

`history` was eliminated by operator ruling (2026-12-07): unused in
practice, and the crash trigger. Removing it removed the one plugin that
did a **long** read (a multi-hundred-event SQLite fold + projection)
through the racy pointer — which is why the crash became unreproducible.
But the defect class survived in `tool_remember` and `tool_subagent`, and
a new plugin that reads a shared global would have inherited it. Hence
G4/G5: the new tool is born with the atomic form, and the two survivors
are fixed in the same pass.

The full crash analysis (evidence, non-reproducibility across five
harnesses, the silent-`appendEvent` anomaly, the disk-full candidate) is
recorded in `plans/2026-12-04-execution-progress.md` and
`plans/reference-notes/plugin-abi-shared-ptr-race.md`.

## 6. Files touched

| file | change |
|---|---|
| `src/tools/tool_abi.h` | add the `toolPublish`/`toolAcquire` helpers + doc |
| `src/tools/plugins/tool_subagent_status.cpp` | **new** — the plugin |
| `src/tools/plugins/tool_subagent.cpp` | atomic publish/consume of `g_runner` |
| `src/tools/plugins/tool_remember.cpp` | atomic publish/consume of `g_ctx` |
| `src/tools/subagent.h` | `ChildStatus`, `statusSnapshot()`, the settled ring + progress tail |
| `src/tools/subagent.cpp` | accumulate the progress tail; keep settled children in the ring |
| `tools/tools.json` | the `subagent_status` manifest entry |
| `CMakeLists.txt` | the `nexus_tool_plugin(subagent_status …)` target |
| `tests/test_subagent.cpp` | unit tests for the status surface |
| `tests/test_tools.cpp` | the manifest/tool-count assertions |
| `AGENTS.md` | the new plugin + the race-hardening note |
| `tools/lib/libtool_subagent_status.so` | the new tracked binary (19 plugins again) |

## 7. Testing

- **Unit (pure logic):** `statusSnapshot()` over a seeded runner — the
  state transitions (`queued` → `running` → `settled`), the bounded
  progress tail (a 10 KiB stream yields ≤ 4 KiB), the settled ring's
  bound, and the empty-registry case.
- **Unit (the race):** a test that publishes and acquires concurrently
  under TSan-free conditions and asserts no crash and that the acquired
  copy stays valid after the publisher releases (the deterministic
  use-after-free check from the reference note).
- **Manifest:** `tests/test_tools.cpp` asserts the tool loads and the
  count is right.
- **Gate:** the full clean gate — `cmake --build build-fix --clean-first
  --target tests && cmake --build build-fix && ctest --test-dir build-fix`.
  The tracked `tools/lib/*.so` set is rebuilt to match the sources (19
  plugins again).
- **Live test:** the fake-server rigs (`scripts/loadtest/fake_sse_server.py`,
  MODE=tool) drive a background child and a `subagent_status` call; the
  pane is eyeballed for the status row. Required — this touches the tool
  surface the model sees.

## 8. Residual risks

- **The runner's `session_` is written by the UI thread.** `Agent::setSession`
  calls `subagents_->setSession(...)` from the UI thread while the worker
  may be inside the runner. That is a *string* race, not a shared_ptr one,
  and it predates this work. Out of scope here; recorded in the reference
  note as a follow-up.
- **`pushStateToPlugins` still touches every plugin on each session
  switch.** With the atomic form that is safe but not free — a `dlopen`
  handle walk plus a few atomic stores. Negligible next to a session
  switch's replay work.
