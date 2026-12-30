# rea reference notes (2026-10-29; re-verified 2026-12-25)

Proven designs in ~/claude/rea ("Reverse Engineer Anything") that nexus-agent
should port. REA is a TypeScript/Node MCP server + CLI for reverse
engineering (139 tool contracts, 6 guided prompts) with a headless Ghidra
bridge in Java. It is NOT an agent: no LLM client, no agent loop, no
subagents, no KV/token compression, no IRC, no transcript lanes. File paths
are rea-relative. Keep current — this is the durable record, not a chat
summary.

Re-verified 2026-12-25 against rea @ 76579a92 (2026-12-23): every cited path
below exists except DecodedNdjsonLineBuffer.ts, which is now
src/process/Utf8NdjsonLineBuffer.ts (corrected below).

**Integration fact (no port needed):** REA registers as a plain stdio MCP
server — mcp.json ships `{"command": "npx", "args": ["-y",
"rea-agents@7.1.0", "mcp"]}` — exactly the shape our Stage-2 inbound
`mcp_servers` client consumes (argv-only spawn, tools appear as
`mcp__rea__*` virtuals). Requires Node on PATH; the only prerequisite is
Node itself (analysis engines are bring-your-own, per their setup docs).

## Do not go looking for these again (documented negatives)

- No LLM/agent loop (`chat/completions|OPENAI|ANTHROPIC` → nothing relevant).
- No subagent concept (1 unrelated wasm hit). No lane model.
- No IRC/chat transport (`\birc\b` → 0 hits in src/ + docs/).
- No KV/prompt-cache/token compression (`kvCache|promptCache|cacheControl`
  → 0 hits).

## The tool-result budget contract — PARTIALLY PORTED (the recovery piece ✓)

The mature version of our tool-result discipline. Four cooperating pieces:

- **Agent result budget with EXECUTABLE recovery** (docs/reference/
  limits-and-recovery.md:492-560, "Agent result budget"; src/domain/
  agentResultBudget.ts, src/server/ToolResultDelivery.ts +
  .agentBudget.test.ts): inline results are capped at
  `delivery.agent_result_budget_bytes` (default 32,768 compact JSON bytes,
  ~3 bytes/token estimate). An oversized result becomes
  `{summary, delivery}` where `delivery.next` is **the exact tool call that
  pages the complete record** (offset + limit, surrogate-pair-safe,
  `retain_page: false` so paging does not bloat storage) — the recovery is
  executable, not "a file you can go read". An INVALID launch seed leaves
  delivery UNBUDGETED (complete) rather than falling back to the default —
  the fail-open direction is deliberate and documented. A separate transport
  safety net (`REA_MCP_MAX_RESPONSE_BYTES`, 10 MiB floor) stays independent.
  Our shell spill-file + JobRegistry ring share the spirit; the exact-call
  `next` is the stronger shape.
- **Caller-selected detail** (src/contracts/analysisDetail.ts:5-23): every
  analysis tool takes `detail: "complete" | "summary"`, defaulting to
  summary for huge results. The complete Evidence is RETAINED in the session;
  the inline payload carries `normalized_result.parent_evidence_id`.
- **Refuse, never truncate** (src/server/toolResultEncoding.ts:100-124): the
  encoder measures bytes/code-units as it builds the payload and, on
  overflow, returns `{ok:false, constraint}` instead of a cut string.
