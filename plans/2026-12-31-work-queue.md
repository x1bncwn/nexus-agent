# Work Queue (2026-12-31)

Controller-maintained queue. Items land one at a time; every item clears the
hard gate (`--clean-first`, all tests green) before its commit. Push is HELD
until the memory system is fully ironed out and the operator says so.

## Queue

1. **[DONE — the memory-distill plan is CLOSED] Task 5 + seed digest.**
   `cab2e6e` (distill rides the deterministic extractor; the LLM machinery
   and the retry test are deleted — no fake-server harness ever existed; the
   retry test spawned its own server) + `10d377b` (the seed digest,
   `seed.digest` in the session KV) + `dbd1abe` (the dead LlamaClient borrow
   removed from MemoryCapture — the flagged concern). Clean gate 94/94 green.
   History note: the retry-test deletion rode in `5d69d17` (a controller
   commit swept the staged `git rm`); its CMake registration removal is in
   `cab2e6e`; `5d69d17` is not independently buildable — accepted as-is, no
   rewrite (operator veto).

2. **[QUEUED] Phase 3 — reasoning-body indentation bug.**
   First sentence of paragraphs over-indented in particular. Lead hypothesis
   (operator): TUI padding AND the model's own indentation stacking.

3. **[DONE 2026-12-31 — `cf187b1`] H2 — raw-generate robustness (`doRawGenerate`).**
   The unwrap rides a pure seam (`src/core/raw_generate.h` ✓): the
   finish_reason check (a `length` cut is TRUNCATED → degrades to the empty
   string with a WARN log naming the reason ✓ — never silent ✓), the
   dual-form content member (string + text-blocks array ✓), the
   no-borrowing rule (reasoning_content / refusal are never the reply ✓).
   Pinned by `tests/test_raw_generate.cpp` (ctest `raw_generate` ✓).
   Gate 95/95 ✓.

4. **[QUEUED] Interrupt reliability + steer-drain feedback.**
   Operator report: "interrupt is not working reliably." Triage FIRST:
   distinguish the by-design behavior (a steer pending at Esc DRAINS into the
   turn and keeps it open; a second Esc kills it) from a genuine defect
   (cancel path, re-arm stall class, UI stuck busy).
   Operator refinement (2026-12-31): the drain path MUST give visible
   feedback — something like "escape again cancels the turn" — so the
   two-step Esc is discoverable and the first Esc never feels like a no-op.
   The feedback line is a requirement even if triage finds no defect in the
   cancel path itself. Surface: main.cpp (Esc routing / queuedPrompts /
   steer) — subject to the frozen-WIP constraint above.

5. **[QUEUED] Connection hardening — loss/reconnect.**
   Resilience to connection loss and reconnection, e.g. network switching
   (WiFi -> 5G, IP change mid-stream). Audit the existing three stacked guards
   (zombie-SSE low-speed limit, appdata watchdog, transient rotate/retry x2)
   against the gaps: in-flight reconnect/resume after an IP change, connect-
   phase DNS/IP churn, retry coverage for the non-streaming request phases.

## Sequencing constraints

- Anything touching `src/main.cpp` (items 2, 4 likely) must WAIT for the
  live agent's frozen grouping/markdown WIP to be committed — SATISFIED
  2026-12-31 (`ef3d731`, `74945f9`; gate 95/95) — or be scoped to non-WIP
  files with the operator's word.
- Anything touching `src/core/llama_client.cpp` (items 1, 3, 4, 5) waits for
  item 1's close-out to land (same file in flight).
- The live agent's grouping/markdown WIP is COMMITTED (`ef3d731` the
  same-file fold, `74945f9` the diff-block wrap) — the freeze is LIFTED;
  the main.cpp items (2, 4) are unblocked for whoever takes them.
