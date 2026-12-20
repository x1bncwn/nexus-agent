# Verification audit — the single child path + the compaction on the fold

**Date:** 2026-11-19
**Auditor:** nexus-agent (read-only audit; no code changes, no build, no git mutation)
**Scope:** three verification passes over two implementation efforts —
(1) the single-child-path plan (`plans/2026-11-19-single-child-path-plan.md`),
(2) the compaction-on-the-fold plan (`plans/2026-11-12-phase3-compaction-on-fold-plan.md`),
(3) a follow-up pass on dead code, dropped guards, and gate coverage.

**Method:** every claim below was read out of the tree — the source, the tests,
the plan/ledger documents, and the git history (read-only commands only). Where a
claim could not be confirmed from the tree, it is marked UNVERIFIABLE rather than
asserted. Nothing was rebuilt: the operator's live app runs from the main tree
and a rebuild rewrites the mapped plugin `.so` files.

---

## 0. The state this audit found

| Tree | Branch | HEAD | Working tree |
|---|---|---|---|
| `/home/x1bncwn/claude/nexus-agent` (main) | `revendor-cpptui` | `8f29603` | clean |
| `~/.local/share/opencode/worktree/17aff4/single-child-path` | `feature/single-child-path` | `015e257` | clean |

The main tree is 31 commits ahead of `origin/revendor-cpptui` and unpushed.

**The headline:** the single-child-path implementation is **not in the main tree**.
It lives on the unmerged branch `feature/single-child-path`; the main tree has
none of it. The compaction-on-the-fold work **is** committed in the main tree.

---

## 1. Pass A — the single child path (six tasks)

### 1.1 Task verdicts

| Task | Main tree `8f29603` | Branch `015e257` |
|---|---|---|
| 1 — the seed's structured descriptor | NOT DONE | DONE |
| 2 — the request-shape line reads structured fields | NOT DONE | DONE |
| 3 — the child's system event lands before the seed | NOT DONE | DONE |
| 4 — `run()` is a wave of one | NOT DONE | DONE |
| 5 — the sync engine is deleted | NOT DONE | DONE |
| 6 — the clean gate + the live proof | NOT DONE | DONE (recorded) |

Evidence for the main tree's NOT DONE: `src/core/llama_client.h:133` still
declares the sync engine's entry point; there is no `src/core/request_shape.h`;
`ProjectedMessage` carries no seed fields; the child client has no
memory-injection switch.

Evidence for the branch's DONE (all paths relative to the worktree):

- **Task 1** — `src/core/session_projection.h:43-46` carries the four seed
  fields (`seedFormat`, `seedFacts`, `seedHasCheckpoint`, `seedDigest`);
  `src/core/session_projection.cpp` lifts them from the parsed payload;
  `src/tools/subagent.{h,cpp}` write the descriptor into the seed event's
  payload; `tests/test_session_projection.cpp` pins the projection.
- **Task 2** — `src/core/request_shape.h:38` exposes the two-argument
  summary; the old text-scraping helper is gone; the async site at
  `src/core/llama_client.cpp:3561` calls the header's function and passes the
  projected messages; `tests/test_request_shape.cpp` exists and is registered
  in `tests/CMakeLists.txt`.
- **Task 3** — `src/tools/subagent.cpp` appends a `system/message` surface
  event before the seed event, guarded by the existing-event check; the
  child's first surface event is therefore the system node.
- **Task 4** — `src/tools/subagent.cpp:425` sets the request's origin to
  `run`, `:427` delegates to `runParallel` with a single request, `:507` turns
  the child's memory injection off; `src/core/llama_client.cpp:3537` guards
  the memory block on that flag; `src/core/llama_client.h:180-181,574` carry
  the setter and the member; `src/tools/subagent.h:197` carries the origin
  field; `src/tools/subagent.cpp:589-590` tags the dispatch from the origin.
- **Task 5** — the sync engine's declaration and definition are deleted; the
  rate limiter's pre-flight estimate and its allowance constant are gone with
  their test; the branch's grep for the estimate helper returns nothing.
