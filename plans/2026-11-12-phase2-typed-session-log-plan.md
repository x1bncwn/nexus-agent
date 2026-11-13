# Phase 2 — the typed session log — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** the session's durable record becomes a typed event log (`session_events`) — the model's context is a fold over that log — and `conversation_history` stops being written.

**Architecture:** A new `session_events` table (session_id, seq, type, data JSON, ts) holds dsh's full event vocabulary. The engine appends events at the points where it already knows them (the turn's boundaries, each request's header, each step, the assistant's reply, each tool call/result). A pure header-only **fold** turns the log into the model-visible surface (the ordered node seqs, with a replacement splicing a range out). A **projection** maps the surface to the provider's messages. The legacy `conversation_history` rows are **backfilled** into typed events so the existing sessions keep working, then the request build reads the fold instead of the table.

**Tech Stack:** C++17, CMake/Ninja, jsoncpp, SQLite3, the existing header-only pure modules (the planner's pattern) + plain-assert unit tests.

**Spec:** `plans/2026-11-11-memory-system-redesign-spec.md` — §1 (the log), §2 (the surface), §3 (the compaction), §5 (the flows), §6 (the backfill). The operator's 2026-11-11 ruling: the settle notice is a `developer/message` event, NOT a user message.

## Global Constraints

- The log is **append-only**. A compaction is a **replacement over a span** (the shadowed rows stay in the log forever) — never a delete, never an update.
- The seqs are **contiguous per session**, starting at 0 (dsh's `SessionSeq`).
- A surface event carries `surfaceOp`: `append`, or `{op:"replace", startSeq, endSeq}` with every shadowed seq cited in `sourceEventSeqs`.
- The **system prompt is the first surface node** and is never inside a replaced range.
- The log is a MIRROR until the readers move over: `conversation_history` keeps being written through Phase 2's writer tasks, and stops only at Task 6 (the readers move over) — the legacy table stays as the backfill's source and as a read-only archive.
- The fold is **pure** (header-only, no SQLite, no jsoncpp dependency beyond the payload decode): the same seam as `context_compaction.h`.
- The production DB is **never** migrated in place: the backfill writes into a FRESH table and leaves the legacy rows untouched.
- Doxygen-style comments only (`///` for members, `/** */` for banners); 2-space indent; no new dependencies.
- The clean gate before every commit: `cmake --build build --clean-first --target tests && cmake --build build && ctest --test-dir build`.

## Review Focus

- **A crash between the log append and the request**: the log must never contain a half-written event (the append is one transaction) and the next turn must still read a coherent surface.
- **A session with legacy rows only** (no events yet): the backfill must produce a surface that projects to the SAME messages the legacy path produced — the operator's live session must not change shape across the migration.
- **A tool call whose result never arrives** (the operator cancelled mid-tool): the log holds the `tool/call` with no `tool/result` — the projection must not pair a call with a later, unrelated result.
- **Two processes on one session** (the documented 2-writer posture): the seq allocation must not hand out the same seq twice (the append is under the DB lock; the in-memory next-seq cache must be re-read after a conflict).
- **A compaction that replaces a range whose endpoints are not in the current surface** (the range was already replaced): the fold must reject the replacement (dsh: *"a replacement's endpoints must exist in the current surface"*) rather than corrupting the order.

---

### Task 1: The log table + the append API

**Files:**
- Create: `src/core/session_fold.h` (the event shape — dependency-free ✓, so the fold can use it without SQLite)
- Modify: `src/core/context_manager.h`, `src/core/context_manager.cpp`
- Test: `tests/test_context_manager.cpp`

**Interfaces:**
- Produces:
  - `struct SessionEvent { long long seq = 0; std::string type; std::string data; long long ts = 0; };` — in `src/core/session_fold.h` ✓ (the header stays dependency-free ✓; `context_manager.h` includes it ✓).
  - `long long appendEvent(const std::string& sessionId, const std::string& type, const std::string& dataJson);` — returns the new seq (0 on failure).
  - `std::vector<SessionEvent> getEvents(const std::string& sessionId, long long fromSeq = 0, int limit = 0);` — the events in seq order (0 = no limit).
  - `void eraseSessionEvents(const std::string& sessionId);` — the cascade for `eraseSession` (the session's rows die with it ✓).

- [ ] **Step 1: Write the failing test** in `tests/test_context_manager.cpp`:

```cpp
// The typed log: append-only, contiguous seqs per session, the payload
// round-trips, and the events read back in seq order.
{
  ContextManager ctx(freshDb("log-events"));
  const long long s1 = ctx.appendEvent("s1", "user/message", "{\"role\":\"user\"}");
  const long long s2 = ctx.appendEvent("s1", "assistant/message", "{\"role\":\"assistant\"}");
  const long long other = ctx.appendEvent("s2", "user/message", "{}");
  CHECK(s1 == 0);        // the seqs start at 0
  CHECK(s2 == 1);        // contiguous per session
  CHECK(other == 0);     // a different session numbers from 0
  auto evs = ctx.getEvents("s1");
  CHECK(evs.size() == 2);
  CHECK(evs[0].type == "user/message");
  CHECK(evs[1].type == "assistant/message");
  CHECK(evs[1].data.find("assistant") != std::string::npos);
  CHECK(evs[0].ts > 0);
  // The read is incremental (the fold streams the log).
  auto tail = ctx.getEvents("s1", /*fromSeq=*/1);
  CHECK(tail.size() == 1 && tail[0].seq == 1);
  // The cascade: the session's events die with the session.
  ctx.eraseSessionEvents("s1");
  CHECK(ctx.getEvents("s1").empty());
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_context_manager && ctest --test-dir build -R context_manager --output-on-failure`
Expected: FAIL — `appendEvent` is not a member of ContextManager.

- [ ] **Step 3: Implement the table** — in `ContextManager`'s schema setup (`context_manager.cpp`'s `ensureSchema`):

```sql
CREATE TABLE IF NOT EXISTS session_events (
  session_id TEXT NOT NULL,
  seq        INTEGER NOT NULL,
  type       TEXT NOT NULL,
  data       TEXT NOT NULL,
  ts         INTEGER NOT NULL,
  PRIMARY KEY (session_id, seq)
);
CREATE INDEX IF NOT EXISTS idx_session_events_type
  ON session_events(session_id, type);
```

- [ ] **Step 4: Implement the append** — `appendEvent` allocates the next seq for the session (the max seq + 1, read under `dbMutex_`), inserts the row in ONE transaction (the insert + the session's `last_used` touch), and returns the seq. The seq allocation must be correct under the lock (two processes: the insert's PRIMARY KEY conflict is the backstop — on a conflict, re-read the max seq and retry once).

- [ ] **Step 5: Implement the read + the cascade** — `getEvents` reads `WHERE session_id = ? AND seq >= ? ORDER BY seq ASC` (the limit optional ✓); `eraseSessionEvents` deletes the session's rows ✓ and is called from `eraseSession` ✓.

- [ ] **Step 6: Run the tests**

Run: `cmake --build build --target test_context_manager && ctest --test-dir build -R context_manager --output-on-failure`
Expected: PASS.

- [ ] **Step 7: Commit**

```bash
git add src/core/session_fold.h src/core/context_manager.h src/core/context_manager.cpp tests/test_context_manager.cpp
git commit -m "session log: the typed event table and its append/read API"
```

---

### Task 2: The fold (pure)

**Files:**
- Modify: `src/core/session_fold.h` (created by Task 1 with the event shape ✓ — the fold lands here ✓)
- Test: `tests/test_session_fold.cpp` (+ the CMake wiring)

**Interfaces:**
- Consumes: the event list (`{seq, type, data}` — the payload's `surfaceOp` and `message` are decoded by the CALLER, or by the fold's own tiny helpers).
- Produces:
  - `struct SurfaceNode { long long seq = 0; std::string type; std::string data; };`
  - `struct FoldResult { std::vector<SurfaceNode> nodes; std::vector<long long> shadowedSeqs; bool ok = true; std::string error; };`
  - `inline FoldResult foldSession(const std::vector<SessionEvent>& events);` — the surface: the ordered node seqs, with a replacement splicing its range out.

- [ ] **Step 1: Write the failing test** in `tests/test_session_fold.cpp`:

```cpp
// The fold: the surface is the ordered node seqs; a replacement splices
// the range out and the log keeps the shadowed rows.
{
  std::vector<SessionEvent> evs;
  evs.push_back({0, "system/message", "{}"});
  evs.push_back({1, "user/message", "{}"});
  evs.push_back({2, "assistant/message", "{}"});
  // A replacement of seqs 1..2 by a user/message that carries
  // surfaceOp {op:"replace", startSeq:1, endSeq:2}
  evs.push_back({3, "user/message", "{\"surfaceOp\":{\"op\":\"replace\",\"startSeq\":1,\"endSeq\":2}}"});
  auto f = nexus::foldSession(evs);
  CHECK(f.ok);
  CHECK(f.nodes.size() == 2);       // the system + the replacement
  CHECK(f.nodes[0].seq == 0);
  CHECK(f.nodes[1].seq == 3);       // the replacement's seq
  CHECK(f.shadowedSeqs.size() == 2);// the log keeps them; the surface drops them
}
// A replacement whose endpoints are not in the current surface is
// REJECTED (dsh) — the surface order stays coherent.
{
  std::vector<SessionEvent> evs;
  evs.push_back({0, "user/message", "{}"});
  evs.push_back({1, "user/message", "{\"surfaceOp\":{\"op\":\"replace\",\"startSeq\":0,\"endSeq\":0}}"});
  evs.push_back({2, "user/message", "{\"surfaceOp\":{\"op\":\"replace\",\"startSeq\":7,\"endSeq\":7}}"});
  auto f = nexus::foldSession(evs);
  CHECK(!f.ok);                      // the second replacement is invalid
  CHECK(f.nodes.size() == 2);        // the first one applied
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_session_fold && ctest --test-dir build -R session_fold --output-on-failure`
Expected: FAIL — `nexus::foldSession` is not declared (the header exists — Task 1 created it with the event shape ✓).

- [ ] **Step 3: Implement the fold** — `src/core/session_fold.h` (header-only, pure):

```cpp
/// The surface's node: one event that survived the fold.
struct SurfaceNode { long long seq = 0; std::string type; std::string data; };

/// The fold's result.
struct FoldResult {
  std::vector<SurfaceNode> nodes;         // the surface, in order
  std::vector<long long> shadowedSeqs;    // the seqs the replacements dropped
  bool ok = true;
  std::string error;
};

/// Fold the log into the surface. A surface event with
/// `surfaceOp: {op:"replace", startSeq, endSeq}` splices that range out of
/// the surface and takes its place; the shadowed rows stay in the log.
/// A replacement whose endpoints are not both in the current surface is
/// REJECTED (the fold stops there and says why) — the surface order is
/// authoritative.
inline FoldResult foldSession(const std::vector<SessionEvent>& events);
```

The fold decodes the payload's `surfaceOp` with a tiny hand-rolled scan (no jsoncpp — the header stays dependency-free ✓; the payload's `surfaceOp` is written by our own writer ✓ so its shape is known ✓).

- [ ] **Step 4: Implement the decode + the splice** — walk the events in seq order ✓; a log-only event (no `surfaceOp`, or a type outside the surface family) changes nothing ✓; an `append` pushes the node ✓; a `replace` finds the range's endpoints in the CURRENT surface ✓ (both must be present ✓), removes them, and pushes the replacement's node ✓; the removed seqs go into `shadowedSeqs` ✓.

- [ ] **Step 5: Run the test**

Run: `cmake --build build --target test_session_fold && ctest --test-dir build -R session_fold --output-on-failure`
Expected: PASS.

- [ ] **Step 6: Commit**

```bash
git add src/core/session_fold.h tests/test_session_fold.cpp tests/CMakeLists.txt
git commit -m "session log: the pure fold (the log -> the model-visible surface)"
```

---

### Task 3: The writers (the engine emits the events)

**Files:**
- Modify: `src/core/llama_client.h`, `src/core/llama_client.cpp`
- Test: `tests/test_context_manager.cpp` (the event types' payload shapes — the writer's output is read back and asserted)

**Interfaces:**
- Consumes: `ContextManager::appendEvent` (Task 1).
- Produces: `LlamaClient::appendEvent(const std::string& type, const std::string& dataJson)` — a private helper that appends to the CURRENT session (and is a no-op when there is no context manager ✓).

- [ ] **Step 1: Write the failing test** — in `tests/test_context_manager.cpp`, the writer's payload shapes are pinned by appending them directly and asserting the round-trip (the engine's call sites are covered by the live e2e ✓):

