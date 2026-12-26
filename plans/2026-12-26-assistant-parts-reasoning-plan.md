# Assistant parts model + reasoning persistence + context threading — plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans
> to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax
> for tracking.

**Goal:** Make the assistant turn a provider-agnostic parts union
(Reasoning / Text / ToolCall), persist model reasoning as first-class typed-log
content, thread it back into the model's context per a per-provider knob, and
give the distiller access to it — mirroring the VERIFIED behavior of all three
references (opencode persists + replays reasoning with model/credential-scoped
native data; claude-code persists thinking blocks with a surgical
filter-at-request-time contract; kimi-code persists ThinkParts and re-lowers
per provider dialect).

**Architecture:** The internal model is NOT the wire model. `AssistantReply`
becomes `{parts}`; the OpenAI wire stays as it is today (content + tool_calls,
reasoning added per knob); a future Anthropic/Gemini adapter is a SERIALIZER
over the same parts — no revisit, no migration. Persistence rides the TYPED
LOG (the model's view IS the log — `compactSurface`'s contract): the
`assistant/message` event's payload gains a turn-atomic `reasoning` member;
`session_projection` lifts it onto `ProjectedMessage`; the shared history
writer emits it per the knob. `conversation_history` is LEGACY (the limit-1
fallback + session export) and stays untouched. The TUI is untouched — live
reasoning renders via the sink, replay via `transcript_events` thought_*
(both verified working; `thought_settled` payloads carry `{title, dur, body}`).

