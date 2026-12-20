# One JSON library, one transport shape — design

**Date:** 2026-12-04
**Status:** awaiting operator approval
**Scope:** (A) RapidJSON everywhere — one JSON dependency, no jsoncpp;
(B) one transport shape — the manual and native tool-call paths become the
same OpenAI-native shape, in and out.

---

## 1. Intent and the why

Two operator directives drive this design:

1. **"IF WE ARE USING RAPIDJSON ANYWHERE, WE USE IT EVERYWHERE. WE DO NOT NEED
   MULTIPLE JSON LIBRARY DEPENDENCIES."** Today the tree carries jsoncpp
   (a compiled shared library) as a hard `find_package(jsoncpp REQUIRED)`
   dependency, crosses the plugin ABI with `Json::Value`, and uses valijson's
   `JsonCppAdapter` for schema validation. A partial swap would leave three
   JSON stacks in the build. The directive is all-or-nothing.

2. **"INPUT/OUTPUT should be the same regardless of mechanism… IF THE PROVIDER
   DOES NOT SUPPORT NATIVE CALLS IT SHOULD SEND THE TOOL CALL THE SAME, AND
   IT SHOULD BE EXECUTED MANUALLY THE SAME. THERE SHOULD BE NO DIFFERENCE."**
   Plus: *"WHY CANT WE MAKE RESPONSE_FORMAT ENVELOPE OPENAI NATIVE SHAPE?!!!"*

The why behind (2) is not cosmetic. The audit of the current code found
that the **native path does not actually use the OpenAI-native conversation
shape**, and the **manual path never tells the model which tools exist**:

| | native provider today | manual provider today |
|---|---|---|
| request `tools` array | shipped | **never shipped** |
| request `response_format` | suppressed | strict `{messages,tool_calls}` envelope schema |
| reply carrier | server fills `message.tool_calls` | model writes the envelope as JSON **content** |
| history — **at request 1** (from the log's projection) | **native** ✓ | **native** ✓ |
| history — **at request 2+** (the live tool round) | assistant turn = the envelope **prose blob**; results = an unaddressed `role:"user"` message ✗ | same ✗ |
| executor | `parseToolCallEntry` → `executeTool` | same |

**The key finding: the target shape already exists in this codebase.** The
log's typed events carry **native-shaped** tool calls (the
`assistant/message` event's content-block array holds `toolCall` blocks
shaped `{id, type:"function", function:{name, arguments}}` —
`llama_client.cpp:3573-3587`), and the **projection layer**
(`src/core/session_projection.cpp`) maps them to **native-shaped request
messages** — an assistant message with a `tool_calls` array, and a
`role:"tool"` result message carrying `tool_call_id`, with a **pairing
guard** that falls back to `role:"user"` for an orphan result because
*"the provider rejects an orphan tool message (HTTP 400)"*
(`session_projection.cpp:103-126`). The request path builds its history
from that projection (`llama_client.cpp:2598-2645`).

So the shape is native **at the start of every request** — and is broken
by exactly one thing: the **live tool round** inside a turn
(`stepToolCallPending`), which appends

* an assistant message whose `content` is the **envelope prose blob**
  (the tool call as a JSON string inside prose), and
* a single unaddressed `role:"user"` message reading
  `"Tool results:\nTool result for …"`.

That is the divergence. The fix is not to invent a shape — it is to make
the live tool round append **exactly what the projection already
produces for the same events**.

Consequences, all verified in the source (line refs in §7):

* **The manual path cannot use tools.** `build_request_body.cpp:25-32` drops
  the `tools` array when `sendNativeTools` is false, and `prompts/system.md`
  contains no tool catalog — the model is never told a single tool name. It
  can only guess.
