# Design — tool-loop cap (graceful stop) + markdown compaction summary + binary-guard edge holes

Date: 2026-12-12. Operator-approved: **A3 with default cap 128**, **B1** (markdown summary
row, persisted), **fix I1–I4** from the binary-guard review. No commits without explicit
operator instruction.

Three independent workstreams, one gate. Each is TDD (RED pin → fix → GREEN → full gate).

---

## 1. The tool-loop cap — A3

### The defect

`LlamaClient::stepToolCallPending` (`src/core/llama_client.cpp:3536-3546`) counts one
iteration per tool round (`req.iteration`, per-turn — reset at request build, line 2877).
At the cap it hard-errors:

```cpp
req.finalReply.content = "Error: tool-call loop exhausted maximum iterations (64)";
req.finalOk = false;
```

The tool work is durable (the transcript keeps every tool row), but the model's handoff is
replaced by that error row — the operator sees `● Error: tool-call loop exhausted maximum
iterations (64)` and no summary of what was done or what remains. Evidence: the live agent's
own turn hit it legitimately (`nexus-agent-1797033944.log`, iter 0..64; one `shell` call
alone ran 270 s — `tool_exec=270024953us/1x`).

### The reference contract (opencode)

`packages/core/src/session/runner/max-steps.ts` + `runner/llm.ts:261-277`:

- The step limit is **per agent and optional** (`agent.info.steps`); unset = unbounded.
- At the limit opencode does **not** error. It sends **one final step** with
  `toolChoice: "none"` and the transcript's last message augmented with
  `MAX_STEPS_PROMPT`: tools are disabled for that step, and the model MUST answer with
  text only — work done so far, what remains, what to do next.
- The turn therefore ends **gracefully, with the work preserved**.

### The design

**A3 = opencode's graceful final step + a configurable cap.**

1. **Config knob** — `inference.max_tool_iterations` (integer, default **128**).
   Rotation-wide (an engine-level bound, not a provider one): `nexus::LlamaConfig`
   → `req.maxToolIterations` (request snapshot, like `cfgSnap`).
   - 0 or negative = unbounded (opencode's "unset" shape) — the operator opts out of the
     runaway defense deliberately.
   - The knob is logged at INFO when it is not the default.

2. **The final step** — when `req.iteration >= maxToolIterations` and the model asks for
   another tool call:
   - `req.finalStepNoTools = true` — the request's next body ships **no tools catalog**
     and **no tool_choice**. The native carrier then *cannot* emit a call (there is no
     schema to name); the schema carrier's text-shaped call is dropped by the engine
     (prose is kept).
   - The last message of the request carries opencode's `MAX_STEPS_PROMPT` text (ported
     verbatim in spirit: tools disabled, text-only answer, work done + remaining +
     recommendations). Appended **transiently** to `req.messages` — it is NOT part of the
     durable assistant turn (same rule as the nudge messages), so the durable log keeps
     the model's real final summary as the last assistant row.
   - The request re-arms once (the same `buildAndStartAttempt` path a tool round uses).
   - The reply arrives: prose → the turn ends normally (`finalOk = true`, the prose IS the
     final reply). A tool call (schema carrier) → the calls are dropped, the prose is
     kept, the turn ends normally.
   - The cap is a **stop**, not an error: no `!error` row, no `finalOk = false`.

3. **The runaway defense stays** — the body-size cap (2 MB) and the compaction gate are
   untouched; the iteration cap is the outer bound and it now ends the turn *usefully*.

### Non-goals

- No detection of "the same call repeated" (a separate heuristic; the reference does not
  have one either). The operator can raise the cap instead.
- No change to the nudge budget or the malformed-envelope path.

### Files

- `src/core/llama_client.h` — `LlamaConfig::maxToolIterations`, `InflightRequest::
  maxToolIterations` + `finalStepNoTools`.
- `src/core/llama_client.cpp` — the cap branch, the final-step re-arm, the reply
  handling, the prompt text.
- `src/core/build_request_body.{h,cpp}` — a `suppressTools` gate on the body build.
- `src/config.cpp`, `schemas/config.schema.json`, `config.example.json`,
  `schemas/default.json` — the knob.
- `tests/test_tool_loop_cap.cpp` — the RED/GREEN pin.

---

## 2. The compaction summary — B1

### The defect

`compactSurface` surfaces the summary through the Info sink
(`src/core/llama_client.cpp:2393-2396`):

```cpp
info("compacted N message(s) (~X tokens) — the context is now this summary:");
info(summary);
```