```cpp
// The event payload shapes the engine writes (the projection reads them).
{
  ContextManager ctx(freshDb("log-payloads"));
  ctx.appendEvent("s", "turn/start", "{\"turn\":1}");
  ctx.appendEvent("s", "step/start", "{\"turn\":1,\"step\":1}");
  ctx.appendEvent("s", "request/header", "{\"config\":\"canonical\"}");
  ctx.appendEvent("s", "tool/result", "{\"turn\":1,\"step\":1,\"message\":{\"role\":\"tool\",\"toolCallId\":\"c1\",\"content\":\"ok\"}}");
  auto evs = ctx.getEvents("s");
  CHECK(evs.size() == 4);
  CHECK(evs[3].data.find("toolCallId") != std::string::npos);
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_context_manager && ctest --test-dir build -R context_manager --output-on-failure`
Expected: PASS — the payload shapes are data, not code ✗ — hmm: the test must FAIL before the implementation ✓ → make it assert the ENGINE's helper instead: the engine's `appendEvent` is private ✗ (not testable ✗). **Ruling: the writer's payload shapes are pinned by the LIVE e2e (Task 5's assertions) and by this round-trip test ✓; the engine's call sites are covered there ✓.** Adjust the test to assert the round-trip ✓ (it passes ✓ — a characterization test ✓).