* **The model re-reads its own tool call out of prose** during the tool
  rounds — the one moment it matters most. The result is not addressed by
  `tool_call_id`, so a provider cannot associate result ↔ call (the
  projection's pairing guard documents the HTTP 400 this causes).
* **The internal contract is stringly-typed.** `req.content` /
  `req.finalContent` are JSON *strings*; `stepToolCallPending` re-parses
  `req.content` (`:3432`) to recover the tool calls that `stepParsingReply`
  had just parsed (`:3279-3306`). Every tool round pays a serialize →
  parse round-trip to move data between two functions in the same class.

Unification fixes all three. The two halves are sequenced, not merged:
the JSON swap lands first (mechanical, behavior-preserving), so the shape
work is written once, in RapidJSON, and no new interface is born in the
library we are deleting.

## 2. Goals, non-goals, anti-goals

**Goals**

* G1. Exactly one JSON implementation in the tree. `find_package(jsoncpp
  REQUIRED)` is gone; no `Json::Value` remains; no plugin links
  `jsoncpp_lib`; valijson validates through its RapidJSON adapter.
* G2. One wire shape for tool calls: the OpenAI-native assistant message
  `{role, content, tool_calls:[{id, type, function:{name, arguments}}]}`.
  Both transports produce it, both consume it, both persist it.
* G3. One executor and one validator for tool calls, independent of
  transport.
* G4. One typed internal reply (`AssistantReply`), so no code path
  serializes a reply to JSON and re-parses it to read it back.
* G5. The manual (schema) path ships the same `tools` catalog the native
  path ships — the model knows what it can call on every provider.
* G6. Measured, not assumed: the migration's CPU effect is quantified
  before and after (numbers in §4).

**Non-goals**

* N1. Not a JSON-schema library change: valijson stays (its RapidJSON
  adapter ships in the system package and is already installed).
* N2. Not a streaming-protocol change: SSE framing, the appdata watchdog,
  the curl-multi loop, and the retry/rotation policy are untouched.
* N3. Not a history-format migration: existing SQLite rows are read
  as-is. Old sessions replay their stored assistant text; they are not
  rewritten, and no code decodes an old envelope out of it. (Production DB
  rows are never modified — operator rule.)
* N4. Not a prompt rewrite beyond the output-format contract: the tool
  catalog still ships via the `tools` array, not as prose in the system
  prompt.

**Anti-goals (what would make this a failure)**

* A1. A dual-library state at any point in the final tree — jsoncpp and
  RapidJSON coexisting "temporarily". The plan's phases each end with
  jsoncpp fully absent from that phase's scope; the tree never links both.
* A2. A "bridge" migration that converts jsoncpp trees to RapidJSON at the
  boundary. §4 shows the conversion erases 60–95 % of the win on the
  content that matters; a bridge is a slower way to get to the same place.
* A3. Two tool-call shapes surviving "for compatibility" — the plan
  deletes the envelope shape, it does not keep it behind a flag.
* A4. A behavior change smuggled in as a refactor. The shape change is
  the point of (B), but it lands with its own tests, its own commit, and
  its own live battery — never folded into a mechanical rename.

## 3. Constraints

* C1. **The tool ABI crosses a `dlopen` boundary.** 19 tracked `.so`
  plugins export `tool_execute(const Json::Value&)`. Whatever crosses must
  have identical layout in host and plugin. Today that is guaranteed by
  "both link the same system libjsoncpp". A vendored header-only library
  gives the same guarantee more strongly (identical headers, identical
  allocator), at the cost of a rebuild of all 19 tracked binaries — which
  AGENTS.md already requires whenever plugin sources change.
* C2. **RapidJSON's DOM is a template.** `rapidjson::Value` is
  `GenericValue<UTF8<>, MemoryPoolAllocator<>>`. Both sides of the ABI
  must use the *default* instantiation, or the layout differs. This is a
  documented invariant, not an accident.
* C3. **RapidJSON's `Document` owns its strings.** A `Value` handed across
  the ABI must stay alive for the call; the host owns the `Document` and
  the plugin only reads during the call. No plugin may retain a pointer
  into the args.
* C4. **The tracked plugin binaries are build artifacts.** Any change to
  the ABI or to plugin sources requires rebuilding and committing all 19
  `.so` files.
* C5. **RapidJSON 1.1.0 is installed system-wide** (`rapidjson-dev`,
  `/usr/include/rapidjson`, plus a CMake config at
  `/usr/share/cmake/RapidJSON/RapidJSONConfig.cmake`) and is MIT-licensed.
  A vendored copy is proposed instead (§4.4) so the build has no JSON
  system dependency at all.
* C6. **The `response_format` schema is provider-visible.** Changing it
  from the envelope schema to the native-message schema changes what every
  schema-mode provider sees. This is the intended effect, but it is a
  prompt-visible change and must be live-verified, not just unit-tested.
* C7. **The `content` field replaces `messages[].message`.** The envelope
  shape allowed several reply parts per turn; the native shape has one
  content string. Multiple parts collapse to one string joined with `\n`
  — the same joining `extractReadableAssistantText` already performs for
  display.
* C8. **The schema carrier is first-class, not a fallback.** It ships the
  same `tools` catalog and produces the same native assistant message and
  the same `role:"tool"` results; the only wire difference is the
  `response_format` field that makes the model the writer. There is no
  second transcript shape and no `tool_result_role` knob: a provider that
  cannot accept `role:"tool"` cannot use tools, full stop. This is a
  functionality rule, not a compatibility one.

## 4. The measurements (what the migration actually buys)

All numbers on this machine (aarch64, `-O2`), against **real captured wire
bytes and real captured request bodies** — not synthetic shapes.

### 4.1 Where the time goes today

From the 6-turn flood run (isolated DB, fake server, 200 KB/reply),
`nexus-agent-1796383003.log`, `cpu_probe` scopes (wall-clock, worker
thread):

| scope | total | calls | µs/call |
|---|---|---|---|
| `session_log_append` | 1 531 947 | 139 | 11 021 |
| `compaction_gate_summarize` | 1 412 951 | 12 | 117 746 |
| **`req_serialize`** | **1 307 239** | **66** | **19 807** |
| **`sse_feed`** | **700 500** | **6 015** | **116** |
| `surface_build` | 227 461 | 6 | 37 910 |
| `sse_fold` | 133 543 | 6 015 | 22 |
| `delta_handoff` | 94 528 | 5 454 | 17 |
| `req_build` | 89 599 | 66 | 1 358 |
| `reply_parse` | 84 592 | 54 | 1 567 |

Corrected per-thread CPU for the same run (my earlier `/proc` tick math was
off by 100×; `TICK_MS = 1000/CLK`): **worker 8.22 s** (5 270 user + 2 950
sys), **UI 2.80 s**, total 11.32 s. The worker is I/O-bound, not CPU-bound.

The two JSON scopes — `req_serialize` + `sse_feed` — are **2.01 s of the
8.22 s worker CPU (24 %)**. That is the addressable budget.

### 4.2 SSE parse, in-situ (real adapter vs RapidJSON twin)

`/tmp/opencode/perf/sse_ab.cpp` links the **real**
`src/core/sse_adapter.cpp` and drives it with the **real captured wire
bytes** (225 056 B, 206 frames) at three chunk sizes; a RapidJSON twin
mirrors the adapter exactly; outputs are compared byte-for-byte.

| chunk | jsoncpp (production) | rapidjson (twin) | speedup | outputs |
|---|---|---|---|---|
| 4 096 B | 10 174.9 µs/stream | 3 885.8 µs/stream | **2.62×** | identical (102 events, 204 849 B) |
| 1 024 B | 12 581.6 µs/stream | 9 048.6 µs/stream | **1.39×** | identical |
| 16 384 B | 6 595.1 µs/stream | 5 263.9 µs/stream | **1.25×** | identical |

The speedup shrinks as chunks grow because the adapter's own buffer churn
(re-normalizing `raw_` per feed call) is a fixed cost that dilutes the
parse delta. The parse-only delta is stable: the microbench on the same
payload shape gives jsoncpp 18.9–22.9 µs/op (production path: a fresh
`CharReaderBuilder` + an `istringstream` **per line**) vs RapidJSON
6.8 µs/op = **2.8–3.35×**.

*Cheap alternative, measured:* hoisting the builder and using jsoncpp's
pointer parse (`CharReader::parse(begin,end,…)`, which exists in 1.9.6)
gives 12.6 µs/op — **1.85–1.87× of the RapidJSON win for a 3-line change**.
Recorded as a *fallback*, not as the plan: the operator directive is one
library, and the pointer-parse fix does not remove the dependency.

### 4.3 Request-body serialize, on the real body

The captured request bodies are **8–9.5 MB** (not the 87 KB the synthetic
bench used): the 19-tool catalog plus the accumulated flood transcript.
`/tmp/opencode/perf/bench_json4.cpp` decomposes the real 9.07 MB body:

| part | bytes | nodes | jsoncpp | RapidJSON native | bridge (convert+write) |
|---|---|---|---|---|---|
| whole body | 9 513 055 | 684 | 50 087–68 467 µs | 22 682–25 576 µs (**2.2–2.7×**) | 25 336–33 731 µs (1.7–2.0×) |
| tools catalog (19 tools) | 16 796 | 360 | 130–143 µs | 49–50 µs (**2.6–2.8×**) | 76–81 µs (1.6–1.8×) |
| messages (history) | 9 495 815 | 313 | 31 518–37 905 µs | 21 950–26 105 µs (**1.2–1.5×**) | 26 761–30 152 µs (1.05–1.4×) |

**The bridge row is the decisive one.** A half-migrated tree (jsoncpp trees
converted to RapidJSON at the boundary) keeps only 5–40 % of the win on
string-heavy history and 60–80 % on node-heavy catalog — and pays a
conversion cost on every request. Only a **native** migration pays. This
is anti-goal A2, quantified.

### 4.4 The projected effect

* `req_serialize` 1.31 s → ~0.60 s (2.2× on the real body mix).
* `sse_feed` 0.70 s → ~0.35 s (in-situ 1.25–2.6×, weighted toward the
  smaller chunk sizes the adapter actually sees).
* `reply_parse` 84.6 ms → ~23 ms (3.72× on a 64 KB reply body).
* **Net: ~1.07 s of the worker's 8.22 s CPU — about 13 %** on a
  pathological flood workload. On an ordinary turn the absolute saving is
  small; it scales with history length, because the request body is
  re-serialized every request.

**The honest framing:** the CPU win is real but modest — the worker is
I/O-bound. The migration's justification is the operator's directive
(one dependency, one shape) plus the removal of the stringly-typed reply
contract (§1), not a 3× throughput claim. The plan states this plainly so
nobody re-litigates it later.

### 4.5 Library sourcing

* **System `rapidjson-dev`** (1.1.0, MIT): `find_package(RapidJSON)` works
  here; but it keeps a JSON *system* dependency, which the directive is
  trying to remove (jsoncpp is `find_package(... REQUIRED)` today).
* **Vendored in `third_party/rapidjson/`** — header-only, ~1.4 MB, MIT.
  Matches the `third_party/nexus-tui/` precedent (the repo's existing
  header-only dependency is vendored for exactly this reason: hermetic
  builds, no FetchContent, no system package).

**Decision: vendor.** It removes the JSON system dependency entirely, keeps
the ABI's layout guarantee airtight (host and plugin compile the *same*
headers), and makes `find_package(jsoncpp REQUIRED)` → `add_subdirectory`
the only build change. The vendored copy carries `LICENSE.txt` (MIT) and a
`README` recording the upstream version + snapshot date, per the
`third_party/nexus-tui/README` convention.

