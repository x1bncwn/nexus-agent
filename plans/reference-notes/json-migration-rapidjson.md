# Reference note — JSON library migration: measured costs and the native-vs-bridge finding

**Date:** 2026-12-04
**Subject:** nexus-agent's JSON stack (jsoncpp → RapidJSON) and the transport-shape unification
**Method:** microbenchmarks + an in-situ A/B against the **real** production adapter + **real** captured request bodies; per-thread CPU via `/proc` with a corrected tick conversion.

This note is durable: the numbers and the *method* are the portable lesson. The plan itself lives in `plans/2026-12-04-one-json-one-shape-design.md` and the two implementation plans beside it.

---

## 1. The headline: a bridge migration is a trap

The obvious way to migrate a jsoncpp codebase to RapidJSON is to keep the
jsoncpp types and convert at the JSON boundary. **Measured, that gives
away most of the win.**

On the **real captured request body** (9.07 MB — the 19-tool catalog plus
the accumulated transcript; the synthetic 87 KB body in the first
microbenchmark was 100× too small and told a different story):

| part | bytes | nodes | jsoncpp | RapidJSON native | bridge (convert + write) |
|---|---|---|---|---|---|
| whole body | 9 513 055 | 684 | 50 087–68 467 µs | 22 682–25 576 µs (**2.2–2.7×**) | 25 336–33 731 µs (1.7–2.0×) |
| tools catalog (19 tools) | 16 796 | 360 | 130–143 µs | 49–50 µs (**2.6–2.8×**) | 76–81 µs (1.6–1.8×) |
| messages (string-heavy) | 9 495 815 | 313 | 31 518–37 905 µs | 21 950–26 105 µs (**1.2–1.5×**) | 26 761–30 152 µs (**1.05–1.4×**) |

**The lesson:** the bridge's cost is *per node*; the writer's cost is
*per byte*. On a node-heavy payload (a JSON-Schema catalog) the bridge
keeps 60–80 % of the win. On a string-heavy payload (a long transcript)
it keeps 5–40 %. A codebase whose JSON traffic is mostly long strings
gets almost nothing from a bridge and pays the conversion on every
request.

**Corollary:** the decision "which JSON library" is really the decision
"native or bridged", and the bridge must be priced per payload shape, not
per library.

## 2. jsoncpp's hot-path waste is the per-line builder + stream

`src/core/sse_adapter.cpp` parsed every SSE `data:` line with a **fresh
`Json::CharReaderBuilder` and a fresh `std::istringstream`** — per line.
Three measurements on the same 2 KB chunk payload:

| variant | µs/op | vs production |
|---|---|---|
| A: jsoncpp production (builder + istringstream per line) | 18.86–22.91 | 1.00× |
| B: jsoncpp with a hoisted builder + the pointer parse (`CharReader::parse(begin,end,…)`, which exists in 1.9.6) | 12.60–12.69 | **1.49–1.82×** |
| C: RapidJSON `Document::Parse` | 6.78–6.84 | **2.78–3.35×** |

**The portable lesson:** before switching libraries, measure *where* the
cost is. Two-thirds of jsoncpp's deficit on this path was the harness
(per-line builder + stream), not the parser. A 3-line change captured
~55 % of the win that a whole-library migration was being considered for.
(The operator's directive was "one library, no dual state", so the cheap
fix is recorded as the **fallback**, not the answer.)

## 3. In-situ A/B beats a microbenchmark

`/tmp/opencode/perf/sse_ab.cpp` links the **real**
`src/core/sse_adapter.cpp` and drives it with the **real captured wire
bytes** (225 056 B, 206 frames from the fake server) against a RapidJSON
twin, comparing the extracted events byte-for-byte:

| chunk | jsoncpp (production) | RapidJSON (twin) | speedup | outputs |
|---|---|---|---|---|
| 4 096 B | 10 174.9 µs/stream | 3 885.8 µs/stream | 2.62× | identical (102 events, 204 849 B) |
| 1 024 B | 12 581.6 µs/stream | 9 048.6 µs/stream | 1.39× | identical |
| 16 384 B | 6 595.1 µs/stream | 5 263.9 µs/stream | 1.25× | identical |

**The lesson:** the speedup *shrinks* as the chunk grows, because the
adapter's own buffer churn (it re-normalizes `raw_` on every `feed`
call) is a fixed cost that dilutes the parse delta. A microbenchmark of
the parse alone would have reported a flat 2.8×; the in-situ number is
1.25–2.6×. **Always A/B in situ, and make the twin output-checked** — a
faster-but-wrong parser must not be able to win.

