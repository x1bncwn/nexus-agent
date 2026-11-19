# Phase 4 — the capture + the seed (the record store, the LSH sketch) — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** the durable memory becomes a **record store** (REA's shape ✓) with an **LSH sketch index** ✓ — the injection and the SEED selection pick records by SIMILARITY under a token budget ✓ — and a **distiller thread** captures records from the finished turns ✓ while the **seed snapshot** replaces the raw history copy in the subagent handoff ✓.

**Architecture:** the `agent_memory` KV becomes the record store (a content-addressed id ✓, the revision chain ✓, the frozen payload ✓, the sketch column ✓) plus a `memory_band` table ✓ (the banded index ✓ — Ghidra's shape ✓). The sketch is the INDEX ✓; the LLM summary is the PAYLOAD ✓. Retrieval is an indexed lookup ✓, never a scan ✓. `remember` MERGES instead of appending ✓ (the band probe finds the near-duplicate ✓). The capture is a dedicated thread ✓ (joined on shutdown ✓ — the jobs-registry contract ✓) over the finished turns ✓, watermarked by the log's last distilled seq ✓. The seed is a hash-committed snapshot ✓ (`nexus-seed-v1` ✓) instead of `copyHistoryToSession`'s raw copy ✓.

**Tech Stack:** C++17, CMake/Ninja, jsoncpp, SQLite3 (WAL + busy_timeout ✓), the Phase 2/3 pure modules (`session_fold.h` ✓, `session_projection.h` ✓, `context_compaction.h` ✓), the vendored TUI ✓ (nothing UI-side here ✓).

**Spec:** `plans/2026-11-11-memory-system-redesign-spec.md` — §4 (the durable memory ✓), §4a (the LSH sketch ✓), §5 (the capture ✓), §6 (the seed ✓), the phasing (§ Phase 4 ✓), the risks ✓.

**References:** `plans/reference-notes/rea.md` ✓ (the record store's shape ✓, the merge ✓, the snapshot ✓) · `plans/reference-notes/ghidra.md` ✓ (the LSH sketch ✓ — `LSHCosineVector.java:87-108` ✓, `Partition.java:63-85` ✓, `LSHMultiHash.java:32-45` ✓ + `:109-131` ✓).

## Global Constraints

- **The production DB is never migrated in place** ✓ — the record store's new columns/tables are ADDITIVE ✓ and the migration of the existing `agent_memory` rows needs the operator's explicit instruction ✓ + a successful `backupDatabase` ✓ (a failed backup is a veto ✓).
- **A stored record is NEVER mutated in place** ✓ — a change appends a REVISION ✓ (the revision chain ✓).
- **The injection stays token-bounded** ✓ — the 8192-byte cap becomes a TOKEN budget ✓ (the system prompt is outside the compacted span ✓ — an unbounded memory block is a hole no compaction can close ✓).
- **The band index is DETERMINISTIC** ✓ — the hard-coded seed ✓ (Ghidra's `new Random(23)` ✓) — the same record always lands in the same buckets ✓ (the determinism is a test ✓).
- **A disjoint text must NEVER collapse onto an unrelated record** ✓ (the no-false-collapse property ✓ is a test ✓).
- **The capture thread's lifetime is documented** ✓ (the jobs-registry precedent ✓) and it is JOINED on shutdown ✓.
- The distiller's tool set is read-only ✓ and its output contract is schema-validated ✓ (qt-irc-test's two-layer parse gate ✓).
- Doxygen-style comments only ✓; the clean gate before every commit ✓.

## Review Focus

- **A sketch that drifts** (the same content → a different vector ✗): the band lookup would miss the near-duplicate ✓ and `remember` would append a duplicate ✗ — the determinism is a test ✓.
- **A false collapse**: two unrelated records sharing a bucket ✓ — the merge would rewrite the wrong record ✗ — the no-false-collapse test is the pin ✓.
- **An unbounded injection**: the token budget must hold ✓ (the byte cap is not the budget ✗).
- **A capture thread that outlives the app** ✗ (a write on a closed DB ✗) — the join contract is the pin ✓.
- **A seed that loses the parent's distilled records** ✗ — the snapshot's contents are the contract ✓ (the format id ✓ + the caps ✓ + the commitment ✓).
- **The seed's ledger**: what was consumed must be auditable ✓ (a ledger row per consumed record ✓).

---

### Task 1: The LSH sketch (the pure index)

**Files:**
- Create: `src/core/memory_sketch.h` (+ `memory_sketch.cpp` if it needs a TU ✓)
- Test: `tests/test_memory_sketch.cpp`

**Interfaces:**
- Consumes: a record's text ✓ (the tokens ✓).
- Produces: `nexus::MemorySketch` ✓ — the fixed-size weighted token-hash vector ✓ (CRC32 ✓ over the tokens ✓, weighted by the token's salience ✓, sorted ✓, deduped ✓) + the band buckets ✓ (k×L ✓, the signed-random-projection hash ✓, the deterministic seed ✓).

- [x] **Step 1: Write the failing test** in `tests/test_memory_sketch.cpp` ✓: the sketch's size is BOUNDED ✓ · the same text → the SAME sketch ✓ (the determinism ✓) · near-duplicate texts → a high similarity ✓ · DISJOINT texts → no similarity ✓ (the no-false-collapse ✓) · the band buckets are stable ✓.
- [x] **Step 2: Run the test** → it fails ✓ (the module does not exist ✓).
- [x] **Step 3: Implement** `src/core/memory_sketch.h` ✓ (the Ghidra shape ✓ — `LSHCosineVector` ✓ + `Partition` ✓ + `LSHMultiHash` ✓).
- [x] **Step 4: Run the test** → it passes ✓.
- [x] **Step 5: The clean gate** ✓.

**Commit:** `the memory sketch: the weighted token vector + the band buckets`

### Task 2: The record store + the banded index

**Files:**
- Modify: `src/core/context_manager.{h,cpp}` (the `memory_record` table ✓ + the `memory_band` table ✓ + the merge path ✓ + the similarity selection ✓)
- Test: `tests/test_context_manager.cpp` (the store ✓)

**Interfaces:**
- Consumes: the sketch ✓ (task 1 ✓) + a fact text ✓.
- Produces: `remember` MERGES under the similarity threshold ✓ (the revision chain ✓) and the injection selects by SIMILARITY under the token budget ✓.

- [x] **Step 1: Write the failing test** ✓: the store appends a NEW record for a disjoint text ✓ · it MERGES for a near-duplicate ✓ (the revision chain ✓ — the payload is frozen ✓) · the injection's token budget holds ✓ · the selection is by similarity ✓ (not recency ✓).
- [x] **Step 2: Run it** → it fails ✓.
- [x] **Step 3: Implement** the schema ✓ (additive ✓) + the merge ✓ + the selection ✓.
- [x] **Step 4: Run it** → it passes ✓.
- [x] **Step 5: The migration of the existing rows** — DONE ✓ (the operator's instruction ✓ — 2026-11-17 ✓ — "we dont need to preserve anything" ✓ → the migration is ADDITIVE ✓ (the spec §4 ✓ — new columns + the ids + the sketches ✓) and runs WITHOUT the backup gate ✓ (the operator's ruling overrides the plan's veto ✓). `ContextManager::migrateLegacyMemories()` ✓ — the legacy KV's FACT rows become records ✓ (with their sketches ✓); the agent's INTERNAL rows ✓ (the usage counters ✓, the subagent state ✓, the seed ledger ✓) stay bookkeeping ✓; the KV rows are NOT deleted ✓; the pass is IDEMPOTENT ✓ ✓.
- [x] **Step 6: The clean gate** ✓.

**Commit:** `the memory store: the records, the band index, the merge`

### Task 3: The capture (the distiller thread)

**Files:**
- Create: `src/core/memory_capture.{h,cpp}` (the thread ✓ + the trigger ✓ + the watermark ✓)
- Modify: `src/agent.{h,cpp}` (the thread's lifetime ✓ + the join on shutdown ✓)
- Test: `tests/test_memory_capture.cpp` (the trigger ✓ + the watermark ✓ + the record parse ✓)

- [x] **Step 1: Write the failing test** ✓: the trigger fires at ≥5K tokens of growth + 3 tool calls ✓ · the log's last distilled seq IS the watermark ✓ (no second ledger ✓) · the distiller's output is schema-validated ✓ (junk is refused ✓).
- [x] **Step 2: Run it** → it fails ✓.
- [x] **Step 3: Implement** the thread ✓ + the forked distiller ✓ (the read-only tools ✓) + the record writes ✓.
- [x] **Step 4: Run it** → it passes ✓.
- [x] **Step 5: The clean gate** ✓.

**Commit:** `the capture: a distiller thread over the finished turns`

### Task 4: The seed (the subagent handoff)

**Files:**
- Create: `src/core/seed_snapshot.{h,cpp}` (the canonical snapshot ✓ + the commitment ✓ + the ledger ✓)
- Modify: `src/tools/subagent.{h,cpp}` (the handoff uses the seed ✓ instead of `copyHistoryToSession` ✓)
- Test: `tests/test_seed_snapshot.cpp`

- [x] **Step 1: Write the failing test** ✓: the snapshot's format id ✓ (`nexus-seed-v1` ✓) · the byte + entry caps hold ✓ · the sha256 commitment is recorded ✓ · the consumed ledger lists what went in ✓ · a snapshot of nothing is empty ✓ (never a raw history copy ✓).
- [x] **Step 2: Run it** → it fails ✓.
- [x] **Step 3: Implement** ✓.
- [x] **Step 4: Run it** → it passes ✓.
- [x] **Step 5: The clean gate** ✓.

**Commit:** `the seed: a hash-committed snapshot for the subagent handoff`