## 5. Approaches considered

### 5.1 For the JSON swap

**A. Native swap, no bridge (RECOMMENDED).** Replace `Json::Value` with
`rapidjson::Document`/`rapidjson::Value` throughout; build bodies with
RapidJSON's `Writer`; parse with `Document::Parse`. Vendor the headers.
*Trade-off:* the largest single diff in the repo's history (757
`Json::Value` occurrences across 70 files + 19 plugins + the ABI).
*Why:* it is the only variant that keeps the measured win (§4.3) and the
only one that satisfies "one dependency" without a dual-library state.

**B. Bridge first, convert later.** Keep jsoncpp types, convert at the
JSON boundary. *Trade-off:* small diff, but A2 says the bridge keeps
5–40 % of the win and still ships two libraries — it fails the directive
and the measurement. Rejected.

**C. Keep jsoncpp, optimize it.** Hoist the reader, use the pointer parse,
drop the `istringstream` per line. *Trade-off:* ~1.5–1.9× on the hot parse
for a 3-line change; no dependency change; no shape unification.
*Rejected* as the answer to the directive — but recorded as the
**fallback** if the migration is ever shelved, because it is 3 lines and
1.85× of the RapidJSON win.

**D. Switch to simdjson.** *Rejected:* the operator dropped simdjson; no
valijson adapter exists for it (the RapidJSON adapter does), so it would
add a second schema-validation path.

