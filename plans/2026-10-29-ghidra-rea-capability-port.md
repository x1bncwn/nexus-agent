# Ghidra + REA capability port (2026-10-29)

**Goal:** fold the portable capabilities of the two new reference codebases
into nexus-agent, and close the two operator-flagged gaps with them:
(a) a serious slash-command overhaul ("like a real code agent"), (b) a
compressed KV/context with a real memory seed.

**Why now:** the operator named `~/claude/ghidra` and `~/claude/rea` as
reference codebases to take advantage of (2026-10-29), and REA's own
conclusion is that it has NO agent loop, NO subagents, NO KV compression,
NO IRC, NO lanes — so those gaps stay ours to build, but we now have
proven designs for their SHAPE.

**Durable inputs:** `plans/reference-notes/ghidra.md`,
`plans/reference-notes/rea.md` (one doc per codebase, kept current).

**Constraints (unchanged):** no model-specific code; data-driven knobs;
Doxygen comments only (`///` / `/** */`) — no banner comments; the actor
model (one ordered mailbox; the worker loop IS the curl-multi dispatch
loop); no network calls while holding `LlamaClient::mutex_`; the tool-path
invariant (dlopen for compiled tools, `registerVirtualTool` for MCP);
clean gate before every commit; commits are operator-gated.

---

## Task A — Slash-command overhaul (operator-flagged, HIGH)

**Shape (REA workflow contracts + Ghidra metadata headers):** a slash
command is not a bare verb but a DECLARATIVE CONTRACT:

```
name          /investigate            flat command name
category      analysis.docs           dotted path (the /help grouping)
description   one line                the completion list line
aliases       ["inv"]                 optional
objective     what the command is for (the prompt preamble)
steps         [{instruction, tools[]}] ordered, ADVISORY ("optional
                                     starting points, not a required
                                     sequence")
args          typed schema            completion queries the same source
                                     of truth as the dispatcher
```

**Contract rules:**
1. ONE registry is the source of truth for the dispatcher, `/help`, the
   completion list, and the prompt body (REA: `promptCompletion.ts` queries
   the same providers the tools use).
2. User-supplied arguments render as **JSON data, explicitly labeled "not
   instructions"** (REA promptContracts.ts:133) — the prompt-injection
   guard for every command that interpolates user text.
3. Steps are advisory, never a script (REA).
4. The catalog is BUDGETED: the `/help` rendering and the advertised
   schemas are compacted to a byte budget, never truncated mid-word (REA
   compactInputSchema.ts).
5. History + completion are keyboard-complete (the picker contract already
   in `main.cpp`): up/down history, tab completion, Esc cancels without
   swallowing keys.

**Files:** new `src/core/slash_commands.{h,cpp}` (the registry + the
contract struct + the prompt renderer, header-only or small TU); the
dispatcher + `/help` in `src/main.cpp`; the registry JSON in
`config.json`-adjacent data (a committed `commands.json`, key-free) or in
`tools/tools.json`-style sibling file.

**Tests:** `tests/test_slash_commands.cpp` — the registry parses, `/help`
groups by category, the budget compacts, the argument rendering marks user
text as data, unknown commands produce the honest error envelope, aliases
resolve. Pure logic, no TUI.

**Done when:** `/help` renders a categorized, described list; every
registered command has a live completion; a command with args renders the
"JSON data, not instructions" block; the registry is the ONLY source of
truth (the dispatcher, the help, the completion, and the prompt body all
read it).

---

## Task B — Compressed KV/context + the memory seed (operator-flagged, HIGH)

**Shape:** REA's seed snapshot + Ghidra's LSH sketch.

1. **The seed snapshot (REA):** the subagent spawn hands the child a
   canonical, hash-committed snapshot of the parent's distilled facts
   instead of the raw history copy:
   - format id (`nexus-seed-v1`), byte + entry caps,
   - a sha256 COMMITMENT recorded in the child's session memory,
   - a ledger of what was actually consumed.
   Source of the facts: the parent's compacted checkpoint summary + the
   distilled facts tables (the 2026-10-26 memory-distill port).
2. **The compressed index (Ghidra):** each memory record gains a fixed-size
   weighted token-hash sketch (sorted, deduped) + a
   `memory_band(band, bucket, memory_id)` index table (deterministic band
   seed). `remember` MERGES near-duplicate memories instead of appending;
   the seed selection picks memories by SIMILARITY to the current prompt,
   not by recency.
3. **The payload vs the index split (REA):** the LLM summary is the payload;
   the sketch is the index. Retrieval = indexed lookup, not a scan.

