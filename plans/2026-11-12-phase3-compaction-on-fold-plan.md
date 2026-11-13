# Phase 3 — the compaction on the fold, and the readers move over — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** the compaction replaces a span OF THE SURFACE (not of a database table), and the request build reads the folded log instead of `conversation_history` — the log becomes the session's only record.

**Architecture:** The log already holds the conversation (Phase 2) and the fold already knows how to splice a range out (Phase 2's `replace` path ✓). Phase 3 makes the compaction emit a `compaction/*` bracket plus a `user/message` replacement event (the framed checkpoint with `surfaceOp: {op:"replace", startSeq, endSeq}`), so the fold's surface shrinks and the log keeps everything. The compaction's `covers_id` (a `conversation_history` row id ✗) becomes the shadowed **seq range** ✗→✓. Then the request build projects the fold instead of reading the legacy table, and the legacy table stops being written.

**Tech Stack:** C++17, CMake/Ninja, jsoncpp, SQLite3, the Phase 2 pure modules (`session_fold.h`, `session_projection.h`).

**Spec:** `plans/2026-11-11-memory-system-redesign-spec.md` — §1 (the log), §2 (the surface), §3 (the compaction), §5 (the flows).

## Global Constraints

- The log is **append-only**. The compaction is a **replacement over a span**: the shadowed rows stay in the log forever.
- A replacement cites every shadowed seq (`sourceEventSeqs`) and its endpoints must exist in the current surface (the fold rejects it otherwise ✓ — already implemented ✓).
- The system prompt is the surface's node 0 and is never inside a replaced range.
- The request ships the **current** composed system prompt ✓ (the logged node 0 is the session's record ✓ — a system change is a replacement ✓).
- The compaction never fails a turn: a refused/failed compaction ships the previous shape ✓ (the Phase 1 contract ✓).
- The trigger, the ceiling and the tail are Phase 1's (opencode's shape ✓ — 85%, a 15k-token tail ✓) — Phase 3 changes WHERE the span comes from, not WHEN it fires ✓.
- The production DB is never migrated in place ✓ (the backfill writes into the fresh table ✓ — the legacy rows stay ✓).
- Doxygen-style comments only; the clean gate before every commit.

## Review Focus

- **A compaction that shadows the system node**: the fold must refuse it (the system is never inside a replaced range ✗) — the compaction must exclude node 0 from the span ✓.
- **A replacement whose endpoints are no longer in the surface** (a second compaction over an already-shadowed range ✓): the fold rejects it ✓ — the compaction must compute the span from the CURRENT surface ✓ (not from the log ✓).
- **A turn that runs while a compaction replaced the span under it** (the in-flight request's messages ✗): the replacement must not lose the in-turn exchanges ✓ (they are the newest ✓ — outside the span ✓).
- **The projection's shape after a compaction**: the request must ship [the summary][the tail] — the SAME shape the legacy checkpoint path ships ✓ (the operator's live session must not change shape ✓).
- **A legacy session that has never been backfilled**: the request build falls back to the legacy table ✓ (and the backfill runs at the resume ✓).

---

### Task 1: The compaction's span comes from the surface

**Files:**
- Modify: `src/core/context_compaction.h` (a pure span selector over the surface)
- Test: `tests/test_context_compaction.cpp`

**Interfaces:**
- Consumes: the surface's nodes (`{seq, type, data}`) + the keep budget ✓.
- Produces: `inline std::vector<SurfaceNode> selectCompactionSpan(const std::vector<SurfaceNode>& surface, long long keepTokens);` — the OLDEST nodes to summarize (the span) and — hmm, the tail is the rest ✓ (the caller keeps the rest ✓).

- [ ] **Step 1: Write the failing test** in `tests/test_context_compaction.cpp`:

```cpp
// The compaction's span: the OLDEST surface nodes, leaving the newest
// keepTokens worth of conversation verbatim. The system node is NEVER in
// the span (it is the stable prefix ✓).
{
  std::vector<nexus::SurfaceNode> surface;
  surface.push_back({0, "system/message", "{\"message\":{\"content\":\"SYS\"}}"});
  surface.push_back({1, "user/message", "{\"message\":{\"content\":\"old question\"}}"});
  surface.push_back({2, "assistant/message", "{\"message\":{\"content\":\"old answer\"}}"});
  surface.push_back({3, "user/message", "{\"message\":{\"content\":\"recent question\"}}"});
  auto span = nexus::selectCompactionSpan(surface, /*keepTokens=*/8);
  CHECK(span.size() == 2);          // the two oldest conversation nodes
  CHECK(span[0].seq == 1);
  CHECK(span[1].seq == 2);
}
// A surface that is all tail -> no span (nothing to summarize ✓).
{
  std::vector<nexus::SurfaceNode> surface;
  surface.push_back({0, "system/message", "{}"});
  surface.push_back({1, "user/message", "{\"message\":{\"content\":\"hi\"}}"});
  CHECK(nexus::selectCompactionSpan(surface, /*keepTokens=*/1000).empty());
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_context_compaction && ctest --test-dir build -R context_compaction --output-on-failure`
Expected: FAIL — `selectCompactionSpan` is not declared.

- [ ] **Step 3: Implement the selector** in `src/core/context_compaction.h` (pure ✓): walk the surface from the oldest CONVERSATION node (never node 0 ✓) while the cumulative estimate fits the keep budget; the nodes that do NOT fit are the span ✓ (the oldest ones ✓ — the tail is the newest ✓).

- [ ] **Step 4: Run the test**

Run: `cmake --build build --target test_context_compaction && ctest --test-dir build -R context_compaction --output-on-failure`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add src/core/context_compaction.h tests/test_context_compaction.cpp
git commit -m "compaction: the span comes from the surface, not the table"
```

---

### Task 1b: The native pairing (the assistant's tool calls + the results)

**Files:**
- Modify: `src/core/llama_client.cpp` (the writer's assistant/message + tool/result events), `src/core/session_projection.{h,cpp}` (the projection)

**Interfaces:**
- Produces: the assistant/message's content is a BLOCK array (the text + the tool-call entries ✓) and the tool/result projects to a `role=tool` message with its `tool_call_id` ✓.

- [ ] **Step 1: Write the failing test** in `tests/test_session_projection.cpp`:

```cpp
// The native pairing: the assistant's message carries its tool calls and
// the result is a role=tool message with the call id — the model sees its
// own calls (the shape the legacy folded rows could not express ✓).
{
  nexus::FoldResult f;
  f.nodes.push_back({0, "assistant/message",
    "{\"role\":\"assistant\",\"message\":{\"content\":["
    "{\"type\":\"text\",\"text\":\"calling\"},"
    "{\"toolCall\":{\"id\":\"c1\",\"name\":\"shell\",\"arguments\":\"{}\"}}]}}"});
  f.nodes.push_back({1, "tool/result",
    "{\"message\":{\"role\":\"tool\",\"toolCallId\":\"c1\",\"content\":\"42\"}}"});
  auto m = nexus::projectSurface(f);
  CHECK(m.size() == 2);
  if (m.size() == 2) {
    CHECK(m[0].role == "assistant");
    CHECK(m[0].content == "calling");
    CHECK(m[0].toolCalls.find("c1") != std::string::npos);
    CHECK(m[1].role == "tool");            // the pairing ✓
    CHECK(m[1].toolCallId == "c1");
    CHECK(m[1].content == "42");
  }
}
```

- [ ] **Step 2: Run the test to verify it fails**

Run: `cmake --build build --target test_session_projection && ctest --test-dir build -R session_projection --output-on-failure`
Expected: FAIL — the tool result still projects to a user row.

- [ ] **Step 3: Implement the pairing** — the projection: a `tool/result` node → `role=tool` with its `tool_call_id` ✓. The writer: the assistant/message's content is the block array (the text + one tool-call block per call ✓) and the tool/result events are PER CALL (the call id + the name + the result ✓).

- [ ] **Step 4: Run the test**

Run: `cmake --build build --target test_session_projection && ctest --test-dir build -R session_projection --output-on-failure`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add src/core/llama_client.cpp src/core/session_projection.h src/core/session_projection.cpp tests/test_session_projection.cpp
git commit -m "session log: the native pairing (the assistant's tool calls + the results)"
```

---

### Task 2: The compaction emits the bracket + the replacement

**Files:**
- Modify: `src/core/llama_client.{h,cpp}`
- Test: `scripts/loadtest/e2e_gate.sh` (the live assertion)

**Interfaces:**
- Consumes: Task 1's `selectCompactionSpan` ✓ + the fold ✓.
- Produces: the log's `compaction/start` → `compaction/summary` → the `user/message` replacement → `compaction/end` ✓.

- [ ] **Step 1: Extend the e2e** — after the compaction, the log must hold the bracket AND the replacement event ✓ (its `surfaceOp` is the replace form ✓ with the range ✓), and the NEXT turn's request must ship the summary ✓ (the surface's replacement ✓).

