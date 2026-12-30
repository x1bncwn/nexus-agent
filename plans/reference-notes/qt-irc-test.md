# qt-irc-test reference notes (2026-10-24)

Proven designs in ~/claude/qt-irc-test that nexus-agent already ports or
should port. File paths are qt-irc-test-relative; nexus-agent equivalents
noted. Keep current — this is the durable record, not a chat summary.

## ToolManager (src/bot/tool_manager.{h,cpp}) — PORTED

- tools.json declares name/description/parameters/handler per tool; the
  .so for each tool is dlopen'd (loadToolLibrary), symbols resolved via
  dlsym (`execute`, optional `setScript` for multi-script bridges).
- reload() short-circuits on tools.json mtime; force=true re-resolves
  symbols after a .so rebuild with no config touch (ReloadReport carries
  loadedNames/failedNames/skippedUnchanged). A bad config leaves the
  previous tool set intact (atomic swap under mutex_).
- executeTool schema-validates args, injects host into a declared
  `server` property when the caller omitted it, and adminOnly gates the
  model-visible catalog (getToolsJson(isAdmin)).
- nexus-agent: src/tools/tool_manager.{h,cpp} + tool_abi.h add the
  dlopen ABI with optional setters (context manager, job registry,
  skill manager, ask handler). PORT COMPLETE.

## Skill manager (src/bot/skill_manager.{h,cpp}) — PORTED

- SKILL.md frontmatter (name/description) parsed into a catalog; bodies
  load on demand — the two-phase contract (catalog in the system prompt,
  body via the skill tool). nexus-agent: src/tools/skill_manager.{h,cpp}.
  PORT COMPLETE.

## MessageBuffer (src/ui/messagebuffer.{h,cpp}) — PORTED, then exceeded

- Buffers keyed by (server, channel); QVector<RawMessage> + a cached
  formatted QString + a dirty flag; format-on-dirty; markDirty per
  mutation site. nexus-agent's TranscriptBuffer generalizes this: parts
  keyed by id, styledWindowRows as the viewport read. PORT COMPLETE.

## Memory system — PORTED 2026-11-16; LLM distill/condense SUPERSEDED
## 2026-12-30 (src/bot/memory_seed.{h,cpp}, src/bot/memory_writer.{h,cpp},
## memory_seed_helpers.cpp)

Status 2026-12-30: the design below is HISTORICAL. Nexus ported the worker
shape (2026-11-16) and grew the full machinery since (record store, sketch,
seed snapshot, guards, ledger-as-watermark). The live run then proved the
MODEL-driven distill/condense flaky (prose answers, replies outside
`message.content`, http=0 span drops — session s-20261226-144305); the
operator ruled NO REMOTE MODEL in the memory path, and the deterministic
design replaces the LLM distill/condense with C++ extraction + merge —
`plans/2026-12-30-deterministic-memory-distill-design.md`. NOTHING further
ports from the bot for memory: the seed (`nexus-seed-v1`), the
ledger/watermark, and the guards are all nexus's own already. The bot design,
in full (historical):

- **Live writer** (memory_writer.h): writeMemoryNote INSERTs into
  irc_<host>_memory with source tags — session-start / periodic /
  shutdown / operator / model — plus nick, sessionId, epoch timestamp,
  and a denormalized UTC date. Steady-clock lastWrite stamped on
  success so callers can report note age.
- **Distill worker** (memory_seed.h MemorySeedWorker): background
  thread; loop = getNextUndistilledSession (oldest session not yet in
  the distill_ledger) → getHistory(full) → buildDistillPrompt →
  generateRaw (SAME provider rotation + 429 retry as the live path —
  no separate client) → parseDistillJsonChecked → classifyDistillFacts
  → inserts; marks the session distilled even on zero facts so it
  never re-pick-loops. Catches up, then idles 60s.
- **buildDistillPrompt**: spec-pinned header + turn rows (newest at
  bottom, order preserved from input) + closing rule; optional
  knownFacts section renders already-stored facts as a do-not-restate
  list so re-distill passes emit the empty list or byte-identical
  restatements instead of paraphrased duplicates (observed live
  2026-08-23).
- **parseDistillJsonChecked** (two-layer, mirrors the chat envelope
  gate): structural (JSON array) then strict schema (every item exactly
  fact + source_hint, additionalProperties false) — all-or-nothing.
  Quality floors (2-alnum) skip individual items, not the body.
- **classifyDistillFacts**: NEW / BYTE-IDENTICAL / VARIANT against
  already-stored rows (normalized-content keyed); variants DELETE the
  old row FIRST then INSERT the new one — the order matters because a
  partial UNIQUE index on content_norm makes INSERT-then-DELETE lose
  the new row to OR-IGNORE collision (the live IGNORE-spam root cause).
- **Condense pass** (runCondensePass, same worker, interval-cadence):
  builds a condense prompt over ALL stored distill rows with their ids;
  the provider returns an explicit action list (delete/update/add by id)
  validated by parseCondenseActions under a strict anyOf grammar
  (schemas/condense.json); worker applies under unknown-id-ignore +
  a destructive-action cap.