- **Task 6** — the execution record carries the gate results and the live
  proof (the child's shape line shows the seed riding and the memory block
  absent; the dumped child request carries the seed's user message before the
  task; the child's typed log begins with the system node then the seed).

### 1.2 The plan's Review Focus items (branch)

| # | Item | Verdict |
|---|---|---|
| 1 | a failed child's body reaches the model as an `Error:`-prefixed tool result | MET (the code classifies the engine-failure prefixes as failures), but only partly pinned — see below |
| 2 | a child of an empty parent ships no seed and writes no empty seed event | MET (pinned) |
| 3 | the child's system prompt carries no memory block | MET (pinned — the child's request shows no distilled-facts section) |
| 4 | the child's first surface event is the system node, for every dispatch | MET (pinned) |
| 5 | a single child keeps its tools and a settled lane label that is not the session id | MET (the live proof's dumped request carries the tools; the settled event carries the description) |

**Gap on item 1:** the bare-fault test drives an HTTP 400, not a transport
failure, so the "bare `CURL error …` body" shape is handled in code but is not
pinned by a test. A transport-level fault reaching the model unprefixed would
not be caught by the suite.

### 1.3 Divergences between the plan text and the branch

1. **The plan's "NO commits" constraint was superseded by an operator ruling**
   recorded in the ledger ("if we use worktree we can commit", "commit and merge
   back to master after live tests"). The branch carries 11 commits; the merge
   to the main branch is the operator's call after their live test.
2. **The execution record says the bare-fault case uses an HTTP 500 server; the
   code uses HTTP 400.** Ledger and code disagree — the ledger's rationale
   (a 5xx would burn the engine's transport retries with backoff) is sound,
   but the recorded number is stale.
3. **The live proof used a different tmux socket and dump directory** than the
   plan named (the worktree's own socket and dump dir, not the main tree's).
   Harmless, but the plan's Task 6 Step 2 text is not what was run.
4. **A stale one-argument forward declaration survived the rewrite** — see
   §3.1.

---

## 2. Pass B — the compaction on the fold (main tree)

### 2.1 Task verdicts (against the Phase-3 ledger's claims)

| Task | Verdict |
|---|---|
| 1 — the pure span selector | DONE, but without the tail-starts-at-a-user rule (see §3.3) |
| 1b — the native tool-call/result pairing | DONE |
| 1c — the writers' completeness | PARTIAL — the async path writes every surface event; the sync child path writes none |
| 2 — the compaction bracket + the replacement | DONE — but two Phase-1 guards were dropped with the rewrite (see §3.2) |
| 3 — the readers move over | PARTIAL — the readers moved over, but the backfill and the legacy fallback were later removed by an operator ruling, so the ledger's Task-3 text no longer describes the tree |
| 3b — `appendEvent` takes the request's session snapshot | DONE |
| 4 — the legacy table stops being written | DONE for the async path |
| 4b — the anchor names the log's event seq | DONE (with a latent seq-0 edge for child sessions) |
| 4c / 4d — the measured surface-build cost; the gate's second read | DONE as measurement and ruling — recorded as "not fixed here", not as defects to close |

### 2.2 The Phase-1 shape is intact

- The 85% ceiling — `src/core/context_compaction.h:82` (`compactionCeiling`).
- The operator knob `inference.compaction_buffer_tokens` — `src/config.cpp`.
- The 15k-token verbatim tail, capped by the window's free space —
  `src/core/context_compaction.h:332-341`.
- The gate before every prompt-shipping request — the call sites in
  `src/core/llama_client.cpp` (the turn's first request, the tool round, the
  length-continue, the nudge).
- The calibrated occupancy gauge — `src/core/context_compaction.h:409-415`,
  applied at `src/core/llama_client.cpp:4327` and on the restart path at
  `:1020-1034`.

### 2.3 Where the code diverges from the ledger's claims

1. **The legacy fallback is gone, not present.** `src/core/llama_client.cpp:4718-4740`
   — a pre-log session ships no legacy rows; the code reads one row only to
   decide whether to emit a loud notice that the rows are an archive. The
   ledger still claims "the legacy history path stays the FALLBACK (a session
   with no events yet)". It is not.
2. **The session backfill was deleted** in a later commit — the module, its
   test, and the call site. The Phase-3 ledger's Task-3 text still asserts it
   exists.
3. **`compactedShapeFits()` has no production caller** — §3.2.
4. **The minimum-summarize economy rule is absent from the new path** — §3.2.
5. **The gauge calibration mixes bases** at
   `src/core/llama_client.cpp:4327`: the new shape's raw estimate is scaled by
   the provider's count of the *whole* shape but divided by the estimate of the
   *shadowed span* only. The restart path (`:1020-1034`) is self-consistent.
6. **The consolidating update's previous summary is always empty** —
   `src/core/llama_client.cpp:4252` declares it empty, so the
   consolidating-update branch in the summarizer prompt builder
   (`src/core/context_compaction.h:432-443`) is dead on this path.
7. **`src/core/session_projection.h:16-18` still documents the Phase-2 interim
   shape** ("it rides as the FOLDED user row … Phase 3's native pairing makes
   it a `role=tool` message"), which Phase 3 already did.
8. **The e2e script's assertion count does not match the ledger's recorded
   counts** (the ledger reports "8/8" and "7/7" for different tasks; the script
   as it stands defines seven assertion blocks).

### 2.4 The deferred items — current status

| Deferred item | Status now |
|---|---|
| the summarizer blocks the dispatch loop mid-turn | STILL DEFERRED — the summary call is a blocking one-shot on the single dispatch loop |
| the calibration's mixed bases | STILL OPEN, reshaped (§2.3 item 5) |
| the sync path's separate gate | STILL OPEN — the sync path still reads the legacy rows and the legacy checkpoint table, and still writes them |
| the tool-call/result pairing | IMPLEMENTED — no longer deferred |

**Predecessor plans:** Phase 1 (the gate) — DONE. Phase 2 (the typed log) —
PARTIAL: its Task 4 (the backfill) was deleted, and its Task 6 was deferred to
Phase 3 and done there.

---

## 3. Pass C — the follow-up: dead code, dropped guards, gate coverage

### 3.1 CHECK 1 — dead code left by the sync-engine deletion (branch)

**One genuine dead declaration.**

`src/core/llama_client.cpp:48-56`:
```cpp
/// THE REQUEST'S SHAPE, IN ONE LINE ✓ ...
/// Defined below ✓ (next to the raw-call seam ✓) — declared here ✓ so the
/// SYNC path ✓ (the subagent's child ✓) can log it too ✓.
std::string requestShapeSummary(const Json::Value& messages);
```
The real function is the two-argument inline in `src/core/request_shape.h:38`.
The branch's grep over `src` and `tests` returns exactly four hits: this
declaration (`:56`), the live call (`:3561`), the header's definition, and the
test calls. **The one-argument declaration has zero callers.** It is a
leftover of the deleted sync path, its own comment says so, and it is an
*overload declaration* rather than a definition — a future call resolving to
that signature would link-fail, and a future two-argument call could bind to
the wrong overload.

**Three stale comments referencing the deleted function:**

- `src/core/llama_client.cpp:64-71` — the streaming state's banner ends with
  "`generate()`'s envelope parse/nudge/tool loop is thereby byte-identical
  between streaming and non-streaming calls."
- `src/core/llama_client.cpp:4343` — "Bounded by MAX_TOOL_ITERATIONS
  (generate():899)." The async engine keeps its own copy of the constant
  (correctly), but the comment points into a deleted function.
- `src/core/llama_client.h:133-137` area — the `generateRaw` banner was
  already updated to say "Kept off the async engine path", so this one is
  clean.

**What is NOT dead** (checked every helper the deleted function used):
`WriteCallback`, `validateResponseAgainstSchema`, `proseAsEnvelope`,
`nativeToolsNudge`, `extractReadableAssistantText`, `repairUnescapedArguments`,
`opensWithBrace`, `resetCancel`, `parseToolCallEntry` — all still have live
call sites. The includes (`tool_call_parse.h`, `envelope_text.h`, `<sstream>`,
`<map>`, `<list>`, `<fstream>`, `<thread>`, `<cctype>`) all still have live
users. **No orphaned private members, no orphaned constants, no orphaned
includes.** The deletion was otherwise clean.

**One now-production-dead API:** the rate limiter's `checkRateLimit`
(`src/core/llm_rate_limiter.h:78`) has **zero `src/` callers on the branch** —
its only production caller was the deleted sync engine. The limiter's
bookkeeping (usage recording, the 429 handler) still runs. The ledger's
"the limiter stays as the quota's bookkeeping" is accurate; the sharper truth
is that the pre-flight quota check is now exercised by tests only.

### 3.2 CHECK 2 — the two dropped compaction guards (main tree)

**Guard A — the summary-size cap (`compactedShapeFits`) is dead in production.**

`src/core/context_compaction.h:356-365` defines it; its own comment states the
rationale: "A summary that does not fit is refused — the shape would still be
over the ceiling, so the next request's gate would fire again (a blocking
summarizer round-trip per request) and the provider could 400 in between."

Repo-wide grep: **four hits, all in `tests/test_context_compaction.cpp:366-369`**
(the definition plus its unit test). **No `src/` caller.** The Phase-3
rewrite deleted the only production call site (the review diffs preserve the
removal).

The Phase-1 review finding it came from
(`.superpowers/sdd/2026-11-11-phase1-compaction-gate-plan/progress.md:109-110`):
> "Important: no cap on the summary's size -> a summary that does not fit under
> the ceiling is now refused (compactedShapeFits)."

**The regression it reintroduces:** on the new surface path,
`src/core/llama_client.cpp:4258-4273` computes the summary's token estimate
(`after`) but never compares it against the ceiling. The only refusal guard is
the smaller-than-shadowed check (`:4264-4265`), which compares the summary
against the *span it replaces*, not against the *ceiling*. A compaction can
therefore produce a summary that is smaller than the span it shadows yet still
too large to fit under the ceiling beside the verbatim tail — the exact
scenario the Phase-1 finding named. The per-turn attempt cap bounds the
*repeat* cost of a failing compaction, but the provider-400 risk itself is
unguarded.

**Guard B — the minimum-summarize economy rule is absent from the new path.**

`src/core/context_compaction.h:295-296`:
```cpp
constexpr int kMinSummarizeTokens = 1000;
if (!force && overflowTokens < kMinSummarizeTokens) return plan;
```
This sits inside the **legacy** planner, whose only main-tree caller is the
still-live sync engine (`src/core/llama_client.cpp:2079`). The **new surface
path** has no minimum-size check at all: it selects the span
(`:4195`), rejects only an empty span (`:4197`), and pays the summarizer
round-trip (`:4256`).

**Concrete consequence:** a *tiny* overflow — say fifty tokens over the
ceiling — still triggers a full blocking summarizer call. The summary call is
a blocking one-shot on the single dispatch loop, so it stalls the mailbox and
the job pump for the duration of the round-trip. The legacy path would skip it
outright ("not worth an LLM round-trip for a couple of short lines").

### 3.3 CHECK 3 — the span selector's missing role awareness

**`selectCompactionSpan` has no "the tail starts at a user message" rule.**

`src/core/context_compaction.h:376-395` cuts purely on token count:
```cpp
std::size_t tailStart = surface.size();
long long tailTokens = 0;
while (tailStart > 1) {  // never past the system node ✓
  const long long cost =
      tailStart < nodeTokens.size() ? nodeTokens[tailStart - 1] : 0;
  if (tailStart < surface.size() && tailTokens + cost > keepTokens) break;
  tailTokens += cost;
  --tailStart;
}
```
The legacy planner has the rule the selector lacks
(`src/core/context_compaction.h:280-285`): it walks the tail back to a user
row so an assistant's tool calls stay with their results.

**The tool-call/result pair can therefore be split by the span boundary.**
The projection pairs a result with its assistant by scanning backward and
stopping at the first non-tool row (`src/core/session_projection.cpp:78-85`),
and a result becomes a `role=tool` message only when that assistant declares
the call id (`:118-123`). If the selector puts the assistant node **inside**
the shadowed span and leaves its result node **at the head of the verbatim
tail**, the compacted shape ships a result whose call declaration was replaced
by a summary. The projection's guard demotes such a result to a folded user
row rather than dropping it (`:125`), so the shape stays provider-valid — but
the model's context becomes incoherent: it sees a tool answer with no call.

The Phase-1 ledger flagged this exact risk as a deferred minor
(`.superpowers/sdd/2026-11-11-phase1-compaction-gate-plan/progress.md:144`):
> "the 'tail starts at a user message' rule cannot protect the tool-call/result
> PAIR in this model … Phase 3's native pairing makes the pair structural."

Phase 3 made the pair structural in the *projection*, but the *selector* was
never taught to keep the pair together — it cuts by token count alone. The
structural pairing makes the orphan visible to the guard; it does not prevent
the split. The risk is highest exactly in the small-overflow case, because
that is where the boundary is most likely to land mid-pair.

### 3.4 CHECK 4 — the branch's clean-gate evidence vs. its actual HEAD

**The recorded gate does not correspond to HEAD, but every source-touching
commit is covered.**

The execution record's task ledger records its last gate at Task 6
(`plans/2026-11-19-single-child-path-execution.md:88`: "the clean gate -> 49/49
passed; the LIVE proof ✓"), whose commit range ends at `cc7ed65`. The branch's
actual HEAD is `015e257` — four commits later:

| Commit | Subject | Diffstat | Touches `src/`? |
|---|---|---|---|
| `765650b` | the ledger: the single child path is done (the live proof included) | ledger +30 | no |
| `43cd92c` | the memory-injection flag's thread contract (the final review's minor) | ledger +78, `src/core/llama_client.h` +10/-1 | **yes** — doc-only (the commit records "Clean gate: 49/49 passed") |
| `57e89da` | the execution record moves to `plans/` (the scratch workspace is deleted) | the execution record +7/-2 | no — but the commit message claims a clean gate for a docs-only diff |
| `1b4211f` | the lane parity rig: the fake server's long-child mode | `scripts/loadtest/fake_sse_server.py` +86 | no |
| `015e257` | the lane's live body IS the main's body (the 1:1 parity fix) | the execution record +64, `src/main.cpp` +48/-48, `src/tui/transcript_layout.h` +62/-62, `tests/test_transcript_layout.cpp` +43/-43 | **yes** — behavioral (the commit records "Gate: 49/49 green (clean-first)") |

The commit `c2c7164` ("tests: the length-cut target was missing (a fresh
configure failed)") is the branch's **first** commit above the baseline, below
the six tasks. It restores an orphaned test target: the `tests` aggregate
target's dependency list named `test_length_cut`, but no `add_executable`
defined it, so a fresh configure failed with "missing and no known rule to
make it". It touches only `tests/CMakeLists.txt` and records 49/49 green.

**Conclusion:** every commit that touches `src/` is covered by a recorded clean
gate — `cc7ed65` by Task 6's, `43cd92c` and `015e257` by their own commit
messages. **The gap is bookkeeping, not verification:** the durable execution
record's task ledger stops at Task 6, so the two post-plan UI commits and their
gates live only in commit messages. A reader following the ledger alone would
conclude the branch ends at `cc7ed65`. The two post-plan commits implement the
operator's "child render same as parent" defect report — work outside the
six-task plan entirely.

**Worktree state: clean.** An earlier audit reported the fake server as dirty;
that change was subsequently committed as `1b4211f`, so the dirt is gone.

---

## 4. The prioritized defect list

Ranked by value. **None of these are fixed yet** — this pass was read-only.

1. **The span selector can split a tool-call/result pair**
   (`src/core/context_compaction.h:376-395`). The compacted shape can carry a
   tool answer whose call was replaced by a summary — the model's context
   becomes incoherent. The selector is token-priced with no role awareness
   while the projection's pairing contract assumes one. Fix: make the span
   boundary role-aware (keep an assistant and its results on the same side of
   the cut), or port the legacy "the tail starts at a user message" rule to the
   surface path.
2. **The summary-size cap is dead in production**
   (`src/core/context_compaction.h:361`, no `src/` caller). The Phase-1
   review's "no cap on the summary's size" fix was silently dropped by the
   Phase-3 rewrite. A summary larger than the ceiling's free space ships a
   shape that is still over the ceiling; the provider can 400. Fix: re-apply
   the guard in the surface compaction next to the smaller-than-shadowed check
   (`src/core/llama_client.cpp:4264`).
3. **The minimum-summarize economy rule is absent from the new path**
   (`src/core/llama_client.cpp:4195-4256`). A fifty-token overflow pays a full
   blocking summarizer round-trip on the single dispatch loop, stalling the
   mailbox and the job pump. Fix: apply the same minimum in the surface path,
   with the forced pass (`/compact`) bypassing it.
4. **The stale one-argument `requestShapeSummary` declaration**
   (`src/core/llama_client.cpp:56`, branch). Dead, with a signature that could
   bind a future call to an unresolvable overload. Also the three comments
   referencing the deleted sync engine (`:64-71`, `:4343`). Fix: delete the
   declaration; refresh the comments.
5. **The gauge calibration mixes bases** (`src/core/llama_client.cpp:4327`).
   The new shape's raw estimate is scaled by the provider's count of the whole
   shape but divided by the estimate of the shadowed span alone. The restart
   path (`:1020-1034`) is self-consistent. A skewed gauge misreports occupancy
   after every compaction.
6. **The previous summary is always empty** (`src/core/llama_client.cpp:4252`).
   The consolidating-update branch in the summarizer prompt builder
   (`src/core/context_compaction.h:432-443`) is dead on this path, so a
   re-compaction stacks a new checkpoint beside the old instead of
   consolidating it — contrary to the Phase-3 ledger's Task 2 text.
7. **The rate limiter's pre-flight check is production-dead on the branch**
   (`src/core/llm_rate_limiter.h:78`; zero `src/` callers after the sync
   engine's deletion). Any operator expectation of a pre-flight quota refusal
   is no longer met by the code.
8. **Bookkeeping: the execution record stops at Task 6** while the branch HEAD
   is `015e257` (two post-plan UI commits past it). Extend the record with the
   lane-parity follow-up and its gates, or split the branch's scope into two
   named ranges.

---

## 5. Incidental observations

- The working tree's `config.json` carries live provider API keys, but both
  `config.json` and `config.local.json` are git-ignored (`.gitignore:5,9`), so
  nothing key-bearing is at risk of being committed. No key values are
  reproduced in this document.
- The Phase-3 ledger's task descriptions are now partly historical (the
  backfill and the legacy fallback were removed by later operator rulings).
  The ledger should be reconciled with the tree, or explicitly marked as
  superseded, so a future reader does not chase code that was deliberately
  deleted.

---

## 6. How to re-run this audit

All read-only; no build (the live app's mapped plugins must not be
overwritten), no git mutation.

```sh
# The main tree's state
git -C /home/x1bncwn/claude/nexus-agent status --short
git -C /home/x1bncwn/claude/nexus-agent rev-parse HEAD --abbrev-ref HEAD

# The branch's state and history
git -C ~/.local/share/opencode/worktree/17aff4/single-child-path status --short
git -C ~/.local/share/opencode/worktree/17aff4/single-child-path log --oneline 8f29603..HEAD

# The dead declaration (CHECK 1)
git -C ~/.local/share/opencode/worktree/17aff4/single-child-path grep -n requestShapeSummary -- src tests

# The dropped guards (CHECK 2)
grep -rn compactedShapeFits src tests
grep -rn kMinSummarizeTokens src tests
grep -n selectCompactionSpan src/core/context_compaction.h src/core/llama_client.cpp
```