## 4. The `/proc` tick bug (measurement hygiene)

The first per-thread CPU measurement was **100× too low**: `/proc/<tid>/stat`
reports clock ticks, and the conversion divided by 1000 instead of
multiplying by `1000.0 / CLK` (CLK = 100 ticks/s ⇒ 1 tick = 10 ms).

* Wrong: worker "82 ms CPU" for a 6-turn flood run.
* Right: **worker 8.22 s** (5 270 user + 2 950 sys), UI 2.80 s, total
  11.32 s.

**The lesson:** a CPU number that contradicts a wall-clock measurement is
a unit bug until proven otherwise. Cross-check against the sum of the
`cpu_probe` scopes (wall-clock, worker-side) before believing it.

## 5. What the JSON swap is actually worth

From the 6-turn flood run's `cpu_probe` scopes (wall-clock, worker):

| scope | total | calls |
|---|---|---|
| `req_serialize` | 1 307 239 µs | 66 |
| `sse_feed` | 700 500 µs | 6 015 |
| `reply_parse` | 84 592 µs | 54 |

The two JSON-heavy scopes are **2.01 s of the worker's 8.22 s CPU (24 %)**.
The projected saving (design §4.4): **~1.07 s ≈ 13 % of worker CPU**.

**The honest framing for the next time this is argued:** the worker is
I/O-bound; a 13 % CPU cut is real but it is not a 3× throughput story.
The migration's justification is the operator's one-dependency directive
plus the removal of the stringly-typed reply contract — not the CPU.

## 6. The shape finding (the part that mattered more than the library)

The audit behind the migration found two things a library swap alone
would never have surfaced:

1. **The manual (schema) path never shipped the tool catalog.**
   `build_request_body.cpp:25-32` drops `tools` when `sendNativeTools` is
   false, and `prompts/system.md` contains no tool list — the model was
   never told a single tool name. The manual path could not use tools.
2. **The native path was not native in the history.** The provider's own
   `message.tool_calls` was rewritten into an internal envelope *string*
   and that string became the assistant message content; tool results
   went back as an unaddressed `role:"user"` message. The SSE layer
   already produced the native shape (`sse_state.h:100-119`) — the
   divergence was created *after* the transport, in the post-parse
   handling.

**The portable lesson:** when two transports are supposed to be
equivalent, audit what each one *sends*, not just what it *receives*.
The bug was invisible in the request builder (the native path looked
right) and only showed up in the conversation history.

## 7. Tooling notes (reusable)

* **Capture the real request body**: the fake server's `DUMP_REQ`
  environment variable writes every request it receives. The bodies are
  **8–9.5 MB** under a flood load — a synthetic 87 KB body is two
  orders of magnitude off and changes the conclusion (see §1).
* **Per-thread CPU**: read `/proc/<pid>/task/*/stat` fields 14–15
  (utime/stime) and multiply by `1000.0 / sysconf(_SC_CLK_TCK)`.
* **In-situ A/B harness**: compile the production `.cpp` into the
  benchmark binary and declare the factory in the test TU — do not copy
  the logic into the benchmark (a copied twin measures the copy).

---

## 8. Post-migration verification (2026-12-05, the swap landed)

The tree is now RapidJSON-only (no jsoncpp anywhere — sources, tests,
CMake, comments). Vendored **upstream `Tencent/rapidjson` @
`297637bc0a0f00dc504dbc1a47ebdaa577f8ae19`** (2026-11-03 master, carries
the `Writer::WriteString` integer-overflow fix), unpatched, INTERFACE
target `rapidjson` with `RAPIDJSON_HAS_STDSTRING=1`. `src/core/json_util.h`
is the single primitives module (one parse policy, typed member reads,
value makers).

**Same 6-turn flood run, same rig, after the swap** (compare §4/§5):

| metric | before (jsoncpp) | after (RapidJSON) | gate |
|---|---|---|---|
| worker CPU | 8.22 s | **5.26 s** (3 620 user + 1 640 sys) | < 8.22 s ✓ |
| `req_serialize` | 1.307 s / 66 calls | **0.922 s** / 66 calls | < 1.31 s ✓ |
| `sse_feed` | 0.700 s / 6 015 calls | **0.295 s** / 6 108 calls | < 0.70 s ✓ |

The projection was ~1.07 s saved; the run saved **~2.96 s of worker CPU**
(more than projected — the per-line builder/stream removal compounds with
the parse win). `req_serialize` landed between the projection (0.60 s) and
the old value; `sse_feed` beat its projection (0.35 s).