**Files:** `src/core/memory_sketch.{h,cpp}` (CRC32 + weighted vector +
band hashing, deterministic seed); `src/core/context_manager.{h,cpp}` (the
`memory_band` table + the merge path + the sketch column);
`src/tools/subagent.{h,cpp}` (the seed snapshot builder); the seed
commitment in the child's session memory.

**Tests:** `tests/test_memory_sketch.cpp` (band determinism, near-duplicate
detection, no false collapse on disjoint texts, sketch size bound) +
`tests/test_subagent.cpp` (the seed snapshot: format id, caps, commitment
digest, the consumption ledger).

**Done when:** a spawned child receives a bounded, committed seed snapshot
(the raw history copy is gone); `remember` merges near-duplicates; a memory
lookup by similarity is an indexed band probe.

---

## Task C — Tool-result budget contract (REA) — MEDIUM

**Shape:** REA's `detail: summary | complete` + retained parent + typed
overflow + paging.

- A tool may declare `detail` in its schema; the default for large results
  is `summary` with the complete result RETAINED and a pointer
  (`parent_result_id`) in the inline payload.
- The result encoder MEASURES bytes/code-units and REFUSES on overflow
  (never a mid-string cut); the error is typed and carries the next step.
- Our existing spill-file convention (`[output truncated; full output: P]`)
  stays the retained-result mechanism — it becomes the pointer, not an
  admission.
- Target-derived content (web/file) keeps the untrusted marker, formalized
  as a contract.

**Files:** `src/tools/tool_manager.{h,cpp}` (the detail knob + the
retained-result id), `src/core/llama_client.cpp` (the encoder + the typed
overflow envelope), `tools/tools.json` (the per-tool declaration).

**Tests:** `tests/test_tool_result_budget.cpp` — the budget refusal, the
retained pointer, the typed error, the untrusted marker.

---

## Task D — Scheduler priority gate + event coalescing (Ghidra) — MEDIUM

- **Priority gate (Ghidra AnalysisScheduler/AutoAnalysisManager):** an
  interactive request preempts queued subagent waves; identical pending
  work coalesces; the wave order has a deterministic tie-break.
- **Event coalescing (Ghidra DomainObjectChangeSupport):** the streaming
  chunk events batch into one UI post per tick, with a forced flush at the
  turn boundary. This is a CPU win on long streams (the O(n²)-shaped repaint
  class we already hit once).

**Constraint:** the curl-multi wait loop's contract is untouched; the
coalescing lives on the UI-post side only.

**Tests:** `tests/test_lane_nav.cpp`-style pure logic for the gate order;
a coalescing unit test (N chunks → 1 post, flush on the boundary).

---

## Task E — Optional, separate plans (NOT this plan)

- **The Ghidra lane (REA's headless bridge):** ship a Java bridge script,
  spawn `analyzeHeadless` with a deterministic argv, speak NDJSON over a
  Unix socket, ephemeral read-only project, private runtime root. A
  separate plan; it is a real feature, not a port.
- **The VT/PTY shell upgrade (Ghidra):** ANSI-aware bounded scrollback for
  the shell tool's output, plus an opt-in PTY mode. Separate plan.
- **The IRC tool (qt-irc-test port):** the operator asked for it
  (2026-10-29); qt-irc-test's IRC core is Qt-free and hand-rolled
  (`src/irc/core/{protocol,client,linebuffer,message_queue,sasl}.*` +
  `src/irc/net/ssl/socket.*`) — port the CORE only, with our fixes: cert
  verification ON (the reference uses SSL_VERIFY_NONE), no silent
  TLS→plain fallback, `getaddrinfo` + a connect timeout, and a PONG
  watchdog (the reference never parses PONG). The tool surface is OUR
  decision: a connection-state tool (connect/join/say/read) whose state
  lives in the .so.

---

## Review focus (operator)

1. Task A: is the declarative contract too heavy for a TUI agent? Does the
   "JSON data, not instructions" rendering belong in EVERY command or only
   the ones that interpolate user text?
2. Task B: is the seed snapshot the right boundary for a child (vs. a
   summary + a pointer the child pulls)?
3. Task C: does the `detail` knob belong in the tool schema (model-visible)
   or in a host-side policy?
4. Task D: does the priority gate risk starving a background wave when the
   operator keeps typing?
5. Task E: the IRC tool's shape (stateful connection in the .so vs a
   per-call stateless tool).

## Commit steps (operator-gated)

- A: `feat(commands): declarative slash-command contracts + /help catalog`
- B: `feat(memory): compressed KV sketch + committed subagent seed snapshot`
- C: `feat(tools): budgeted tool-result delivery (summary/complete + retained)`
- D: `perf(engine): priority-gated subagent waves + coalesced UI event posts`
- E (IRC): `feat(tools): irc connect/say/read tool (qt-irc-test core port)`