### 5.2 For the transport unification

**E. One native shape, two carriers (RECOMMENDED).** The wire shape is the
OpenAI-native assistant message everywhere. The only difference between a
native provider and a schema provider is *who writes the JSON*:
the server (native) or the model (schema, constrained by
`response_format`). After the reply is parsed, the two are indistinguishable.

**F. Keep the envelope, rename it.** Make the `response_format` schema
describe `{messages, tool_calls}` with OpenAI-ish field names.
*Rejected:* this is a cosmetic change — the executor, the history, and the
validator would still be envelope-shaped, and the manual path would still
not ship the tool catalog. It does not deliver "no difference".

**G. Keep two shapes behind a flag.** *Rejected:* anti-goal A3. The
operator asked for one shape; a flag preserves the divergence forever.

**F** is the tempting middle and is exactly what "make the envelope
OpenAI-native shaped" could be misread to mean. The operator's own
framing — *"it should be executed manually the same… there should be no
difference"* — rules it out: the point is one execution path, not one
field name.

## 6. The design

### 6.1 The one shape

```
AssistantReply  (in-memory, typed)
├─ content      : std::string          — the prose reply to the user
└─ toolCalls    : std::vector<ToolCall>
                  └─ { id, name, args }   — args : rapidjson::Document
                                            (root = the args object)
```