- [ ] **Step 2: Implement the compaction on the surface** in `compactIfNeeded`:
  1. the surface = the fold of the session's events ✓ (read the log ✓ — the gate already reads the events ✓);
  2. the span = Task 1's selector ✓;
  3. the summary = the existing summarizer over the span's content ✓;
  4. the commit: `compaction/start` ✓ → `compaction/summary` (the summary + the shadowed range + the shadowed seqs ✓) ✓ → the `user/message` replacement event (the framed checkpoint + `surfaceOp: {op:"replace", startSeq, endSeq}` ✓ + `sourceEventSeqs` ✓) ✓ → `compaction/end` ✓;
  5. the request's shape = the projection of the NEW surface ✓ (the fold reads the replacement ✓).

- [ ] **Step 3: Run the live e2e**

Run: `sh scripts/loadtest/e2e_gate.sh`
Expected: the mid-turn compaction ✓, the checkpoint in the next request ✓, the bracket in the log ✓.

- [ ] **Step 4: Commit**

```bash
git add src/core/llama_client.h src/core/llama_client.cpp scripts/loadtest/e2e_gate.sh
git commit -m "compaction: the bracket and the replacement on the surface"
```

---

### Task 3: The readers move over (the request build reads the fold)

**Files:**
- Modify: `src/core/llama_client.cpp` (the first build's assembly), `src/agent.cpp` (the resume path's backfill)
- Test: `tests/test_session_fold.cpp` (the whole shape) + the live e2e