The UI's Info handler is `appendLine("·info", ev.text)` (`src/main.cpp:3857`) → a dim
"✻ " system-note row painted from **plain text**. The markdown renderer
(`nexus::renderMarkdown` + MiniHighlight) is only on the agent-reply path (`addAgentRow`,
`main.cpp:1510-1515`). So the summary — which the summarizer writes as markdown — is
never rendered as markdown, never highlighted. It is persisted as a `line`
`{who:"·info"}` event, so a resumed session shows the same unstyled text.

### The design

**B1 = a dedicated, markdown-rendered, persisted summary row.**

1. **A distinct event** — the engine reports the summary as its own thing, not as an
   anonymous Info string. `AgentEvent` grows a `CompactionSummary` variant carrying the
   summary text (the header line stays an Info event). The engine's Info sink is
   `std::function<void(const std::string&)>`; the summary rides a sibling sink
   (`setCompactionSink`) or an Info event with a flag — decided at implementation time by
   whichever keeps the engine's sink surface smallest (the flag on the Info event is the
   smaller change and keeps ONE sink).

2. **The row** — a new transcript row kind paints:
   - the dim header ("compacted N message(s) (~X tokens) — the context is now this
     summary:"), and
   - the summary body through `renderMarkdown`/`MiniHighlight` (headings, lists, code
     fences, inline code all highlight) — no ● gutter (it is a system artifact, not a
     reply).

3. **Persisted** — the row is recorded as a transcript event (`compaction_summary` kind:
   `{header, text}`) so a resumed session paints the identical row. Live == replay.

4. The model-view side is unchanged: the `compaction/summary` session event and the
   checkpoint-framed `user/message` replacement stay exactly as they are (the model's copy
   is the checkpoint framing; the operator's copy is the markdown row).

### Files

- `src/agent.h`, `src/agent.cpp` — the event.
- `src/core/llama_client.{h,cpp}` — emit it.
- `src/main.cpp` — the row painter + the replay handler.
- `tests/test_compaction_summary_row.cpp` — the pin (the row renders markdown spans; the
  replay twin exists).

---

## 3. The binary guard — I1–I4

### The findings (code review, 2026-12-12)

- **I1** — `src/core/tool_output.h:246-247` inspects only `stdout, stderr, output,
  content, text`; the fallback (`:271-276`) judges the **raw JSON text**, where the writer
  has already escaped NUL and C0 bytes (`third_party/rapidjson/include/rapidjson/
  writer.h:385-395`). So `{"exit_code":0,"data":"<7 control bytes>"}` passes the guard
  untouched — the exact 422 class this guard exists to close. A non-object root has the
  same hole.
- **I2** — the two collapse fallbacks (`:274`, `:278`) replace the WHOLE envelope with a
  marker: the model's copy stops being JSON and the exit code is gone, contradicting the
  file's own banner ("a JSON envelope keeps its structure", "the metadata survives").
- **I3** — the background-job settle notice ships raw bytes unguarded
  (`src/tools/job_registry.cpp:421-465` → `src/agent.cpp:131-176`): a `shell` call with
  `background:true` printing the same ELF header reproduces the 422 class with the guard
  fully bypassed.
- **I4** — no pins for: a binary payload in an un-inspected field, a non-object root, the
  collapse paths, the re-serialization path, the "LOG keeps every byte" requirement, or
  live-vs-replay byte identity.

### The design

1. **One recursive walk over the DECODED tree** (fixes I1): every string member,
   recursively, is judged on its decoded value with `looksBinary`; the offending member is
   replaced **in place** with `[binary output omitted: N bytes]` (N = the member's decoded
   byte count). The envelope stays valid JSON and its metadata survives (fixes I2). The
   raw-text scan is kept only as the last-resort net for a root that is not an object.
2. **The whole-result collapse** is reserved for an unparseable root.
3. **The job-notice path** (fixes I3) runs its assembled tails through the same gate.
4. **Pins** (fixes I4): the un-inspected-field case, an array root, the collapse paths,
   the re-serialization path, "the stored log keeps every byte", and live-vs-replay byte
   identity.

### Files

- `src/core/tool_output.h` — the walk.
- `src/tools/job_registry.cpp`, `src/agent.cpp` — the notice gate.
- `tests/test_tool_output.cpp`, `tests/test_memory_capture.cpp` — the pins.

---

## 4. The gate

`cmake --build build-cat --clean-first --target tests && cmake --build build-cat &&
ctest --test-dir build-cat --output-on-failure` — all green (the tree currently sits at
**76/76**). The tracked `tools/lib/libtool_*.so` are rebuilt whenever a plugin source
changes (the job-notice gate touches `job_registry.cpp`, which is **not** a plugin — the
plugin sources are unchanged unless the gate lands in one). Live-test (fake SSE server,
isolated `db_path`) for the UI work (B1 touches `src/main.cpp`).