`rapidjson::Document` **prohibits copying** (its copy constructor is
private; only the move constructor exists). `ToolCall` and therefore
`AssistantReply` are **move-only**: every assignment site moves
(`req.finalReply = std::move(req.reply)`), and no code copies a reply.
`std::vector<ToolCall>` and `std::vector<AssistantReply>` work because
the elements are movable.

Wire form (the only form — request history, log event, executor input):

```json
{
  "role": "assistant",
  "content": "the prose reply",
  "tool_calls": [
    { "id": "call_1", "type": "function",
      "function": { "name": "shell", "arguments": "{\"cmd\":\"ls\"}" } }
  ]
}
```

`arguments` is a **JSON-encoded string** on the wire — that is the
OpenAI-native form. The internal `ToolCall` is **flat**
(`{id, name, args}`): `parseToolCallEntry` validates that flat entry
(`tool_call_parse.h:73-79` — `name` at the top level, no `function`
object), so the wire→flat conversion is one function
(`parseNativeMessage`) at the parse boundary. Today the native path does
that conversion inline (`llama_client.cpp:3293-3300`) and the synth does
the reverse (`:3301-3306`); both disappear.

The wire entry is the nested native entry, full stop. `arguments` may be
a string (the wire form) or an inline object (some providers deliver it
that way); both are accepted as provider tolerance. The old flat wire
entry (`{"id":…,"name":…,"arguments":…}`) is not the native shape and is
deleted — the flat form exists only inside `ToolCall`.

### 6.2 The two carriers, one shape

**Both carriers are first-class.** The schema carrier is not a fallback
or a compatibility mode: it is the same native assistant message with the
model as the writer instead of the server. It ships the same `tools`
catalog, the same `tool_choice`, and produces the same history
(including `role:"tool"` results). The only difference on the wire is the
`response_format` field that tells the model to write the message itself.

| | native carrier | schema carrier |
|---|---|---|
| request `tools` | shipped | **shipped** |
| request `tool_choice` | shipped when tools ship | shipped when tools ship |
| request `response_format` | omitted | json_schema describing §6.1 |
| who writes the reply | the server | the model |
| where the reply arrives | `message.content` + `message.tool_calls` | `message.content` = the JSON text |
| parsed into | `AssistantReply` | `AssistantReply` |
| everything after | **identical** | **identical** |