**Tech Stack:** C++17, SQLite (additive — no schema change needed: the typed
log's `data` column is already JSON), RapidJSON, the existing SSE fold +
projection + history writer.

**Spec:** the operator's rulings of 2026-12-25/26 — mirror opencode's
reasoning persistence + context threading; adopt the parts union NOW
("we shouldn't be building for only openai endpoints, we might want to add
adapters, we shouldn't have to revisit this"; "especially if its not going to
be that major"); the THINK-ACT-THINK sequence is the message list (already
interleaves correctly), the union lives WITHIN the turn. Plus the verified
reference findings (all file:line read directly 2026-12-25/26):

- **opencode** (`~/claude/opencode`): `AssistantContent = Union[Text,
  Reasoning, Tool]` (`packages/schema/src/session-message.ts:208-211`);
  reasoning part = text + provider-owned `native` + time (`:198-206`);
  persisted one-row-per-part (`packages/core/src/session/projector.ts:629`,
  `message-updater.ts:404-422`); threading rules (`to-llm-message.ts:299-317`):
  `canReplay` (same model + credential) → native replay, else PLAINTEXT;
  "reasoning is only replayed once the model moved on to output" (`:276-278`);
  empty reasoning dropped (`:334`). Compaction: token estimates COUNT
  reasoning (`compaction.ts:1318-1322`); the shrink-flatten fallback EXCLUDES
  it (`:748-753`).
- **claude-code** (`~/claude/claude-code`): thinking blocks are first-class
  persisted transcript content (`src/services/api/claude.ts:2192-2210` →
  `sessionStorage.ts` — the write path does NOT filter them,
  `isLoggableMessage` at `:4351-4367`); re-sent on resume with SURGICAL
  filtering — orphaned thinking-only messages + trailing thinking + whitespace
  assistants (`conversationRecovery.ts:191-196`, `messages.ts:2307-2322`);
  the rules-of-thinking contract (`query.ts:156-158`: thinking preserved for
  the trajectory's duration, never last); the summarizer SEES thinking
  (`compact.ts:1292-1305`); kept messages preserve their thinking siblings
  (`sessionMemoryCompact.ts:288-311`); pre-boundary thinking stops being
  re-sent but survives on disk; server-side `clear_thinking` context
  management treats old reasoning as cache fodder (`apiMicrocompact.ts:53-56,
  77-87`); signatures are model+credential-bound → stripped on fallback /
  credential change (`query.ts:924-928`, `messages.ts:5060-5064`).
- **kimi-code** (`~/claude/kimi-code`): `ThinkPart {think, encrypted?}`
  persisted unfiltered in the event-sourced `wire.jsonl` and re-lowered per
  dialect (Anthropic `thinking`+signature, OpenAI `reasoning_content` /
  `reasoning_details`); UNSIGNED thinking is stripped for known Claude models
  at send time (`anthropic/patterns.ts:6-16`). No fact store/lifecycle at all.

**The converged lifecycle contract** (all three, verified): persist reasoning
as first-class content → thread it back with per-provider gating → prune
dangling/orphaned reasoning AT REQUEST TIME → compaction counts it (opencode)
/ the summarizer sees it (claude-code) → native/encrypted blobs are
model+credential-scoped (we have NONE — our reasoning is plain text on
NIM/qwen4, which is opencode's `canReplay=false` plaintext form as our
DEFAULT form: simpler, no signature machinery).

## Global Constraints

- The OpenAI wire shape stays the contract (AGENTS.md ruling: "THE shape is
  the OpenAI-native assistant message"); the parts union is INTERNAL —
  adapters serialize FROM it, the wire never grows a parts array.
- Provider carriage is DATA-DRIVEN (AGENTS.md): the new knob is a Provider
  field, never a `#if`. NIM/qwen4's acceptance of `reasoning_content` in
  assistant history is UNVERIFIED → the knob defaults FALSE; persistence +
  display + distillation work regardless (they are local); only the wire
  carriage is gated. The operator flips it per-provider after a live check.
- No schema migration: the typed log's `data` column is JSON; reasoning
  rides the `assistant/message` event's payload. `conversation_history`
  (legacy: the limit-1 fallback at `llama_client.cpp:3016` + the session
  export at `main.cpp:2933`) is NOT touched — a follow-up may teach the
  export to read the projection; not this plan.
- The TUI is NOT touched: live reasoning renders via the sink (the thinking
  trio), replay via `transcript_events` thought_* — both verified working.
- RapidJSON only; the typed-parse contract; structural checks only.
- Doxygen-style doc comments on every new interface; thread-safety +
  lifetime contracts documented inline.
- Clean gate before EVERY commit: `cmake --build build --clean-first
  --target tests && cmake --build build && ctest --test-dir build`.

## Review Focus

- A turn interrupted mid-reasoning (Esc cut — reasoning present, no content,
  no tool_calls) → the reasoning PERSISTS (display/replay) but is DROPPED
  from the wire (the orphan rule — claude-code's `filterOrphanedThinkingOnly`
  + opencode's "replayed once the model moved on" adapted to our turn model).
- Reasoning threads with ITS OWN TURN through the tool loop (the trajectory
  rule — reasoning₁ rides turn₁, never bleeds into turn₂'s carriage).
- Knob OFF → the wire is byte-identical to today's (the 188-suite's wire
  pins stay green); knob ON → `reasoning_content` rides the assistant message
  and the wire-occupancy estimator counts it (the 2026-12-11 clamp contract).
- Legacy log events (no `reasoning` member) → the projection yields empty
  reasoning; a resumed pre-migration session behaves exactly as today.
- The distiller's work log renders reasoning bounded (`kCaptureEventCharCap`
  pattern) — one huge reasoning block cannot eat the prompt.
- Model switch (setModel, pool-scoped): plaintext reasoning needs no strip
  (no signatures — opencode's canReplay=false form is our default); the knob
  governs carriage only. Documented, not engineered around.

---

### Task 1: The parts union (assistant_reply.h — pure)

**Files:**
- Modify: `src/core/assistant_reply.h` (`AssistantReply` :55-58 — the shape
  both carriers converge to)
- Test: `tests/test_assistant_reply.cpp` (the existing suite)

**Interfaces:**
- Consumes: nothing (pure).
- Produces:
  `enum class AssistantPartKind { Reasoning, Text, ToolCall };` +
  `struct AssistantPart { AssistantPartKind kind; std::string text; nexus::ToolCall call; };` +
  `AssistantReply { std::vector<AssistantPart> parts; }` with the derived
  accessors the existing readers use: `text()` (joins the Text parts),
  `toolCalls()` (collects the ToolCall parts), `reasoning()` (concatenates
  the Reasoning parts — display/logging). Both carriers' atomic parsers
  produce parts IN ORDER (the native carrier: reasoning deltas then text then
  tool_calls; the schema carrier: the model's text message parsed into parts).
  Empty reasoning parts are dropped at parse (opencode `:334`). The existing
  `content`/`toolCalls` field readers keep working via the accessors — the
  grep list of `reply.content`/`reply.toolCalls` call sites is the migration
  checklist.

- [ ] **Step 1: Write the failing tests** — both carriers produce ordered
  parts; a reasoning+text+tool_calls reply yields [Reasoning, Text, ToolCall];
  empty reasoning dropped; the accessors reproduce the old fields exactly
  (the round-trip pin).
- [ ] **Step 2: Run it, verify FAIL.**
- [ ] **Step 3: Implement** (tagged struct — the codebase's plain-struct
  style with an enum discriminant; exhaustive switch convention documented;
  std::variant rejected: the vocabulary is wire-fixed at three channels).
- [ ] **Step 4: Run it, verify PASS.**
- [ ] **Step 5: Gate + commit** — `feat(reply): the assistant parts union — Reasoning/Text/ToolCall, adapter-ready (Task 1)`.

### Task 2: Live-round assembly — reasoning deltas into parts

**Files:**
- Modify: `src/core/llama_client.cpp` (the SSE fold's reasoning accumulation —
  `sse.onReasoning` currently feeds ONLY the sink; the fold accumulates it
  into the in-flight reply's parts alongside content/tool_calls)
- Test: the tool-loop/steer suites' existing fake-server shape
  (`tests/test_steer_rearm.cpp` / `test_tool_loop_cap.cpp` home) or a focused
  new `tests/test_reasoning_assembly.cpp` — the implementer picks the existing
  home; loopback-only.

**Interfaces:**
- Consumes: Task 1's `AssistantReply.parts`.
- Produces: the live round's `AssistantReply` carries its reasoning as a
  Reasoning part (the sink contract is UNCHANGED — the UI still gets
  ReasonChunks live).

- [ ] **Step 1: Write the failing test** — a streamed reply with a reasoning
  phase then text then a tool call: the assembled reply's parts are
  [Reasoning, Text, ToolCall] with the exact texts; the sink still fired.
- [ ] **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
- [ ] **Step 5: Gate + commit** — `feat(reply): the live round assembles reasoning into parts (Task 2)`.

### Task 3: Typed-log persistence + the projection lift

**Files:**
- Modify: `src/core/llama_client.cpp` (the turn-end event writer — the
  `assistant/message` event's payload gains a `reasoning` member when the
  reply carries reasoning; the payload is JSON, no schema change),
  `src/core/session_projection.{h,cpp}` (`ProjectedMessage` :30-42 gains
  `std::string reasoning`; `projectSurface`'s `assistant/message` fold at
  `session_projection.cpp:146` lifts the member),
  `src/core/history_message.h` (`appendProjectedHistoryMessage` :115-119 —
  the replay path's writer takes the reasoning along; carriage still gated by
  Task 4's knob — this task only PLUMBS it through)
- Test: `tests/test_session_projection.cpp` + `tests/test_transcript_events.cpp`

**Interfaces:**
- Consumes: Task 2's assembled parts.
- Produces: the typed log's `assistant/message` event carries the turn's
  reasoning (turn-atomic — one event, the reasoning + content + tool_calls of
  ONE turn); the projection lifts it; a legacy event (no member) yields empty
  reasoning (the resumed-pre-migration pin).

- [ ] **Step 1: Write the failing tests** — an event with a `reasoning`
  member projects to `ProjectedMessage.reasoning`; without it, empty; the
  round-trip (write → fold → wire) reproduces the reasoning.
- [ ] **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
- [ ] **Step 5: Gate + commit** — `feat(memory-model): reasoning persists in the typed log, lifted by the projection (Task 3)`.

### Task 4: Wire threading — the knob, the orphan rule, the trajectory

**Files:**
- Modify: `src/core/provider.h` (the `Provider` knob `sendReasoningHistory`,
  default false), `src/core/history_message.h` (`appendAssistantHistoryMessage`
  emits `reasoning_content` on the assistant message when the knob is on AND
  the turn has output; the ORPHAN RULE: a turn whose parts are reasoning-only
  — no Text, no ToolCall — carries NO reasoning on the wire — the Esc-cut
  case; the TRAJECTORY rule: the reasoning rides its own turn's message,
  never another's), `src/core/build_request_body.*` (the field's wire form —
  `reasoning_content`, the OpenAI/DeepSeek shape), `src/config.cpp` +
  `schemas/config.schema.json` + `config.example.json` (the per-provider
  knob), `src/core/llama_client.cpp` (the knob reaches the writer)
- Test: `tests/test_build_request_body.cpp` + `tests/test_request_shape.cpp`

**Interfaces:**
- Consumes: Task 3's `ProjectedMessage.reasoning` + Task 1's parts.
- Produces: knob ON → `reasoning_content` rides the assistant message (the
  wire-occupancy estimator counts it automatically — the 2026-12-11 clamp
  contract); knob OFF → the wire is byte-identical to today. The orphan rule
  drops reasoning-only turns; the trajectory rule keeps each turn's reasoning
  with its own message.

- [ ] **Step 1: Write the failing tests** — knob on/off (byte-identical wire
  when off); the orphan turn's reasoning absent from the wire but present in
  the log; two tool rounds' reasoning ride their own turns.
- [ ] **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
- [ ] **Step 5: Gate + commit** — `feat(wire): reasoning threads per the provider knob + the orphan/trajectory rules (Task 4)`.

### Task 5: Compaction + distiller integration

**Files:**
- Modify: `src/core/llama_client.cpp` (`messageText` :2314-2319 — the
  estimator AND the summarizer see the reasoning when it is on the wire
  (claude-code's summarizer-sees-thinking; opencode's token accounting);
  `captureEventText` in `src/core/memory_capture.h` :105-145 — renders the
  assistant/message event's `reasoning` member into the distiller's work log,
  bounded by the `kCaptureEventCharCap` pattern)
- Test: `tests/test_context_compaction.cpp` + `tests/test_memory_capture.cpp`

**Interfaces:**
- Consumes: Tasks 3-4's reasoning in the log + wire.
- Produces: the compaction estimate/summary counts threaded reasoning; the
  distiller distills FROM reasoning (durable decisions/gotchas live there —
  the live session's own reasoning carries audit findings); the memory plan's
  reserved fold-in ("the capture's reasoning-event rendering") is discharged
  here.

- [ ] **Step 1: Write the failing tests** — a reasoning-bearing turn counts
  in the estimate when the knob is on; the distiller's prompt renders the
  reasoning (bounded); knob off → both unchanged.
- [ ] **Step 2: FAIL.** **Step 3: Implement.** **Step 4: PASS.**
- [ ] **Step 5: Gate + commit** — `feat(memory-model): compaction counts it, the distiller reads it (Task 5)`.

### Task 6: Docs + reference notes (keep-current discipline)

**Files:**
- Modify: `AGENTS.md` (the parts model + the lifecycle contract + the knob —
  the architecture conventions section), `plans/reference-notes/claude-code.md`
  (the reasoning-persistence section: the persist→filter→compact→strip
  lifecycle), `plans/reference-notes/opencode.md` (the parts/storage/threading
  + home-memory lifecycle findings), `plans/reference-notes/kimi-code.md`
  (the ThinkPart/wire-journal findings — no fact store), and this plan's
  memory-plan cross-reference discharged.
- Test: none (docs; the existing suites stay green).

- [ ] **Step 1: Make the edits.** **Step 2: Gate.** **Step 3: Commit** —
  `docs: the parts model + the reasoning lifecycle in AGENTS.md + the reference notes (Task 6)`.

---

## Execution order

1 → 2 → 3 → 4 → 5 → 6 (linear: each task consumes the previous). Task 4 is
the operator-visible mirror; tasks 1-3 are its prerequisites; 5-6 close the
loop. The live-test rule (AGENTS.md) applies at Task 4's commit: run the app
against the fake server with the knob ON, watch a reasoning-bearing turn ride
a tool round, eyeball the request dump (`LLAMA_DUMP_REQUEST_DIR`), and verify
the knob-OFF wire is unchanged before committing.

## Out of scope (recorded so it is not "rediscovered")

- Anthropic/Gemini adapters — the parts union is THEIR seam (serialize FROM
  parts); building them is a future plan, not this one.
- Signature/encrypted-reasoning machinery — we have none (plain text on
  NIM/qwen4); opencode's canReplay native form + claude-code's signature
  stripping + kimi's encrypted blobs are documented in the reference notes
  for the day an Anthropic adapter lands.
- The >1h-idle cache-fodder policy (claude-code's `clear_thinking`) — our
  context budget + compaction already bound old reasoning; revisit only if
  provider caching demands it.
- Session-export reasoning (`session_export` reads the legacy
  `conversation_history`) — a follow-up if the operator wants reasoning in
  exports.
- The parts-union refactor of the TUI part model (`mb_part.h`) — the TUI's
  widgets are a separate union already; this plan's parts are the REPLY
  layer's, and they meet at the sink/event boundary (unchanged).