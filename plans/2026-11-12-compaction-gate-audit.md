# Audit — the compaction changes (bc5867a → 6f0a173, plus the review-fix commit 2001c04)

**Date:** 2026-11-12
**Auditor:** nexus-agent (read-only audit; no code changes were made by this pass)
**Scope:** the Phase 1 compaction-gate work — `src/core/context_compaction.h`,
`src/core/llama_client.{h,cpp}`, `src/agent.cpp`, `src/config.cpp`,
`src/core/provider.h`, `src/core/context_manager.{h,cpp}`,
`schemas/config.schema.json`, `tests/test_context_compaction.cpp`,
`scripts/loadtest/e2e_gate.sh`, `scripts/loadtest/fake_sse_server.py`,
`scripts/loadtest/config.gate.json`, `AGENTS.md`.

**Method:** read the diffs and the surrounding code, read the planner standalone
against its unit tests, and traced the row-id mapping and the measured-occupancy
arithmetic by hand. No edits; the tree was not modified during the audit.

---

## 1. What the change set does

Seven functional commits under a spec/plan pair:

| Commit | Subject |
| --- | --- |
| `c74b4a8` | spec + plan: opencode's compaction shape, and the Phase 1 gate plan |
| `7a057f6` | compaction planner: opencode's 85% ceiling and a 15k-token tail |
| `e2aaf05` | compaction gate: check before every request, not once per turn |
| `5841530` | context gauge: measure the compacted shape on the provider's basis |
| `9428164` | config: `compaction_buffer_tokens` replaces the reserved-output subtraction |
| `6f0a173` | compaction tail: the keep budget must fit inside the window |
| `2001c04` | compaction gate: fix the review's findings (span, anchor, covers_id, ids, budget) |

In summary:

- The planner adopts opencode's ceiling: `window - max(floor(window * 0.15), 16000)`.
  No reserved-output subtraction; the old shape fired at 68.75% of a 262144 window.
- The verbatim tail becomes a **token** budget (`keep.tokens = 15000`), not a row
  count, and it starts at a user message so an assistant's tool calls stay with
  their results.
- The gate moves from the turn's first message assembly to
  `LlamaClient::compactIfNeeded(req)`, called before the first request, before
  every tool round, before the length-continue, and (in `2001c04`) before the
  nudge request.
- The trigger compares `max(estimate, measuredFloor)` — the provider's own
  `prompt_tokens` count is the floor, the chars/4 estimate only covers the rows
  appended since the measurement's anchor.
- The checkpoint is durable: a `compactions` table row names the summary and the
  `covers_id` it shadows; the shape survives a restart.
- `inference.reserved_context_tokens` is retired in favour of
  `inference.compaction_buffer_tokens`; the old key warns and is ignored.