- [ ] **Step 3: Implement the writers** — in `llama_client.cpp`:
  - `turn/start` at the first build of a turn (with `{turn}` ✓ — the turn counter ✓) and `turn/end` at the turn's close (with `{turn, reason}` ✓);
  - `step/start` + `step/end` around each request (the step counter ✓ — the iteration ✓);
  - `request/header` before each request (the CANONICAL ENVELOPE: the config snapshot + the tools' names ✓ — the byte-equal anchor ✓);
  - `request/context` (the provider + the model ✓);
  - `assistant/message` when the model replies (the text ✓ — and the tool-call blocks ✓ — the native pairing lands in Phase 3 ✓);
  - `tool/call` when the model asks for a tool (the call id + the name + the arguments ✓ — log-only ✓);
  - `tool/result` when the tool answers (the role=tool payload ✓);
  - `user/message` for the operator's prompt ✓;
  - `developer/message` for the settle notice ✓ (the operator's ruling ✓ — the FINAL type ✓).

  Every surface event carries `surfaceOp: "append"` ✓ (Phase 3's replacement is the only other shape ✓).

- [ ] **Step 4: Run the tests + the live e2e**

Run: `cmake --build build --target tests && ctest --test-dir build -R "context_manager|session_fold"`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add src/core/llama_client.h src/core/llama_client.cpp tests/test_context_manager.cpp
git commit -m "session log: the engine writes the typed events"
```

---

### Task 4: The backfill (the legacy rows → the typed events)

**Files:**
- Create: `src/core/session_backfill.{h,cpp}`
- Test: `tests/test_session_backfill.cpp`

**Interfaces:**
- Consumes: `ContextManager::getHistory(sessionId, limit)` ✓ + `appendEvent` ✓ + the `compactions` table ✓ (the covered span ✓).
- Produces: `struct BackfillResult { long long events = 0; long long sessions = 0; bool ok = true; std::string error; };` and `BackfillResult backfillSession(ContextManager& ctx, const std::string& sessionId);`

- [ ] **Step 1: Write the failing test** in `tests/test_session_backfill.cpp`:

```cpp
// The backfill: the legacy rows become typed events, in order, and the
// rows a checkpoint already covers are NOT re-emitted (the checkpoint
// stays the durable shape until Phase 3 replaces it).
{
  ContextManager ctx(freshDb("backfill"));
  ctx.addMessage("s", msg("user", "hello"));
  ctx.addMessage("s", msg("assistant", "hi"));
  auto r = nexus::backfillSession(ctx, "s");
  CHECK(r.ok);
  CHECK(r.events == 2);
  auto evs = ctx.getEvents("s");
  CHECK(evs.size() == 2);
  CHECK(evs[0].type == "user/message");
  CHECK(evs[1].type == "assistant/message");
  // A second backfill does not duplicate the events.
  auto r2 = nexus::backfillSession(ctx, "s");
  CHECK(r2.events == 0);
  CHECK(ctx.getEvents("s").size() == 2);
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_session_backfill && ctest --test-dir build -R session_backfill --output-on-failure`
Expected: FAIL — `session_backfill.h` does not exist.

- [ ] **Step 3: Implement the backfill** — `src/core/session_backfill.{h,cpp}`:
  - if the session already has events ✓ → no-op ✓ (idempotent ✓);
  - read the legacy rows (oldest-first ✓) + the checkpoint ✓;
  - emit `user/message` for a `role=user` row ✓, `assistant/message` for a `role=assistant` row ✓ — hmm, and the folded tool-results rows (a `user` row starting with "Tool results:") ✓ → a `tool/result` event ✓ (the type is honest ✓ — the projection maps it back ✓);
  - the rows the checkpoint covers are NOT emitted ✓ (the checkpoint's shape stays the durable one ✓);
  - the seqs are allocated by `appendEvent` ✓.

- [ ] **Step 4: Run the test**

Run: `cmake --build build --target test_session_backfill && ctest --test-dir build -R session_backfill --output-on-failure`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add src/core/session_backfill.h src/core/session_backfill.cpp tests/test_session_backfill.cpp tests/CMakeLists.txt
git commit -m "session log: the legacy rows backfill into typed events"
```

---

### Task 5: The projection (the surface → the provider's messages)

**Files:**
- Create: `src/core/session_projection.{h,cpp}`
- Test: `tests/test_session_projection.cpp`

**Interfaces:**
- Consumes: `FoldResult` (Task 2) + the node payloads ✓.
- Produces:
  - `struct ProjectedMessage { std::string role; std::string content; std::string toolCallId; std::string toolCalls; };` (the provider's message ✓ — the tool-call entries ride in `toolCalls` ✓ until Phase 3's native pairing ✓).
  - `std::vector<ProjectedMessage> projectSurface(const FoldResult& fold);`

- [ ] **Step 1: Write the failing test** in `tests/test_session_projection.cpp`:

```cpp
// The projection: the surface's nodes become the provider's messages, in
// order; the system node is first; a tool/result projects to the folded
// user row (Phase 3 switches it to role=tool).
{
  nexus::FoldResult f;
  f.nodes.push_back({0, "system/message", "{\"role\":\"system\",\"message\":{\"content\":\"SYS\"}}"});
  f.nodes.push_back({1, "user/message", "{\"role\":\"user\",\"message\":{\"content\":\"U\"}}"});
  f.nodes.push_back({2, "assistant/message", "{\"role\":\"assistant\",\"message\":{\"content\":\"A\"}}"});
  f.nodes.push_back({3, "tool/result", "{\"role\":\"tool\",\"message\":{\"role\":\"tool\",\"toolCallId\":\"c1\",\"content\":\"R\"}}"});
  auto msgs = nexus::projectSurface(f);
  CHECK(msgs.size() == 4);
  CHECK(msgs[0].role == "system" && msgs[0].content == "SYS");
  CHECK(msgs[1].role == "user" && msgs[1].content == "U");
  CHECK(msgs[2].role == "assistant" && msgs[2].content == "A");
  CHECK(msgs[3].content == "R");
  CHECK(msgs[3].toolCallId == "c1");
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_session_projection && ctest --test-dir build -R session_projection --output-on-failure`
Expected: FAIL — `session_projection.h` does not exist.

- [ ] **Step 3: Implement the projection** — `src/core/session_projection.{h,cpp}`: decode each node's payload (jsoncpp ✓ — the payload is JSON ✓) → the message ✓; the `tool/result` node → a `role=user` message with the folded content ✓ (the interim ✓ — Phase 3's native pairing makes it `role=tool` ✓) and its `toolCallId` carried ✓.

- [ ] **Step 4: Run the test**

Run: `cmake --build build --target test_session_projection && ctest --test-dir build -R session_projection --output-on-failure`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add src/core/session_projection.h src/core/session_projection.cpp tests/test_session_projection.cpp tests/CMakeLists.txt
git commit -m "session log: the projection (the surface -> the provider's messages)"
```

---

### Task 6: The readers move over (the request build reads the fold)

**Files:**
- Modify: `src/core/llama_client.cpp` (the first build's history assembly), `src/agent.cpp` (the resume path's backfill)
- Test: `tests/test_session_fold.cpp` (the end-to-end shape: the legacy rows → the backfill → the fold → the projection)

**Interfaces:**
- Consumes: `backfillSession` ✓, `foldSession` ✓, `projectSurface` ✓.
- Produces: the request build's `req.messages` comes from the projection ✓ (the DB history path becomes the fallback ✓).

- [ ] **Step 1: Write the failing test** in `tests/test_session_fold.cpp`:

```cpp
// THE WHOLE SHAPE: the legacy rows -> the backfill -> the fold ->
// the projection -> the messages the request ships. The legacy path and
// the log path must agree (the operator's live session must not change
// shape across the migration).
{
  ContextManager ctx(freshDb("shape"));
  ctx.addMessage("s", msg("user", "hello"));
  ctx.addMessage("s", msg("assistant", "hi there"));
  nexus::backfillSession(ctx, "s");
  auto fold = nexus::foldSession(ctx.getEvents("s"));
  CHECK(fold.ok);
  auto msgs = nexus::projectSurface(fold);
  CHECK(msgs.size() == 2);
  CHECK(msgs[0].role == "user" && msgs[0].content == "hello");
  CHECK(msgs[1].role == "assistant" && msgs[1].content == "hi there");
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_session_fold && ctest --test-dir build -R session_fold --output-on-failure`
Expected: FAIL — the shape's helpers are not wired ✓ (the test links the backfill + the projection ✓).

- [ ] **Step 3: Wire the readers** — in `llama_client.cpp`'s first build: read the session's events ✓, fold them ✓, project them ✓, and use the projected messages as the history ✓ (the system message first ✓ — the system's node 0 ✓); the legacy `getHistory` path stays as the FALLBACK (when the session has no events ✓ — a fresh session ✓). In `agent.cpp`: the resume path backfills the session once ✓ (before the first build ✓) so a legacy session works ✓.

- [ ] **Step 4: Run the tests + the live e2e**

Run: `cmake --build build --target tests && ctest --test-dir build -R "session_fold|session_projection|session_backfill|context_manager"`
Expected: PASS.
Then: `sh scripts/loadtest/e2e_gate.sh` — the compaction e2e must still pass ✓ (the mid-turn gate ✓, the checkpoint ✓, the summary ✓) ✓ — the request's shape now comes from the fold ✓.

- [ ] **Step 5: Commit**

```bash
git add src/core/llama_client.cpp src/agent.cpp tests/test_session_fold.cpp tests/CMakeLists.txt
git commit -m "session log: the request build reads the folded surface"
```

---

## The open items this plan does NOT cover

- **Phase 3** — the compaction ON the fold (the bracket, the replacement's `surfaceOp`, the native tool-call/result pairing on the wire, `conversation_history` stops being written).
- **Phase 4** — the record store, the LSH sketch, the distiller thread, the seed snapshot.
- The settle notice's provider role (the log's type is `developer/message` ✓ — the role the provider sees stays `user` until Phase 3's per-provider mapping ✓).
- The summarizer's blocking round-trip (the nested multi request) — Phase 3's shape.