The schema-mode request is therefore the native request **plus** one
`response_format` field. The schema:

```json
{ "type": "object", "additionalProperties": false,
  "properties": {
    "content":     { "type": "string" },
    "tool_calls":  { "type": "array", "items": {
      "type": "object", "additionalProperties": false,
      "properties": {
        "id":       { "type": "string" },
        "type":     { "type": "string", "enum": ["function"] },
        "function": { "type": "object", "additionalProperties": false,
          "properties": {
            "name":      { "type": "string" },
            "arguments": { "type": "string" } },
          "required": ["name", "arguments"] } },
      "required": ["id", "type", "function"] } } },
  "required": ["content", "tool_calls"] }
```

`required` appears at **every** object level — OpenAI `strict` mode
demands it (the old envelope schema missed it on the inner object). The
consequence: a tool-only reply carries `"content": ""`, a prose-only
reply carries `"tool_calls": []`. The parser reads an empty `content`
with non-empty `tool_calls` as a tool round and vice versa; both-empty is
a degenerate reply the caller handles (never a crash).

### 6.3 The unified history

**The target shape already exists** — in the log's events and in the
projection layer. The live round must call the same writer, not re-invent
it:

```json
{ "role": "assistant", "content": "<prose>",
  "tool_calls": [ { "id": "call_1", "type": "function",
                    "function": { "name": "shell", "arguments": "{…}" } } ] },
{ "role": "tool", "tool_call_id": "call_1", "content": "<tool result>" }
```

Concretely:

* `ProjectedMessage.toolCalls` becomes `std::vector<ToolCall>` (typed),
  not a JSON string; the projection parses the log's `toolCall` blocks
  once.
* One writer, `assistantHistoryMessage(const AssistantReply&)`, and one
  `toolResultMessage(id, result)`, produce **both** the live round and the
  projected history. The request path and the live path cannot drift.
* The result is `role:"tool"` with `tool_call_id` on **both** carriers.
  There is no `role:"user"` result mode. The only `role:"user"` case is
  the projection's **pairing guard** for an orphan result (an interrupted
  round, a backfilled row): the provider rejects an unpaired tool message
  with HTTP 400, so the orphan rides as user text. That is a validity
  rule for a damaged transcript, not a second shape.
* The tool message is exactly `{role, tool_call_id, content}` — no `name`
  member (OpenAI's tool message does not carry one; a strict provider may
  reject it).

The "Tool results:\n… Please use these results to answer the user."
prompt-hack disappears — the platform's own tool-result semantics carry
it, and the `role:"tool"` message says which call it answers.

### 6.4 The one executor

`parseToolCallEntry` (flat-entry structural validation) and `executeTool`
(dispatch) already exist and are transport-independent. The executor takes
`std::vector<ToolCall>` — not a JSON array it re-parses — so the
serialize→parse round-trip per tool round disappears (§1). The flat-entry
validator is invoked by `parseNativeMessage` / `parseSchemaMessage`, not
again by the executor.

### 6.5 Provider knobs (data-driven, per AGENTS.md)

| knob | default | meaning |
|---|---|---|
| `tool_call_mode` | `native` | **capability selector**, not a shape switch: `native` = the server writes the call; `schema` = the model writes the same call inside `response_format`. Both produce and consume the §6.1 shape. Rotation-wide in `inference`, per-provider override. |
| `send_tools` | `true` | ship the `tools` catalog **and** `tool_choice` in **both** modes. Escape hatch for a provider that 400s on the field. |

`send_native_tools` is renamed to `tool_call_mode` because the old name
described the provider, not our behavior: in both modes the tool call is
native-shaped. The loader maps the key; `config.json` and
`config.example.json` are updated in the same change. There is no
`tool_result_role` knob — one result shape (`role:"tool"`) on both
carriers.

### 6.6 What dies

* `src/core/llama_envelope.h` (`envelopeOf`) — all 21 call sites become
  typed `AssistantReply` assignments.