- The gauge after a compaction lands on the new shape, scaled by the session's
  calibration factor (the provider's count ÷ our estimate of the shape it counted).

**Verdict on the shape:** it is right, and it matches the opencode contract the
plan named as the behavioral reference. The ceiling, the token-priced tail, the
measured floor, and the per-request gate placement are all in place and
exercised by a live e2e.

---

## 2. Findings

### 2.1 The in-turn rows never get durable ids — the checkpoint cannot cover them

**Severity: important (the one finding I would treat as a real defect before relying on this under load)**

`compactIfNeeded` builds its view from the request's own `messages` array and
takes each row's id from `req.msgRowIds`
(`src/core/llama_client.cpp:3822-3837`). The checkpoint's `covers_id` is the
last durable row in the summarized span (`lastDurableRowId`, `2001c04`).

The tool loop appends two messages per round — the assistant echo and the
tool-results user row — and persists them with `addMessage`
(`llama_client.cpp:5334-5346`). The ids land on `msgRowIds[n - 2]` and
`msgRowIds[n - 1]` — that is, only the **two most recent** entries get their
durable ids. The echo and results rows of *earlier* rounds keep the id `0` they
were pushed with (`llama_client.cpp:5310`, `5316`).

Consequence: a checkpoint that shadows several tool rounds computes a
`covers_id` from the newest durable row it can see. The rows between that
`covers_id` and the actual end of the summarized span have id `0`, so
`trimCovered` (`context_compaction.h:129-139`, "id strictly greater than
`coversId` survives") cannot exclude them after a restart — the checkpoint
claims a span it does not fully own, and the next session re-ships rows the
summary already covers.

The `msgRowIds` header comment states the contract precisely
(`llama_client.h:761-771`): "0 = not a database row (the system message, the
checkpoint summary, the length-continue's echo + nudge)". The in-turn tool-round
rows *are* database rows, so id `0` is wrong for them — the mapping is
incomplete rather than absent, which is why the defect survives the review that
added the vector.

**Note:** the ledger's Task 2 design notes describe the intended rule as "the
checkpoint's `covers_id` = the LAST NON-ZERO id in the summarized span" — which
is what the code does — but the *converse* also has to hold for the checkpoint to
be meaningful: every durable row in the span must carry a real id, otherwise the
span and the `covers_id` disagree.

### 2.2 A stored anchor of `0` makes the measured floor count every row

**Severity: important (the corollary of 2.1 — same seam)**

`noteUsage_` stores the measurement only when the anchor is usable
(`llama_client.cpp:1746-1751`: `in > 0 && anchorRowId >= 0 && !sessionId.empty()`).
An anchor of `0` passes that guard — `0 >= 0` — so a measurement can be stored
against anchor `0`.

`measuredOccupancy` then sums the estimate of **every** row whose id is greater
than the anchor (`context_compaction.h:177-185`). With the anchor at `0`, that
is the entire history. The floor becomes `measured + sum(all rows)` — an
occupancy far above the truth, which fires the trigger spuriously and, on the
next measurement, compounds.

The `2001c04` commit made the anchor follow every durable append (the prompt at
`4320`, the tool round at `5338-5339`, the steers at `4140`), which closes the
common case: the anchor is the newest durable row. The residual exposure is a
request whose newest durable row was never mapped — precisely the case 2.1
describes.

**Fix direction (not applied):** the anchor should be the newest durable row
*or* `-1`, never `0`; `noteUsage_`'s guard should read `anchorRowId > 0` and the
gate should treat a `0` anchor as "no usable measurement".

### 2.3 `compactionKeepTokens` can return `0` — the tail becomes "the newest row only"

**Severity: minor**

`compactionKeepTokens(window, bufferTokens)` returns
`min(kCompactionKeepTokens, free / 2)` where `free = window - ceiling`
(`context_compaction.h:316-321`). With an explicit `compaction_buffer_tokens`
equal to the window, `free == 0` and the budget is `0`.

In `planCompaction` the tail walk keeps the newest message unconditionally
(`context_compaction.h:261-262`: the `tailStart < history.size()` guard exempts
it), so a `0` budget means "keep the newest row, summarize everything else" —
including the whole conversation. That is a posture change driven purely by a
config value, and `planCompaction`'s `keepTokens` contract says nothing about
`0`.

The shipped configs are safe (buffer `0` → the 15% share; the gate e2e uses an
24000-token window → `free = 3600` → keep `1800`). The exposure is an operator
who sets `compaction_buffer_tokens` to the full window.

### 2.4 The retired config key is the only signal, and it is easy to miss

**Severity: minor**

`inference.reserved_context_tokens` is accepted by the schema and ignored, with
a WARN at load (`src/config.cpp:158-162`, `schemas/config.schema.json:123-127`).
That is the right shape for a deprecation. The risk is magnitude: an operator
config that set `reserved_context_tokens: 16384` now compacts at a *different*
point (85% instead of 80%) and will never learn why, except through one WARN
line in a long log.

Worth noting: the repo's own `config.json` sets neither key, so the live
configuration runs on the default 15% buffer.

### 2.5 `Provider::reservedContextTokens` is dead

**Severity: minor**

The field exists with the new comment (`src/core/provider.h:70`) but nothing
sets or reads it. The loader writes the inference-level field
(`src/config.cpp:164`), and every consumer reads `cfg.reservedContextTokens` /
`req.cfgSnap.reservedContextTokens`. A provider-level buffer override looks
available and is not.

### 2.6 The sync path (`generate()`) still carries the old once-per-turn gate

**Severity: minor (deferred by ruling M5)**

The async path got the new gate (the first request, the tool round, the
length-continue, the nudge). The sync path at `llama_client.cpp:1952-1966` still
computes its own plan and compacts inline, and it keeps the old
"compacted-fail fallback" (ship `plan.recent` without a summary). The two paths
now disagree about what "the shape" is, and roughly a hundred lines of
near-identical planner logic live in two places.

This is the **subagent child's** turn path, so the blast radius is a child's
tool loop overflowing the window — the same defect one layer down. The ledger
records this as deferred by an earlier ruling; worth keeping visible.

### 2.7 Two SQLite reads per request on the hot path

**Severity: minor (performance)**

The gate now runs before every request, and each run reads the history and the
latest checkpoint from SQLite (`llama_client.cpp:4252`, `4281`) — two reads per
request that the once-per-turn placement did not pay. The reads are on the
dispatch loop's thread, so they are serialized against every other request.

The mutex order is asserted as llama→ctx with no reverse path
(`llama_client.cpp:929-932`), and no deadlock is visible in the audit. But the
cost is real and was not measured.

### 2.8 No unit test covers the gate's behaviour

**Severity: minor (coverage gap)**

`tests/test_context_compaction.cpp` covers the planner's arithmetic thoroughly
(29 cases at HEAD). Every *gate* behaviour — the call sites, the rebuild, the
refusal path, the `covers_id` discipline, the attempt budget — is covered only
by `scripts/loadtest/e2e_gate.sh`, which is a live harness, not ctest. The unit
suite cannot catch a regression where `compactIfNeeded` stops being called, or
where the rebuild ships the wrong shape.

`2001c04` added three planner-level pins
(`test_tail_adjustment_never_eats_the_span`, `test_last_durable_row_id`,
`test_compacted_shape_fits_under_the_ceiling`) — all in the header-only layer.

### 2.9 The nudge path's usage measurement is correctly skipped, by accident

**Severity: informational**

`noteUsage_(nudgeRoot)` at `llama_client.cpp:2585` (pre-`2001c04` numbering)
passes no anchor, so the default `-1` fails the `>= 0` guard and no
measurement is stored. That is the desired behaviour — a nudge request is not
the shape the next turn ships — but it holds only because of the guard's
default. Once 2.2 tightens the guard to `> 0`, this stays correct for a
different reason, which is better.

### 2.10 Documentation and cosmetic debt

- `AGENTS.md:232` describes the tail budget as "`kCompactionKeepTokens` = 15000"
  with no mention of the window cap added in `6f0a173`. As written it describes
  the pre-`6f0a173` behaviour, where an 8K window swallowed every message and
  the compaction could never fire.
- `src/core/context_compaction.h:21` refers to the knob by the field name
  `reservedContextTokens` — correct (the field kept its name) but easy to
  misread against the retired config key.
- `tests/test_context_compaction.cpp:497` prints "(9+3 cases)" for what is now
  29 cases; the test itself calls the count "cosmetic".
- `src/core/context_compaction.h:312-314` still names the old window size
  ("a 4000-token window") in the `compactionKeepTokens` comment; the e2e that
  caught it used 8000.

---

## 3. Verification performed

- **Clean gate:** `cmake --build build --clean-first --target tests && cmake
  --build build && ctest --test-dir build` — **31/31 passed** (464.29s total;
  `subagent` 306.11s, `job_registry` 1.51s, the rest under 1s).
- **Live e2e** (`scripts/loadtest/e2e_gate.sh`, `MODE=toolgate`, a
  24000-token window): all three assertions PASS.
  - The checkpoint appeared in main request **#3** — not the first request of
    the turn — so the gate fired mid-turn.
  - The last captured request carried exactly **one** checkpoint message.
  - The summary row was visible in the pane.
  - The log line: `[compaction] checkpoint recorded: covers_id=198 tokens
    6204->51; shipping 1 verbatim`.
  - The clamp warnings show the prompt climbing (14969 → 17020 → 19071 tokens)
    before the gate brought it back.

The e2e proves the *mechanism* fires mid-turn and the shape survives into the
next request. It does not exercise findings 2.1 / 2.2: the e2e's history is
short enough that the checkpoint's `covers_id` lands on the newest durable row
anyway, so the incomplete id mapping is invisible to it.

---

## 4. Recommended order of work

1. **2.1 + 2.2 (one seam, one fix):** make every persisted in-turn row carry
   its durable id in `msgRowIds` — not just the last two of the round — and
   tighten the measurement anchor so it is the newest durable row *or* `-1`.
   Then pin it: a test that a tool round's rows keep their ids across the
   rebuild, and a test that a `0` anchor stores no measurement.
2. **2.8:** a unit-level pin for the gate's refusal path and the attempt
   budget, so the gate is not covered only by a live harness.
3. **2.6:** unify the sync and async gate paths (or record the divergence
   deliberately in the header comments).
4. **2.5, 2.10:** remove the dead provider field; bring the `AGENTS.md` tail
   sentence up to date with the window cap; fix the case count in the test's
   banner.
5. **2.3, 2.4:** decide the `0`-budget and the deprecated-key behaviour
   explicitly, and document them.

---

## 5. Housekeeping (not part of the compaction work)

- `CMakeCache.txt` and `CMakeFiles/` sit untracked at the repo root. They are
  the debris from an accidental in-tree `cmake` configure (the cache header
  names the repo root as the build directory, not `build/`). They are pure
  build artifacts, and `.gitignore` has no rule for them, which is why they
  keep surfacing in `git status`. Deleting them is safe (the real build
  directory is `build/`), but it is a filesystem mutation outside the build
  directory — it needs the operator's explicit go-ahead.
- The ledger at `.superpowers/sdd/2026-11-11-phase1-compaction-gate-plan/progress.md`
  is correctly excluded from the tree by `.superpowers/sdd/.gitignore` (rule `*`).
