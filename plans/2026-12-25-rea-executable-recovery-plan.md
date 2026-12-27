# REA executable-recovery polish — implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans
> to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax
> for tracking.

**Goal:** Every truncated tool result carries an executable follow-up — a
`delivery.next` field holding the EXACT tool call that pages the full record —
so the model copies one call instead of constructing a paging read from a bare
spill path.

**Architecture:** An ADDITIVE, fail-open envelope field at the four
truncation sites (shell result, job_output result, subagent result, settle
notice). A pure builder in `src/core/tool_output.h` (the existing
truncation-helpers module) produces the `delivery` object; each site attaches
it when — and only when — a spill file exists. Our caps, our spill files, and
the human-readable notice lines ALL STAY; the field is additive. REA's budget
retune (32 KiB cap, ~3 bytes/token) is explicitly OUT of scope (2026-12-25
operator ruling: mechanism yes, numbers no).

**Tech Stack:** C++17, RapidJSON (the only JSON library; envelope building),
the existing tool plugins (dlopen'd .so — now UNTRACKED, POST_BUILD-refreshed,
so plugin tasks carry no binary commits).

**Spec:** `plans/reference-notes/rea.md` (the budget-contract section: an
oversized result becomes `{summary, delivery}` where `delivery.next` is
**the exact tool call that pages the full record** — "executable, not 'a file
you can go read'"; the fail-open rule: an invalid seed leaves delivery
UNBUDGETED rather than falling back) + the 2026-12-25 operator rulings
(adopt the executable-recovery shape; keep our caps and spill files; the
notice lines stay).

## Global Constraints

- Caps STAY: shell stdout 256KiB / stderr 64KiB; job ring 256KiB live /
  16KiB settled; subagent 64KiB head+tail. No retune.
- Spill files STAY (persistent, operator-inspectable, greppable);
  `delivery.next` points AT them.