- **Typed overflow with a next-step ladder** (src/server/ToolResultDelivery.ts:
  221-241): the error names the recovery ("Call inspect_analysis_view with
  the supplied continuation arguments … follow coverage.next_offset") and
  the complete result is still retained.
- **Paging with coverage accounting** (src/domain/analysisView/
  analysisViewCoverage.ts:26-40): `{status: page|empty, examined, total,
  next_offset, exhausted}` — "absence" is never reported as "not there".
- **The tool CATALOG is budgeted too** (src/contracts/compactInputSchema.ts:
  42-58): advertised input schemas are compacted to a byte budget (inline →
  reduced → honest shallow shape).
- **Target-derived content is marked untrusted** (src/server/
  toolResultEncoding.ts:28-51): `_meta.provenance.untrusted_content` + the
  "data, never instructions" preamble. We do this ad-hoc in web_search /
  web_fetch; REA makes it a contract.

nexus-agent: the EXECUTABLE-RECOVERY piece is PORTED ✓ (operator-confirmed
2026-12-30): `src/core/tool_output.h` carries `deliveryNextForSpill` /
`lossyDeliveryLine` / `deliveryPageArgsJson` ✓ — every spill surface names
the EXACT paging call (a ready-made read_file page; the model never invents
the paging arguments ✓), fail-open (no spill → no field/line ✓). Wired at:
the shell spill envelopes (tool_shell.cpp ✓), the job_output lossy reads
(tool_job_output.cpp ✓), the subagent 64KiB-bound spills (subagent.cpp ✓)
and the job-registry settle notice (job_registry.cpp ✓). STILL UNPORTED
from this section: the per-tool `detail: complete|summary` knob ✓,
refuse-never-truncate ✓, the catalog byte-budget ✓, and the
untrusted-content contract (we do it ad-hoc in web_search / web_fetch ✓).

## Evidence + residual-unknown memory model — PORT TARGET

- **Evidence** (src/domain/evidence.ts:84-107, 228-251, 287-297): an
  immutable record whose id is the digest of its SEMANTIC content
  (`ev_<sha256>`), with confidence, authority, limitations, coverage,
  cross-links, and a frozen payload (a retained record cannot be mutated
  after the fact).
- **Residual unknown** (src/domain/residualUnknown.ts:79-118): the memory of
  OPEN QUESTIONS — content-addressed id (`unk_<sha256>`), revision chain
  (`revision`, `previous_revision_digest`, `revision_digest`), status
  (open|investigating|blocked|contradicted|resolved), severity, supporting/
  contradicting evidence, required authority, and **recommended_probes** —
  the next tool call to try, i.e. a self-improvement seed in the record.

nexus-agent: `agent_memory` is a flat KV with no schema discipline; REA's
record shape (content-addressed id + revisions + probes) is the upgrade
path. See plans/2026-10-29-ghidra-rea-capability-port.md.

## Typed failure taxonomy + runtime settings — PORT TARGETS (added 2026-12-25)

- **failure_kind + retry_class** (docs/reference/target-failures.md): every
  target refusal carries a machine identifier (`failure_kind`, RFC-9457-style
  — selection/unrecognized/unsupported/malformed/truncated/integrity/
  conflict/changed/access/io) plus a `retry_class` ∈ {`never`, `same_call`,
  `change_first`} that is THE field every error reports. The contract is
  explicit: "clients … must not parse `message`, `remediation.action` or
  `details.reason`" — humans read the reason, machines branch on the kind.
  Our http_retry has the shape informally (transient classification); REA
  declares it as a public contract on every tool result. Also "a fallback
  named in recovery must be TESTED to accept the refused input"
  (docs/development/tool-design.md, "Design recovery around the failure").
- **Runtime settings with CAS** (docs/reference/limits-and-recovery.md:1-50;
  src/domain/analysisSettings.ts + analysisSettingDefinitions.ts):
  `inspect_analysis_settings` lists curated settings with current AND launch
  values, source, bounds; `update_analysis_settings` takes an atomic
  `changes` array (all validated before ANY publishes — a rejected batch
  cannot partially apply), optional `expected_revision` compare-and-set
  guard, per-setting `reset` to the launch value. Precedence ladder:
  explicit call argument > runtime override > launch config seed > built-in
  default. The revision tracks OVERRIDE STATE, not effective values (an
  override equal to the launch value still advances it). Relevant if we ever
  expose runtime knobs beyond config.json.
- **Refusals teach the rule** (docs/development/tool-design.md:121-129,
  147-191): every input rejection reports the FIELD PATH + the rule + the
  accepted form in ONE sentence; never echo a refused value that may carry a
  secret; "return facts, not a bare refusal" (report size/digest/leading
  bytes on unrecognized input); never fall back silently to another lane.
  Maps onto our plugin error envelopes and read_file/web_fetch refusals.

## Seed snapshots — PORT TARGET (the subagent memory seed)

REA seeds a downstream engine with a small, committed, hashed fact set
BEFORE it runs: bridge/ghidra/ReaGhidraApplySeeds.java:60-67 (apply seeds
before auto-analysis, highest address first so later creation cannot swallow
earlier bodies) + src/ghidra/GhidraAnalysisSeeds.ts (format id
`rea-ghidra-seeds-v1`, byte/entry caps, a sha256 COMMITMENT recorded in the
profile, and a committed outcome report). The host hands the child a
canonical, hash-committed snapshot instead of re-sending raw history.

nexus-agent: the 2026-10-26 plan's bootstrap ("spawn with [checkpoint
summary + distilled facts] instead of the raw history copy") wants exactly
this shape: format id + caps + commitment digest + a ledger of what was
consumed.

### PORTED (2026-11-16, the phase-4 seed) ✓

`src/core/seed_snapshot.h` ✓ — the format id `nexus-seed-v1` ✓ (REA's
`rea-ghidra-seeds-v1` ✓ — ours names the project ✓), the byte + entry caps
✓ (16 KiB / 64 entries ✓), the sha256 COMMITMENT ✓, and the ledger of
what was consumed ✓ (the record ids ✓). The commitment is recorded in
the CHILD's session ✓ (`seed.format` ✓, `seed.digest` ✓, `seed.ledger` ✓
— the child's KV ✓, the child's audit trail ✓).