* `src/core/envelope_text.h`: `looksLikeToolCallEnvelope` (already dead in
  `src/` — only its tests reference it), `sanitizeAssistantProse`, and
  `extractReadableAssistantText` (typed replies make them unreachable —
  malformed text is nudged, never persisted as a reply).
  `parseJsonObject` survives (the typed-parse gate for every other
  payload). `opensWithBrace` survives as the **native-only** final-reply
  gate: on the native carrier the reply is prose, so brace-rooted content
  is a tool-call leak; on the schema carrier the reply **must** open with
  `{`, so the gate is not applied there.
* `src/core/response_schema.h`'s `messages[]` structural check — replaced
  by the native-message check (object, `content` string, `tool_calls`
  array, valid iff `content` is non-blank **or** `tool_calls` is
  non-empty). The structural check stays for valijson-less builds; it is
  the same check in both builds.
* The `synth` envelope rewrite (`llama_client.cpp:3293-3306`), the
  re-parse at `:3432`, the `messages[]`-walking nudge triggers
  (`:3960-3975`), and the flat-entry nudge text (`:3506-3509`).
* `schemas/default.json`'s envelope schema — replaced by the §6.2 schema.
* `tests/test_llama_envelope.cpp` and the envelope cases in
  `tests/test_envelope_text.cpp`.
* **The old `{messages:[…]}` envelope is not the native shape.** A reply
  in that shape is malformed on both carriers. This is a functionality
  change: the manual carrier stops speaking a private dialect and speaks
  the same message the native carrier speaks.

### 6.7 The turn result is typed (external drive)

`InflightRequest::finalContent` (a JSON string) becomes
`nexus::AssistantReply finalReply`; `externalResult_` becomes a typed
`TurnResult { AssistantReply reply; bool ok; }`. `takeTurnResult()`
returns it. Consequences:

* `emitReplyAndLog` reads `req.finalReply.content` directly — no
  `parseJsonObject`, no `messages[]` walk, no
  `extractReadableAssistantText`.
* `src/tools/subagent.cpp`'s `decodeChildResult` and `childOutcomeOk`
  die: `r.ok = result.ok; msg = result.reply.content;`. The error-prefix
  heuristic (`"Error: "` / `"CURL error"` / `"HTTP error"`) is replaced by
  the explicit flag the engine already knows at the error sites.
* The 21 `envelopeOf("Error: …")` sites set
  `req.finalReply.content = "Error: …"` and the flag; the UI and the
  subagent see the same text they see today.

### 6.8 The plugin ABI

`tool_execute(const Json::Value& args)` becomes
`tool_execute(const rapidjson::Value& args)`.

* Both sides compile the **vendored** headers → identical layout, identical
  default allocator (C2).
* The host owns the `Document`; the args live for the call (C3). This
  applies to **both** host paths:
  * the TUI tool loop (`ToolManager::executeTool`), where the request's
    tool-call document owns the args;
  * the MCP server (`mcp_server.cpp:215-218`), where the JSON-RPC handler
    parses `params.arguments` into a function-local `rapidjson::Document`
    that outlives the `executeTool` call.
* `ToolManager`'s own signature changes with it:
  `executeTool(name, const rapidjson::Value&)`,
  `registerVirtualTool(name, description, const rapidjson::Value& schema,
  std::function<std::string(const rapidjson::Value&)>)`, and the
  permission handler's args parameter. The virtual-tool schema is **copied
  into a host-owned `Document`** at registration (today `Json::Value`
  copies implicitly) — a stored `Value&` into the caller's document would
  dangle.
* No plugin and no virtual dispatcher may retain a pointer/reference into
  the args after returning; the contract comment says so on both sides.
* 90 `args[…]` sites across 19 plugins change from `asString()` to
  `GetString()`, `isString()` → `IsString()`, etc. — compiler-driven.
* The 19 tracked `.so` files are rebuilt and committed with the ABI change
  (C4).