**Interfaces:**
- Consumes: the fold ✓ + the projection ✓ + the backfill ✓.
- Produces: the request's messages = [the current system prompt ✓] + [the projected surface ✓] + [the prompt ✓].

- [ ] **Step 1: Write the failing test** in `tests/test_session_fold.cpp`:

```cpp
// THE WHOLE SHAPE: the legacy rows -> the backfill -> the fold -> the
// projection -> the messages the request ships. The legacy path and the
// log path must AGREE (the operator's live session must not change shape
// across the migration).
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
Expected: FAIL — the shape's helpers are not wired together ✓.

- [ ] **Step 3: Wire the readers** — the first build: read the events ✓ → fold ✓ → project ✓ → the messages ✓ (the system node excluded ✓ — the request ships the CURRENT composed system ✓) ✓; the legacy `getHistory` path stays the FALLBACK (a session with no events ✓). In `agent.cpp`: the resume path backfills the session once ✓ (before the first build ✓).

- [ ] **Step 4: Run the tests + the live e2e**

Run: `cmake --build build --target tests && ctest --test-dir build -R "session_fold|session_projection|session_backfill|context_manager"` and `sh scripts/loadtest/e2e_gate.sh`
Expected: PASS ✓ (the e2e's shape assertions ✓ — the requests the same messages as before ✓).

- [ ] **Step 5: Commit**

```bash
git add src/core/llama_client.cpp src/agent.cpp tests/test_session_fold.cpp tests/CMakeLists.txt
git commit -m "session log: the request build reads the folded surface"
```

---

### Task 4: The legacy table stops being written

**Files:**
- Modify: `src/core/llama_client.cpp` (the history writes), `src/core/context_manager.{h,cpp}`

**Interfaces:**
- Produces: `conversation_history` is no longer written by the engine ✓ (it stays as the backfill's source and as a read-only archive ✓).

- [ ] **Step 1: Write the failing test** — the live e2e: after a turn, the legacy table must NOT have grown ✓ while the log holds the turn ✓.

- [ ] **Step 2: Stop the writes** — the prompt's persist ✓, the tool round's persists ✓ and the final assistant's persist ✓ (the log's events carry the same content ✓).

- [ ] **Step 3: Run the live e2e**

Expected: the log holds the turn ✓, the legacy table is unchanged ✓, the compaction still fires ✓.

- [ ] **Step 4: Commit**

```bash
git add src/core/llama_client.cpp src/core/context_manager.h src/core/context_manager.cpp scripts/loadtest/e2e_gate.sh
git commit -m "session log: the legacy table stops being written"
```

---

## The open items this plan does NOT cover

- **Phase 4** — the record store, the LSH sketch, the distiller thread, the seed snapshot.
- The native tool-call/result pairing on the wire (the tool results still ride as the folded user rows ✓ — the interim ✓).
- The settle notice's provider role (the log's type is `developer/message` ✓; the role the provider sees is a per-provider knob ✓).
- The summarizer's blocking round-trip (the nested multi request).