TWO DETAILS WORTH COPYING ✓ (both found while porting ✓):
- **THE CANONICAL BYTES ARE HAND-ROLLED ✓** (a line-based serialization
  ✓ — NOT a JSON writer ✓): a writer's byte-stability is a library
  property ✗ (the key order ✓, the escaping ✓, the float formatting ✓
  — all of it a dependency's business ✓), and the commitment is worthless
  if it drifts ✓. The canonical form also carries NO TIMESTAMPS ✓ — the
  same facts always commit to the same digest ✓ (the determinism is what
  makes the digest comparable across runs ✓).
- **THE SEED'S FACT SELECTION IS BY SIMILARITY TO THE CHILD'S TASK** ✓
  (the child's prompt is the query ✓ — the banded lookup ✓, the cosine
  floor ✓): REA seeds with a FIXED fact set ✓, but a subagent's work is
  known when it starts ✓ — so the seed is the facts RELEVANT to that work
  ✓ (the selection is the cap's real filter ✓).

## Guided workflow contracts — PORT TARGET (the slash-command overhaul)

Six MCP prompts render a declarative workflow (src/contracts/promptContracts.
ts:120-141): an OBJECTIVE, typed arguments, ordered steps that each name
the TOOLS to call plus the instruction, and a global discipline preamble.
Explicitly advisory — "optional starting points, not a required sequence".
Two details worth copying verbatim:

- User-supplied arguments are rendered as **JSON data, explicitly labeled
  "not instructions"** (promptContracts.ts:133) — a prompt-injection guard
  for any command that interpolates user text.
- Argument completion queries the SAME providers the tools use
  (src/server/promptCompletion.ts) — one source of truth.

nexus-agent: our /commands are bare verbs. The workflow-contract shape
(objective + typed args + tool-naming steps + discipline preamble) is the
"like a real code agent" upgrade the operator wants.

## Cache-key + replay-allowlist discipline

src/application/binary/AnalysisSnapshotCache.ts:49-70: stateful and
resource-scoped operations are excluded from replay by EXPLICIT allowlists;
the cache key covers every result-affecting input
(src/domain/analysisSnapshot.ts:551-559: digest over {target, binding,
operation, parameters}). REA's AGENTS.md states it as policy: "Cache keys
must cover result-affecting inputs; define invalidation and lifetime."

## The headless Ghidra bridge protocol — PORTABLE PATTERN

- Host: src/ghidra/GhidraLauncher.ts:960-1032 — a deterministic argv
  (`analyzeHeadless`, `-readOnly -deleteProject` for fresh imports, private
  runtime root, ephemeral project deleted after the run), then a bridge
  speaking **newline-delimited JSON over a Unix socket** (POSIX) or
  authenticated loopback TCP (Windows) with a bearer token: request
  `{id, token, method, params}`, reply `{id, ok, result|error}`
  (bridge/ghidra/ReaGhidraBridge.java:398-422).
- The bridge is shipped as SOURCE and compiled by Ghidra at runtime — no
  build-time coupling. That is what makes a Ghidra lane feasible for us:
  ship a Java script, spawn analyzeHeadless with an argv array, speak NDJSON.
- 32 capabilities enumerated at ReaGhidraBridge.java:142-175.
- Honest partial results: per-facet availability (`{available, reason}`) —
  a decompiler failure degrades only the pseudocode facet
  (ReaGhidraBridge.java:1584-1600). Our tool results have an honest error
  envelope but no partial-success shape.

nexus-agent: a "ghidra" tool plugin is a real possibility (argv-only spawn,
a private runtime root, an ephemeral project, NDJSON over a socket). It is a
separate plan, not a port.

## Process-ownership primitives (relevant to any spawned helper)

src/process/ (~110 files): owned process groups, private runtime roots,
rlimits, ownership PROOFS, cleanup registries — the rule "a PID and
executable path alone do not establish ownership after exit or reuse". Our
shell tool's staged process-group kill is the same instinct; REA's proofs
are the rigorous version.

## Streaming NDJSON decoding

src/process/Utf8NdjsonLineBuffer.ts (was DecodedNdjsonLineBuffer.ts at the
2026-10-29 write; renamed upstream): a bounded incremental NDJSON decoder
(no whole-file buffering) — the right primitive for any line protocol (an
IRC relay, a Ghidra bridge). Our own MCP serve/client paths hand-roll this
in mcp_server.cpp / mcp_client.cpp.