**Post-swap in-situ A/B** (`sse_ab` rebuilt against the converted adapter;
the twin is now an independent *reference*, both sides RapidJSON):
outputs byte-identical at 4 KB / 1 KB / 16 KB chunks (102 events,
204 849 B content) — production 4 290 µs/stream @4 KB vs the old jsoncpp
production's 5 837–10 175 µs on the same wire bytes.

**Live battery (fake server, isolated DB):** `nativetool` and manual `tool`
modes both render the tool row, the bounded result row and the final prose
exactly as before the swap.

## 9. Migration hazards worth remembering (each one bit for real)

* **`GetString()` returns `const char*`.** `asString() == "literal"` was a
  string compare; `GetString() == "literal"` is a **pointer** compare and
  silently fails (or worse, passes by accident). Four test sites broke this
  way. Always wrap: `std::string(v.GetString(), v.GetStringLength())` or a
  `getString` helper.
* **`Empty()` is arrays-only and asserts on an object** — objects use
  `ObjectEmpty()`. The jsoncpp `empty()` worked on both.
* **`operator[]` asserts on a missing member** (and returns a thread-local
  null in NDEBUG). Every read needs `HasMember`/`FindMember`, or the
  type-checked helpers.
* **`Document` is move-only** — every struct holding one (`SseEvent`,
  `ToolCall`, …) becomes move-only, and `vector::insert` of a range needs
  `std::make_move_iterator`.
* **Erase the member you mean.** The M11 schema sanitizer was converted to
  `props.EraseMember(it)` where the original removed only the `pattern`
  keyword — it deleted the whole property, and `additionalProperties:false`
  then rejected every real argument. Caught by `mcp_client`, not by reading.
* **A test fixture that execs a stale binary is an ABI trap.** The MCP
  tests spawned `build/nexus-agent` (pre-swap) which `dlopen`'d the freshly
  rebuilt RapidJSON-ABI plugins and mis-read every argument. Tests must run
  the binary built alongside them (`${CMAKE_BINARY_DIR}/nexus-agent`).
* **Re-measure with the real payload** (§1): the 9 MB request body is the
  case that matters; the tools catalog alone would have flattered the swap.

## 10. The transport unification (2026-12-05/06, one shape, two carriers)

The JSON swap and the transport unification were one piece of work: the
manual-envelope and the native tool-call paths differed in the MESSAGE
SHAPE, and every difference had to be paid for twice (two parsers, two
history writers, two prompts, two fake-server dialects).

**The unification.** One shape — the OpenAI-native assistant message:

```
{"role":"assistant","content":"<prose>",
 "tool_calls":[{"id":"call_1","type":"function",
                "function":{"name":"shell","arguments":"{\"cmd\":\"ls\"}"}}]}
```

— and ONE history writer (`src/core/history_message.h`) that emits the
assistant turn plus one `{"role":"tool","tool_call_id":…,"content":…}`
result per call. `tool_call_mode` (`native`|`schema`) no longer selects a
SHAPE: it selects the WRITER. `native` = the server structures the call
(`delta.tool_calls` deltas); `schema` = the model writes the same message
as text inside `response_format`. After the parse, everything is identical
(execution, history, log, UI) — proven live against both carriers: the
second request bodies have the SAME shape, and the session logs are
identical too.

**Why it matters (the measurable half).** The schema carrier used to ship
NO tools catalog, so the model could not name a tool at all; the catalog
now ships in BOTH modes. The `response_format` schema IS the native
message schema — a model that has seen one has seen the other.

**The traps (each one bit live).**

* **The schema carrier must ship the tools array.** A provider that never
  sees the catalog cannot call a tool, whatever the prompt says.
* **The nested entry is the only entry.** `{"id","type","function":{…}}` —
  the FLAT `{"id","name","arguments"}` form is a different protocol. A
  model (or a stale binary) that writes flat entries is a REJECTION, not a
  silent pass: the error must name the shape it wants.
* **A stale binary is a protocol mismatch.** The pre-unification binary
  parsed the flat form; the new prompt teaches the nested one, so the old
  binary rejected every call ("malformed tool call rejected: … 'name'") and
  the operator's live agent looked broken. The canonical `build/` binary
  must be rebuilt with the sources — `cmake --build build` must print
  `ninja: no work to do.`
* **The parse is ATOMIC.** A rejected entry leaves ZERO calls (the old code
  kept the half-parsed list and dispatched it — a poisoned turn).
* **The salvage repair must target the shape that exists.** The
  unescaped-arguments repair was rewritten for the nested
  `"function":{…"arguments":"{…}"}` form; the flat form is dead.