- **Ledger** (context_manager): distill_ledger tracks per-session
  distilled state + lastDistilledId (MAX(h.id) distilled this pass) so
  only genuinely new turns re-enter the queue.

### PORTED (2026-11-16, the phase-4 capture) ✓

The WORKER SHAPE ✓ (a dedicated thread ✓ + the same provider rotation ✓
— no separate client ✓ + the two-layer output gate ✓ + the all-or-nothing
parse ✓ + the 2-alnum quality floor ✓ + "mark the session distilled even
on zero facts" ✓ so it never re-pick-loops ✓). The ledger was NOT ported:
the watermark is the LOG's own last `memory/distill` event ✓ (no second
ledger to keep in sync ✓).

### NOT PORTED — the IRC bot's DISTILL RULES (operator ruling 2026-11-16) ✗

The bot's durable facts are the CHAT's facts (the nick, the channel, the
social context ✓). A CODE AGENT's durable facts are the PROJECT's: the
conventions ✓, the build/test commands ✓, the file layout ✓, the
operator's preferences ✓, the decisions and their reasons ✓, and the
gotchas ✓. The contract names those ✓ and forbids the transient ✓ (what
you just did ✓, the current task's steps ✓, a file's contents ✓,
anything the next commit changes ✓). Copying the bot's rule set would
distill the conversation instead of the project ✓ — the operator's ruling
✓.

Also NOT ported: `classifyDistillFacts`'s DELETE-then-INSERT (the bot's
partial UNIQUE index trap ✓ — nexus-agent's store is content-addressed ✓
with a revision chain ✓ and a frozen payload ✓, so there is no
collision to dodge ✓), and the condense pass ✓ (the delete/update/add
action list ✓ — nexus-agent's store has no destructive action list ✓; a
record's revision chain IS the history ✓).

(Status 2026-12-30: the condense pass HAS since landed — G1's
LLM-executed lifecycle under deterministic guards — and the deterministic
design keeps the action-list shape with a deterministic decider under the
same guards. The DELETE-then-INSERT note still holds.)

## Compaction — LINEAGE ONLY, not an agent design (operator ruling 2026-11-11)

qt-irc-test is the codebase our harness/planner shape was ported from, but
its **compaction policy is an IRC-bot policy** and must not be treated as the
behavioral reference for nexus-agent, which is an agent with a real tool
loop.

- Its planner (`src/bot/context_compaction.h:65-99`) is evaluated **only
  inside message assembly, first entry only** — the async path at
  `src/bot/llama_client.cpp:2890-2936` (inside the `if (!req.perRequestRotator)`
  block) and the sync path at `:1373-1417`. After a tool round the request
  re-enters `BuildingBody` and *skips setup entirely*
  (`llama_client.cpp:3448-3449`), appending `priorAssistant` + `resultsMsg`
  to the existing array (`:3395-3403`).
- Why: `src/bot/context_compaction.h:12-16` — *"Compaction is gated on TOKEN
  BUDGET, never message count, and never fires per tool-exchange (aggressive
  compaction wiped the model's working memory mid-task in pkimi and it
  re-explored forever)."*
- Its only mid-turn guard is a hard 2 MB serialized-body **abort**
  (`llama_client.cpp:3427-3446`), not a compaction.
- Its token number is chars/4 only (no provider usage).

**Operator ruling:** *"we should only use qt-irc-test as reference of the
codebase we ported this agent harness and etc from, and future design, its
compaction and etc are not designed for an agent."* The per-request trigger
placement to port comes from the agent references (deepseek-harness /
kimi-code / claude-code) — see their notes. What we keep from qt-irc-test is
the planner shape and the "never destroy the model's working memory" rule
(its tool-round failure mode is a real hazard for us too).

This mismatch is the root cause of our own *"auto-compaction never fires"*
bug — see `plans/2026-11-11-compaction-trigger-investigation.md`.

## Portable to nexus-agent — IMPLEMENTED, then SUPERSEDED (status 2026-12-30)

The original recommendation list is closed: the worker shape + two-layer
gates + known-facts section + source tags landed with the 2026-11-16 port
and the G1 passes; the ledger became nexus's watermark; the classify rules
are covered by the revision chain + sketch dedup. The 2026-12-30
deterministic design
(`plans/2026-12-30-deterministic-memory-distill-design.md`) then replaced
the LLM distill/condense outright — the two-layer parse gates and the
known-facts prompt section die WITH the LLM path (there is no model output
to gate), and the condense action list survives with a deterministic
decider. What remains from the bot for memory is prior art only.

## Tests (qt-irc-test)

tests/test_memory.cpp + test_memory_seed.cpp pin the writer, the prompt
shapes, both parse gates, and classifyDistillFacts — all pure-logic, no
Qt in the include graph (forward-declared Message/MemoryRow so test TUs
stay light). Mirror this split when porting.