- The human-readable in-band notices STAY (additive, never replacement).
- FAIL-OPEN (REA's property): when the delivery field cannot be built — no
  spill path (a failed spill downgrades to tail-only, tool_shell.cpp:153-157)
  — the OLD-shape result ships unchanged. A delivery failure never truncates,
  errors, or downgrades the result.
- RapidJSON only; the typed-parse contract; structural checks only (no
  string-matching in engine gates).
- `tools/tools.json` descriptions updated — the model-facing catalog IS the
  contract surface; the model must know the field exists.
- Clean gate before EVERY commit: `cmake --build build --clean-first
  --target tests && cmake --build build && ctest --test-dir build`.

## Review Focus

- A model copies `delivery.next` verbatim → it must get the full record: the
  path + line-based paging must match `read_file`'s real semantics
  (`offset_line`/`limit`, tool_read_file.cpp:65-95).
- An UNDER-CAP result → NO `delivery` field (nothing to page; absence is
  meaningful — a field on a complete result is a lie).
- A failed spill write (best-effort, tool_shell.cpp:153-157) → no `delivery`
  field, old-shape result (fail-open).
- A model that ignores `delivery.next` → nothing breaks (purely additive).
- The spill file is gone when the model runs `delivery.next` → read_file's
  honest error envelope; never a crash, never a silent empty.

---

### Task 1: The delivery seam — `deliveryNextForSpill` (tool_output.h)

**Files:**
- Modify: `src/core/tool_output.h` (home of `truncationMarker`/`cutText`/
  `overLimits` — the pure truncation helpers; the builder belongs here)
- Test: `tests/test_tool_output.cpp` (the existing suite, ctest `tool_output`)

**Interfaces:**
- Consumes: nothing (pure, no I/O).
- Produces: `inline rapidjson::Value deliveryNextForSpill(rapidjson::Allocator& alloc, const std::string& spillPath)` — builds
  `{"next": {"tool": "read_file", "args": {"path": <spillPath>, "offset_line": 1, "limit": 1000}}}`.
  The page constants (offset_line 1, limit 1000) match read_file's default
  page (tool_read_file.cpp:65). Sites attach the result under the envelope's
  `delivery` key ONLY when their spill path is non-empty.

- [x] **Step 1: Write the failing test** — in `tests/test_tool_output.cpp`:
  build a delivery for path `/tmp/x.spill`; assert STRUCTURALLY (rapidjson
  reads, no string matching): `next.tool == "read_file"`,
  `args.path == "/tmp/x.spill"`, `args.offset_line == 1`, `args.limit == 1000`.
- [x] **Step 2: Run it, verify FAIL** — `cmake --build build --target test_tool_output && ./build/tests/test_tool_output` (undefined symbol).
- [x] **Step 3: Implement** the builder in `src/core/tool_output.h` (pure;
  RapidJSON against the caller's allocator; a named constant for the page
  size, not a magic number).
- [x] **Step 4: Run it, verify PASS.**
  (The allocator type: the repo's convention ✓ — `Document::AllocatorType&`,
  the same type makeString/makeInt take ✓; the bare base-class signature the
  plan sketched did not resolve in this TU ✓. The page constants were
  verified against read_file's REAL defaults ✓ — offset_line 1 / limit 1000,
  canonical keys ✓ — a copied call works ✓.)
- [x] **Step 5: Gate + commit** — `feat(tools): the delivery seam — deliveryNextForSpill builds the executable paging call (REA recovery, Task 1)`.

### Task 2: shell result — attach `delivery.next` at truncation

**Files:**
- Modify: `src/tools/plugins/tool_shell.cpp` (envelope build; spill fields
  `outSpill`/`errSpill` at :84-86; best-effort spill at :144-157)
- Test: `tests/test_tools.cpp` (the shell coverage; ctest `tools`)

**Interfaces:**
- Consumes: Task 1's `deliveryNextForSpill`.
- Produces: the `delivery` envelope field on truncated shell results.

- [x] **Step 1: Write the failing test** — a shell run whose stdout exceeds
  the 256KiB cap (one argv binary emitting >256KiB, e.g. `seq 1 60000`;
  argv-only, no shell strings): the result envelope carries `delivery.next`
  with `args.path` == the stdout spill path; an UNDER-CAP run carries NO
  `delivery` field; a stderr-only overflow points at the stderr spill.
- [x] **Step 2: Run it, verify FAIL.**
- [x] **Step 3: Wire it** — attach when `outSpill` non-empty (else `errSpill`
  when that is the one present); both spilled → stdout takes the field (the
  in-band notice already names BOTH paths). Fail-open: no spill → no field.
- [x] **Step 4: Run it, verify PASS.**
  (BOTH envelope shapes ✓: the single run attaches stdout's spill, else
  stderr's ✓; the sequence shape takes the FIRST stdout spill, else the
  first stderr spill ✓ — the joined lists stay in-band ✓. The test's
  assertions are field-based ✓ — the delivery's path is cross-checked
  against the envelope's own spill field ✓, no filesystem probing ✓. The
  RED run confirmed the overflow harness itself: seq/dd overflows + the
  under-cap no-field case all passed pre-wiring ✓.)
- [x] **Step 5: Gate + commit** — `feat(shell): truncated results carry the executable paging call (REA recovery, Task 2)`.

### Task 3: job_output result — attach `delivery.next` when lossy

**Files:**
- Modify: `src/tools/plugins/tool_job_output.cpp` (the lossy notice names
  spill files at :91-101)
- Test: the suite covering job_output (locate: grep `job_output` under
  `tests/` — the job_registry/tools suites)

**Interfaces:**
- Consumes: Task 1's builder.
- Produces: the `delivery` field on lossy job_output results.

- [x] **Step 1: Write the failing test** — a lossy read (ring overflowed,
  `spillPaths` non-empty) → `delivery.next.args.path` == the FIRST spill
  path; a complete read → no `delivery` field.
- [x] **Step 2: FAIL.** **Step 3: Wire it** (first spill; fail-open when
  `spillPaths` empty). **Step 4: PASS.**
  (ADAPTED to the actual surface ✓: the job_output result is TEXT — body +
  status line, no JSON envelope ✓ — so the executable call rides as a
  compact JSON LINE between them ✓ (`lossyDeliveryLine`, self-contained
  Document ✓). The pin is structural in test_tool_output block 23 ✓ (parse
  the line → delivery.next fields ✓; empty spill → NO line ✓ fail-open).
  The registry-level lossy read was already pinned in test_job_registry
  (test_ring_lossy_and_spill ✓); the plugin wiring is the 4-line
  conditional ✓ — lossy && spillPaths non-empty → the FIRST spill ✓.)
- [x] **Step 5: Gate + commit** — `feat(job_output): lossy results carry the executable paging call (REA recovery, Task 3)`.

### Task 4: subagent result — attach `delivery.next` on head+tail truncation

**Files:**
- Modify: `src/tools/subagent.cpp` (:408-420 `truncateUtf8` head+tail + the
  reply spill) and/or `src/tools/plugins/tool_subagent.cpp` (where the result
  envelope is assembled — the implementer confirms the assembly point)
- Test: `tests/test_subagent.cpp` (ctest `subagent` — SLOW, ~15min; run the
  single binary during the task, the full gate at the commit)

**Interfaces:**
- Consumes: Task 1's builder.
- Produces: the `delivery` field on truncated subagent results.

- [x] **Step 1: Write the failing test** — a child reply over the 64KiB
  bound → the parent's result carries `delivery.next` pointing at the reply
  spill; an under-bound reply → no field.
- [x] **Step 2: FAIL.** **Step 3: Wire it** (fail-open when no spill).
  **Step 4: PASS.**
  (RED = EXACTLY ONE failure ✓ — :1419 the delivery line in the bigreply
  case ✓; exact64k's no-delivery assertion passed pre-wiring ✓. The wiring
  is the ONE function `boundedReplyWithSpill` ✓ — both result paths (the
  parallel wave + the background pump) flow through it ✓. The marker stays
  byte-identical ✓ (the existing spill-path extraction finds its ']'
  ✓); the line rides AFTER it ✓; the spill-write-failure path returns
  early with NO line ✓ (fail-open ✓). GREEN = the suite + 89/89 gate.)
- [x] **Step 5: Gate + commit** — `feat(subagent): truncated results carry the executable paging call (REA recovery, Task 4)`.

### Task 5: settle notice — the in-band executable line

**Files:**
- Modify: `src/tools/job_registry.cpp` (:583-586 — the notice CARRIES the
  tail with the spill path in-band when the stream overflowed)
- Test: `tests/test_job_notice.cpp` (ctest `job_notice`)

**Contract:** the notice STAYS registry-formatted prose (the AGENTS.md
output-surfacing contract — it is a MESSAGE to the model, not a tool result
envelope; no JSON envelope rides it). The executable line is appended
in-band, only when a spill path is in-band:
`→ page the full log: read_file {"path": "<spill>", "offset_line": 1, "limit": 1000}`

- [x] **Step 1: Write the failing test** — an overflowed settle notice
  carries the executable line naming its spill path; an under-cap notice
  does not.
- [x] **Step 2: FAIL.** **Step 3: Wire it.** **Step 4: PASS.**
  (Test home ADAPTED ✓: the plan named test_job_notice, but the harness
  that mints JobSettle + formats the body is test_job_registry ✓ (cases
  3+4 — the under-cap and overflowed scenarios ALREADY EXISTED ✓); they
  were extended in place ✓. The pure helper's pin rides test_tool_output
  block 24 ✓. RED = the single missing-line assert ✓. The wiring is
  formatJobSettleBody ✓ — the notice STAYS registry-formatted prose ✓;
  the line rides only when the spill path is in-band ✓; the JSON part
  comes from the SAME builder's args ✓ (ONE source ✓).)
- [x] **Step 5: Gate + commit** — `feat(jobs): the settle notice carries the executable paging line (REA recovery, Task 5)`.

### Task 6: the model-facing contract — tools.json + AGENTS.md

**Files:**
- Modify: `tools/tools.json` (the `shell`, `job_output`, `subagent`
  descriptions — teach the `delivery.next` field: what it is, that it appears
  ONLY on truncated results, and that copying it pages the full record)
- Modify: `AGENTS.md` (the output-surfacing-contract bullet — document the
  additive field + the fail-open rule + the page constants)

**Interfaces:** consumes Tasks 1-5 (documents the shipped shape). No test
(docs-only task; the catalog text IS the deliverable — review it against the
shipped envelopes).

- [x] **Step 1:** Update the three descriptions + the AGENTS.md bullet.
  (The three tools.json descriptions each carry the contract ✓ — shell:
  the `delivery` FIELD on truncation + the in-band notice cross-reference ✓;
  job_output: the compact JSON LINE between body and status ✓; subagent:
  the 64KiB-bound spill + the LINE after the marker ✓. child-tools.json's
  condensed shell description left as-is ✓ — the field is self-describing
  JSON in the child's envelope ✓. AGENTS.md: the output-surfacing bullet
  gains the REA passage ✓ — all four shapes, the ONE source, the page
  constants = read_file's defaults, the fail-open rule. JSON validity
  checked ✓ (python3 json.load + the three contract markers).)
- [x] **Step 2: Gate + commit** — `docs(tools): the delivery.next contract in the catalog + AGENTS.md (REA recovery, Task 6)`.

---

## Out of scope (recorded so it is not "rediscovered")

- The 32 KiB cap / ~3 bytes/token budget math (our caps are deliberate and
  stream-specific; the mechanism, not the numbers, is the port).
- Replacing spill files with store-paged records (ours persist on disk and
  stay operator-inspectable; `delivery.next` points AT them).
- REA's typed failure taxonomy + CAS runtime-settings surface (we already
  have the equivalents: honest error envelopes, structured results,
  typed-parse gates).
- A JSON envelope inside the settle notice (it is prose by contract).