*Alternative considered and rejected:* passing the args as a JSON **string**
(`tool_execute(const char* argsJson, size_t len)`) makes the ABI
library-agnostic — strictly safer than today's DOM crossing — but adds a
parse per call in every plugin and a serialize per call in the host, and
loses the DOM ergonomics the plugins rely on. Recorded as a follow-up if
the DOM crossing ever causes trouble.

## 7. Where the code is (verification map)

| fact | site |
|---|---|
| `tools` dropped on the manual path | `src/core/build_request_body.cpp:25-32` |
| `response_format` suppressed under native | `src/core/build_request_body.cpp:126-128` |
| request serialized with jsoncpp | `src/core/build_request_body.cpp:132-141` |
| the envelope schema | `schemas/default.json` |
| the manual output-format contract | `prompts/system.md:77-89` |
| the native output-format contract | `prompts/native-output-format.md` |
| native → internal envelope rewrite (`synth`) | `src/core/llama_client.cpp:3293-3306` |
| native-vs-envelope split | `src/core/llama_client.cpp:3248-3307` |
| the native-final brace gate | `src/core/llama_client.cpp:3343-3346` |
| the executor (transport-independent today) | `src/core/llama_client.cpp:3428-3500` |
| the assistant echo (prose blob) | `src/core/llama_client.cpp:3778-3781` |
| the `role:"user"` tool-results message | `src/core/llama_client.cpp:3556-3557`, `:3784-3787` |
| **the native shape that already exists** (the log's events) | `src/core/llama_client.cpp:3573-3587` (the `toolCall` blocks) |
| **the projection's native messages + the pairing guard** (`toolCalls` becomes typed) | `src/core/session_projection.cpp:38-46`, `:103-143` |
| **the request path's native-shaped history** | `src/core/llama_client.cpp:2598-2645`, `:2629-2640` |
| final content → UI emit | `src/core/llama_client.cpp:4086-4146` |
| the subagent's envelope extraction | `src/tools/subagent.cpp:273-279`, `:385-387` |
| the flat-entry validator (the internal form; the wire entry is nested) | `src/core/tool_call_parse.h:67-129` |
| the reply validator (native-message structural check) | `src/core/response_schema.h:33-118` |
| the external-drive result (envelope string) | `src/core/llama_client.h:385`, `:393`; `src/tools/subagent.cpp:268-290`, `:380-394` |
| the MCP args parse | `src/mcp/mcp_server.cpp:215-218` |
| the flat-entry nudge text | `src/core/llama_client.cpp:3506-3509` |
| the `messages[]`-walking nudge triggers | `src/core/llama_client.cpp:3960-3975` |
| the envelope writer (21 call sites) | `src/core/llama_envelope.h`; `src/core/llama_client.cpp` |
| the SSE parse (per-line builder + istringstream) | `src/core/sse_adapter.cpp:11-21` |
| the ABI crossing | `src/tools/tool_abi.h:76` |
| valijson adapter sites | `src/config.cpp:247,252`; `src/core/tool_validator.cpp` |
| the build's jsoncpp dependency | `CMakeLists.txt:45,89,169`; `tests/CMakeLists.txt` (29 links) |

## 8. What's left to the builder

* The implementation is split into **two plans**, sequenced so each ends
  with working, testable software:
  1. `plans/2026-12-04-rapidjson-everywhere-plan.md` — the JSON library
     swap (the mechanical change). Lands **first**, behavior-preserving,
     so the shape work is written once, in RapidJSON, with no jsoncpp
     type in any new interface.
  2. `plans/2026-12-04-one-transport-shape-plan.md` — the shape
     unification (the behavior change). Lands second, on the
     RapidJSON-only tree, so its diff is purely the shape.
* One call is the operator's to make if they disagree with §6:
  1. **The schema-mode request ships the `tools` array** (§6.5). Without
     it the manual carrier stays broken (the model never learns the tool
     names). With it, a provider that rejects the field needs
     `send_tools: false`.
* There is no shape decision to make: both carriers speak the §6.1
  message, both ship the catalog, and both produce `role:"tool"` results.
  `tool_call_mode` selects **who writes the call**, not what shape the
  call is.
* Everything else in this document is the builder's call, made and
  recorded here.
