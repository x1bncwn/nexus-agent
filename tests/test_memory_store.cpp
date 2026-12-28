// The memory RECORD STORE + the banded index (the 2026-11-16 memory
// system redesign, phase 4, task 2; the spec §4 + §4a ✓).
//
// The store is REA's shape ✓: a content-addressed record ✓, the revision
// chain ✓, the FROZEN payload ✓ (a stored record is never mutated in
// place ✓ — a change appends a revision ✓), and the LSH sketch as the
// INDEX ✓ (the banded lookup ✓ — never a scan ✓).
//
// The two properties that matter:
//   1. `remember` MERGES a near-duplicate ✓ (the revision chain ✓) instead
//      of appending a near-duplicate ✓ — and a DISJOINT text never
//      collapses ✓;
//   2. the injection selects by SIMILARITY ✓ (not recency ✓) under a
//      TOKEN budget ✓.
//
// Pure logic + a temporary SQLite file ✓ (never the production DB ✓).
#include "../src/core/context_manager.h"
#include "../src/core/memory_capture.h"
#include "../src/core/memory_sketch.h"

#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

// --- TYPED LINE READS ✓ (the 2026-12-27 audit campaign: no product-side
// substring matching ✓ — delimiter splits, assertions on PARSED fields ✓).

/// Splits text into lines (delimiter COMPUTATION ✓ — not an assertion ✓).
static std::vector<std::string> splitLines(const std::string& text) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) {
      out.push_back(text.substr(pos));
      break;
    }
    out.push_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return out;
}

/// The number of lines that EXACTLY equal the given line (parsed-element
/// count ✓).
static int countLinesEqual(const std::string& text, const std::string& line) {
  int n = 0;
  for (const auto& l : splitLines(text))
    if (l == line) ++n;
  return n;
}

/// True iff some line EXACTLY equals the given line ✓.
static bool hasExactLine(const std::string& text, const std::string& line) {
  return countLinesEqual(text, line) > 0;
}

/// Splits a record line into (fact, ageDays) ✓ — false when the line does
/// not carry the record-line shape. The delimiter scans are COMPUTATION ✓
/// (a parser helper may know the product format for EXTRACTION ✓); the
/// assertion side compares the FACT against the fixture's own string
/// (EXACT ✓) and the AGE against fixture-derived days (INT ✓) — product
/// wording never lands on the assertion side ✓.
static bool splitRecordLine(const std::string& line, std::string& fact,
                            long long& ageDays) {
  const std::string mid = " (saved ";
  const std::string close = " days ago)";
  if (line.size() <= 2 + mid.size() + close.size()) return false;
  if (line[0] != '-' || line[1] != ' ') return false;
  const std::size_t at = line.find(mid);  // first delimiter ✓
  if (at == std::string::npos || at < 2) return false;
  fact = line.substr(2, at - 2);
  const std::string rest = line.substr(at + mid.size());
  if (rest.size() <= close.size()) return false;
  if (rest.compare(rest.size() - close.size(), close.size(), close) != 0)
    return false;
  const std::string digits = rest.substr(0, rest.size() - close.size());
  if (digits.empty()) return false;
  for (const char c : digits)
    if (c < '0' || c > '9') return false;
  ageDays = std::stoll(digits);
  return true;
}

/// The parsed age of the FIRST record line whose fact part equals the given
/// fact ✓; -1 when none rides ✓ (the fact comparison is against the
/// fixture's own string ✓ — exact ✓).
static long long ageOfFact(const std::string& text, const std::string& fact) {
  for (const auto& l : splitLines(text)) {
    std::string f;
    long long age = -1;
    if (splitRecordLine(l, f, age) && f == fact) return age;
  }
  return -1;
}

/// The line INDEX of the first record line whose fact part equals the given
/// fact ✓; -1 when absent ✓.
static long long lineIndexOfFact(const std::string& text,
                                 const std::string& fact) {
  long long at = 0;
  for (const auto& l : splitLines(text)) {
    std::string f;
    long long age = -1;
    if (splitRecordLine(l, f, age) && f == fact) return at;
    ++at;
  }
  return -1;
}

int main() {
  const std::string db = (std::filesystem::temp_directory_path() /
                          ("nexus-memory-store-" + std::to_string(::getpid()) +
                           ".db"))
                             .string();
  std::filesystem::remove(db);
  nexus::ContextManager cm(db);

  const std::string scope = "s-test";

  // 1. A NEW record ✓ — the content-addressed id ✓ ("ev_" + the sha256 ✓).
  const std::string id1 = cm.rememberRecord(
      scope,
      "the deploy script lives in scripts/loadtest/deploy.sh", "operator",
      "{\"note\":\"first\"}", 0.9, "open");
  CHECK(id1.rfind("ev_", 0) == 0);
  CHECK(id1.size() == 3 + 64);  // "ev_" + the sha256 hex ✓
  {
    auto recs = cm.listRecords(scope);
    CHECK(recs.size() == 1);
    if (!recs.empty()) {
      CHECK(recs[0].id == id1);
      CHECK(recs[0].provenance == "operator");
      CHECK(recs[0].status == "open");
      CHECK(recs[0].payload == "{\"note\":\"first\"}");
    }
  }

  // 2. A NEAR-DUPLICATE MERGES ✓ — it becomes a REVISION ✓ (the chain ✓)
  //    — NOT a second unrelated record ✓ (the store does not grow with
  //    near-duplicates ✓).
  const std::string id2 = cm.rememberRecord(
      scope,
      "the deploy script lives in scripts/loadtest/deploy.sh (updated)", "model",
      "{\"note\":\"revised\"}", 0.95, "open");
  CHECK(id2 != id1);                       // a new content → a new id ✓
  {
    auto recs = cm.listRecords(scope);
    // Two rows: the original ✓ + the revision ✓ — but only ONE HEAD ✓
    // (the chain ✓ — the original is superseded ✓).
    CHECK(recs.size() == 2);
    auto heads = cm.listRecordHeads(scope);
    CHECK(heads.size() == 1);
    if (!heads.empty()) {
      CHECK(heads[0].id == id2);           // the newest ✓
      CHECK(heads[0].prevDigest == id1);   // the chain ✓
      CHECK(heads[0].payload == "{\"note\":\"revised\"}");
    }
    // The ORIGINAL is FROZEN ✓ — its payload never changed ✓.
    for (const auto& r : recs)
      if (r.id == id1) CHECK(r.payload == "{\"note\":\"first\"}");
  }

  // 3. A DISJOINT TEXT NEVER COLLAPSES ✓ — a new chain ✓ (no prev ✓).
  const std::string id3 = cm.rememberRecord(
      scope,
      "the user prefers dark mode in the editor", "operator",
      "{\"note\":\"theme\"}", 0.8, "open");
  {
    auto heads = cm.listRecordHeads(scope);
    CHECK(heads.size() == 2);
    for (const auto& h : heads)
      if (h.id == id3) CHECK(h.prevDigest.empty());   // its own chain ✓
  }

  // 4. THE SELECTION IS BY SIMILARITY ✓ (not recency ✓) under a TOKEN
  //    budget ✓ — the query picks the deploy record ✓ even though the
  //    theme record is newer ✓.
  {
    auto picked = cm.selectRecords(scope, "where does the deploy script live?",
                                   /*tokenBudget=*/200);
    CHECK(!picked.empty());
    if (!picked.empty())
      CHECK(picked[0].id == id2);   // the similar head ✓ (the newest ✓)
  }

  // 5. THE TOKEN BUDGET BOUNDS THE INJECTION ✓ — a tiny budget takes at
  //    most one record ✓.
  {
    auto picked = cm.selectRecords(scope, "deploy script", /*tokenBudget=*/4);
    CHECK(picked.size() <= 1);
  }

  // 6. THE ID IS CONTENT-ADDRESSED ✓ — the same content yields the same
  //    id ✓ (and the frozen record is NOT rewritten ✓).
  const std::string again = cm.rememberRecord(
      scope,
      "the deploy script lives in scripts/loadtest/deploy.sh", "operator",
      "{\"note\":\"changed\"}", 0.1, "resolved");
  CHECK(again == id1);
  {
    auto recs = cm.listRecords(scope);
    for (const auto& r : recs)
      if (r.id == id1) {
        CHECK(r.payload == "{\"note\":\"first\"}");   // frozen ✓
        CHECK(r.status == "open");                   // frozen ✓
      }
  }

  // 7. THE LOG IS THE WATERMARK ✓ — the distill event's covered seq is
  //    read back from the REAL store ✓ (no second ledger ✓).
  {
    // The seq space starts at 0 ✓ (the first event's seq IS 0 ✓).
    CHECK(cm.appendEvent(scope, "memory/distill", "{\"coversSeq\":41}") == 0);
    CHECK(cm.appendEvent(scope, "memory/distill", "{\"coversSeq\":57}") == 1);
    const auto events = cm.getEvents(scope);
    CHECK(nexus::distillWatermark(events) == 57);
    // The watermark is LOG-ONLY ✓ — it never reaches the model's surface ✓.
    const auto fold = nexus::foldSession(events);
    CHECK(fold.ok);
    for (const auto& node : fold.nodes)
      CHECK(node.type != "memory/distill");
  }

  // 8. THE BUDGETED INJECTION ✓ — the memory block ✓: the operator's
  //    explicit facts (the legacy KV ✓) PLUS the similarity-selected
  //    records ✓ — under ONE token budget ✓ (the 8192-byte cap became a
  //    token budget ✓: the system prompt is outside the compacted span ✓,
  //    so an unbounded memory block is a hole no compaction can close ✓).
  {
    cm.setMemory(scope, "build-command", "cmake --build build");
    cm.setMemory("main", "editor", "the operator uses vim");
    const std::string block = cm.buildMemoryBlock(
        scope, "where does the deploy script live?", /*tokenBudget=*/256);
    // Typed ✓ — the KV rows ride as EXACT lines ✓; each expected line is
    // COMPUTED from the fixture's own key + value ✓ (fixture-input
    // fidelity per the policy ✓).
    CHECK(hasExactLine(block, "- build-command: cmake --build build"));
    CHECK(hasExactLine(block, "- editor: the operator uses vim"));
    // The SIMILAR record rides along ✓ (the deploy fact is in the scope's
    // records ✓ — the query names it ✓). The DISTILLED records are the
    // similarity channel ✓ — the operator's OWN records ride the EXPLICIT
    // channel ✓ (section 9 ✓ — never twice ✓).
    cm.rememberRecord("main", "the deploy script lives in scripts/loadtest/deploy.sh",
                      "distill", "{}", 0.9, "open");
    // Typed ✓ — the similar record rides as a parsed record line ✓: the
    // fact compared is the fixture's OWN head fact (section 2's revision
    // — the head the similarity channel selects ✓), EXACT ✓; the age is
    // a parsed INT ✓. The product wording never lands on the assertion
    // side ✓.
    CHECK(ageOfFact(block,
                    "the deploy script lives in scripts/loadtest/deploy.sh "
                    "(updated)") >= 0);
    // The budget HOLDS ✓ — the block's own tokens must fit ✓ (the chars/4
    // estimate ✓ — the planner's ✓).
    CHECK(nexus::estimateTokens(block) <= 256);
    // A tiny budget DROPS the oversized rows ✓ (skipped, not fatal ✓) and
    // the block stays bounded ✓.
    const std::string tiny = cm.buildMemoryBlock(
        scope, "where does the deploy script live?", /*tokenBudget=*/2);
    CHECK(nexus::estimateTokens(tiny) <= 2);
    // An empty scope ✓ → an empty block ✓ (no noise ✓).
    nexus::ContextManager empty(
        (std::filesystem::temp_directory_path() /
         ("nexus-memory-empty-" + std::to_string(::getpid()) + ".db"))
            .string());
    CHECK(empty.buildMemoryBlock("s-nothing", "anything", 256).empty());
  }

  // 9. THE INJECTION'S HYGIENE ✓ — the operator's EXPLICIT facts ✓ (the KV
  //    ✓) and the DISTILLED records ✓ (the similarity ✓) are DISJOINT
  //    channels ✓ (the operator's fact is never injected TWICE ✓), and the
  //    agent's INTERNAL bookkeeping ✓ (the usage counters ✓) never rides
  //    the injection ✓ — it is not a fact ✓ (the live test's wart ✓).
  {
    cm.setMemory(scope, "deploy.path", "scripts/loadtest/deploy.sh");
    cm.setMemory(scope, "usage.prompt_tokens", "29786");
    // The operator's fact as a RECORD ✓ (the store ✓ — the `remember`
    // tool's write path ✓) — the SAME text as the KV row ✓.
    cm.rememberRecord(scope, "deploy.path: scripts/loadtest/deploy.sh",
                      "operator", "{}", 1.0, "open");
    // The query IS the fact ✓ → the record is a candidate ✓ → the filter is
    // what keeps it out of the similarity section ✓.
    const std::string block = cm.buildMemoryBlock(
        scope, "deploy.path: scripts/loadtest/deploy.sh", 512);
    // Typed ✓ — the explicit fact rides as an EXACT line ✓ (computed from
    // the fixture's own key + value ✓); the internal bookkeeping row NEVER
    // rides ✓ (exact-line absence ✓ — the parsed-element check ✓).
    const std::string deployLine = "- deploy.path: scripts/loadtest/deploy.sh";
    CHECK(hasExactLine(block, deployLine));
    CHECK(countLinesEqual(block, "- usage.prompt_tokens: 29786") == 0);
    // ONCE ✓ — the operator's record is not injected a second time ✓
    // (the parsed LINE COUNT ✓).
    CHECK(countLinesEqual(block, deployLine) == 1);
  }

  // 10. THE MIGRATION ✓ (the phase-4 task 2 step 5 ✓ — the operator's
  //     instruction ✓): the legacy KV's FACT rows become records ✓ (the
  //     store ✓ — with their sketches ✓). The agent's INTERNAL rows ✓ stay
  //     bookkeeping ✓. The migration is ADDITIVE ✓ (the KV rows stay ✓ —
  //     the operator's facts keep the always-live channel ✓) and IDEMPOTENT
  //     ✓ (the content-addressed id ✓).
  {
    cm.setMemory("main-legacy", "legacy.convention", "the old convention was X");
    cm.setMemory("main-legacy", "usage.prompt_tokens", "123");
    const int created = cm.migrateLegacyMemories();
    CHECK(created >= 1);  // the legacy fact row became a record ✓
    const auto recs = cm.listRecords("main-legacy");
    CHECK(recs.size() == 1);
    if (!recs.empty()) {
      CHECK(recs[0].provenance == "operator");
      // Typed ✓ — the migrated fact IS the fixture's own key + value
      // joined ✓ (EXACT equality against the computed string ✓).
      CHECK(recs[0].fact ==
            std::string("legacy.convention") + ": " + "the old convention was X");
      CHECK(!recs[0].sketch.empty());  // the sketch ✓ (the index ✓)
    }
    // The KV row STAYS ✓ (the migration is additive ✓).
    nexus::ContextManager::MemoryEntry e;
    CHECK(cm.getMemory("main-legacy", "legacy.convention", &e));
    CHECK(e.value == "the old convention was X");
    // The INTERNAL row is NOT a record ✓ (it is bookkeeping ✓).
    CHECK(cm.listRecords("main-legacy").size() == 1);
    // IDEMPOTENT ✓ — the second pass creates nothing ✓.
    CHECK(cm.migrateLegacyMemories() == 0);
    CHECK(cm.listRecords("main-legacy").size() == 1);
  }

  // 11. THE SCHEMA MIGRATION ✓ (2026-11-18 ✓ — the LIVE run ✓): a store
  //     opened on a DB whose `memory_record` table PREDATES the sketch
  //     column ✓ must still write its records ✓. THE LIVE DEFECT: the
  //     sketch column was added to the CREATE TABLE ✓ but `CREATE TABLE IF
  //     NOT EXISTS` never alters an EXISTING table ✓ — so the production
  //     DB's memory_record had no sketch column ✓ and EVERY record write
  //     failed with "no such column: sketch" ✓ — SILENTLY ✓ (the INSERT's
  //     result was never checked ✓) — while the capture's counter still
  //     logged "distilled 6 record(s)" ✓ and memory_band collected 296
  //     ORPHAN band rows ✓. The fresh-DB tests could never see it ✓ (a
  //     false green ✓ — the same class as the fake-server one ✓).
  {
    const std::string legacy =
        (std::filesystem::temp_directory_path() /
         ("nexus-memory-legacy-" + std::to_string(::getpid()) + ".db"))
            .string();
    std::filesystem::remove(legacy);
    // The OLD table ✓ — exactly the production DB's shape ✓ (no sketch ✓).
    {
      sqlite3* raw = nullptr;
      CHECK(sqlite3_open(legacy.c_str(), &raw) == SQLITE_OK);
      const char* oldDdl =
          "CREATE TABLE memory_record ("
          " id TEXT PRIMARY KEY, scope TEXT NOT NULL, fact TEXT NOT NULL,"
          " provenance TEXT NOT NULL, confidence REAL NOT NULL DEFAULT 0,"
          " status TEXT NOT NULL DEFAULT 'open', created_at INTEGER NOT NULL,"
          " updated_at INTEGER NOT NULL, prev_digest TEXT,"
          " payload TEXT NOT NULL DEFAULT '');";
      char* err = nullptr;
      CHECK(sqlite3_exec(raw, oldDdl, nullptr, nullptr, &err) == SQLITE_OK);
      if (err) sqlite3_free(err);
      sqlite3_close(raw);
    }
    {
      nexus::ContextManager legacyCm(legacy);
      const std::string id = legacyCm.rememberRecord(
          "main", "the legacy store still writes its records", "distill",
          "{\"source\":\"distill\"}", 0.9, "open");
      // The WRITE MUST LAND ✓ (it did not before the migration ✓).
      CHECK(!id.empty());
      const auto recs = legacyCm.listRecords("main");
      CHECK(recs.size() == 1);
      if (!recs.empty()) {
        CHECK(recs[0].fact == "the legacy store still writes its records");
        // The SKETCH is stored ✓ (the banded index's input ✓) — a NULL
        // sketch would silently disable the similarity lookup ✓.
        CHECK(!recs[0].sketch.empty());
      }
      // The SIMILARITY LOOKUP WORKS ✓ on the migrated table ✓ (the band
      // index is populated ✓).
      auto picked = legacyCm.selectRecords("main", "where does the legacy store write?", 128);
      CHECK(!picked.empty());
    }
    std::filesystem::remove(legacy);
  }

  // 12. THE SHARED INJECTION BUDGET ✓ (2026-11-18 ✓ — the operator's ruling
  //     ✓ — the live defect ✓): the budget is the 65536-byte cap expressed
  //     in TOKENS ✓ (16384 ✓ at the chars/4 estimate ✓) ✓ — and the LEARNED
  //     channel ✓ (the similarity-selected distilled records ✓) must NOT be
  //     starved by a large EXPLICIT channel ✓ (the operator's own KV rows ✓).
  //     THE LIVE DEFECT: at 2048 tokens ✓ the operator's 17 KV rows (≈4300
  //     tokens ✓) filled the budget ✓ and the "# Distilled project facts"
  //     section NEVER rode a request ✓ (the live dump ✓).
  {
    CHECK(nexus::kMemoryInjectionTokenBudget == 16384);
    // A large EXPLICIT channel ✓ — the operator's notes ✓ (each row is a
    // paragraph ✓ — the live shape ✓).
    std::string big;
    for (int i = 0; i < 12; ++i) {
      big += "the operator's note " + std::to_string(i) + " ";
      for (int k = 0; k < 120; ++k) big += "keeps writing about the project layout and its rules ";
      cm.setMemory("main", "note-" + std::to_string(i), big);
    }
    // The LEARNED fact ✓ — it must ride even though the explicit channel is
    // huge ✓.
    cm.rememberRecord("main",
                      "the deploy script lives in scripts/loadtest/deploy.sh",
                      "distill", "{}", 0.9, "open");
    const std::string block = cm.buildMemoryBlock(
        scope, "where does the deploy script live?",
        nexus::kMemoryInjectionTokenBudget);
    // The LEARNED CHANNEL RIDES ✓ (the starvation is gone ✓) — typed:
    // the similar head record's fact rides as a parsed record line ✓
    // (section 2's revision — the fixture's own fact ✓, EXACT ✓). NOTE:
    // the ORIGINAL substring claim was satisfied by THIS line — the
    // main-scope base-fact record's line does NOT fit the leftover
    // budget after the 12 huge notes ✓ (the conversion made the implicit
    // claim explicit and it turned out false for the base fact ✓). The
    // header WORDING is the product's ✓ never pinned ✓ (degraded per the
    // categorical rule ✓).
    CHECK(ageOfFact(block,
                    "the deploy script lives in scripts/loadtest/deploy.sh "
                    "(updated)") >= 0);
    // The EXPLICIT CHANNEL STILL RIDES ✓ — the small operator row is an
    // EXACT line ✓ (computed from the fixture's own key + value ✓ — the
    // first main-scope row, so it always fits the full budget ✓; which
    // big notes fit depends on the order ✓, so the channel is proven by
    // its guaranteed-smallest row ✓).
    CHECK(hasExactLine(block, "- editor: the operator uses vim"));
    // AND THE BLOCK STAYS BOUNDED ✓ (the spec §4 ✓ — the byte cap is the
    // budget ✓ — no unbounded hole in the system prompt ✓).
    CHECK(nexus::estimateTokens(block) <= nexus::kMemoryInjectionTokenBudget);
  }

  // 13. THE DELETE PRIMITIVE ✓ (G1/G8 — the lifecycle's delete ✓): the
  //     record + EVERY band row go in ONE transaction ✓ (the orphan-band
  //     incident's shape must not recur ✓ — a record deleted WITHOUT its
  //     bands leaves ghost candidates poisoning the banded lookup ✓); an
  //     ABSENT id -> false with zero rows touched ✓ (the rollback ✓). The
  //     band count is asserted via the memory_id index path ✓ (the new
  //     index ✓ — G8: no path existed to find a record's bands before).
  {
    const std::string idD = cm.rememberRecord(
        scope, "the delete primitive test fact rides the band index",
        "operator", "{}", 0.8, "open");
    CHECK(!idD.empty());
    // A raw connection ✓ (the test links SQLite ✓) — the band count via
    // the memory_id index path ✓.
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(db.c_str(), &raw) == SQLITE_OK);
    auto bandCount = [&](sqlite3* h, const std::string& id) -> long long {
      if (!h) return -1;
      sqlite3_stmt* st = nullptr;
      long long n = -1;
      if (sqlite3_prepare_v2(h, "SELECT COUNT(*) FROM memory_band"
                                " WHERE memory_id = ?;",
                             -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
      }
      return n;
    };
    CHECK(bandCount(raw, idD) == 8);  // kMemoryBands rows per record ✓
    // THE DELETE ✓ — the record AND its bands ✓ (one transaction ✓).
    CHECK(cm.deleteRecord(idD));
    CHECK(bandCount(raw, idD) == 0);  // no orphan bands ✓
    auto recs = cm.listRecords(scope);
    bool gone = true;
    for (const auto& r : recs)
      if (r.id == idD) gone = false;
    CHECK(gone);
    // AN ABSENT id -> false ✓ (zero rows touched ✓ — the rollback ✓).
    CHECK(!cm.deleteRecord(idD));
    CHECK(!cm.deleteRecord("ev_absent_id"));
    if (raw) sqlite3_close(raw);
  }

  // 14. THE CONDENSE STATE ✓ (G1 Task 2): countRecordsCreatedSince counts
  //     the store ✓ (global ✓ — the gate's accumulation condition), and the
  //     condense.* KV keys NEVER ride the injection ✓ (the internal-key
  //     filter ✓ — the usage.*-as-facts wart must not recur ✓).
  {
    const long long n0 = cm.countRecordsCreatedSince(0);
    CHECK(n0 > 0);  // the earlier blocks left records ✓
    // A FUTURE watermark counts nothing ✓ (year 2100 ✓).
    CHECK(cm.countRecordsCreatedSince(4102444800000LL) == 0);
    // ONE new record → +1 ✓.
    const std::string idN = cm.rememberRecord(
        scope, "a fresh record for the condense count pin", "operator", "{}",
        0.5, "open");
    CHECK(!idN.empty());
    CHECK(cm.countRecordsCreatedSince(0) == n0 + 1);
    // The state keys are INTERNAL ✓ — they never ride the injection ✓.
    // (The budget is the FULL one ✓ so the rows fit ✓ — an under-budget
    // truncation could hide a leak and fake the green ✓.)
    cm.setMemory("main", "condense.last_run_at", "1798000000000");
    cm.setMemory("main", "condense.last_run_count", "16");
    const std::string block = cm.buildMemoryBlock(
        scope, "the fresh record for the condense count pin",
        nexus::kMemoryInjectionTokenBudget);
    // Typed ✓ — the internal state keys NEVER ride ✓: exact-line absence
    // for each fixture-written row ✓ (the parsed-element check ✓ — the
    // timestamp value is part of its row's exact line ✓).
    CHECK(countLinesEqual(block, "- condense.last_run_at: 1798000000000") == 0);
    CHECK(countLinesEqual(block, "- condense.last_run_count: 16") == 0);
    cm.deleteRecord(idN);  // the pin cleans up after itself ✓
  }

  // 15. THE RECALL-TIME STALENESS ✓ (G1 Task 5): the injected record line
  //     carries its age ✓ ("(saved N days ago)" — a fresh record reads
  //     "saved 0 days ago" ✓), and the section header teaches
  //     verify-before-trust ✓ (claude-code's memoryTypes.ts:245-255 shape ✓
  //     — memories are point-in-time observations; the model sees the age
  //     AT THE LINE ✓ and the rule AT THE HEADER ✓).
  {
    const std::string idS = cm.rememberRecord(
        scope, "the staleness pin fact rides the age suffix", "distill", "{}",
        0.9, "open");
    CHECK(!idS.empty());
    // THE FRESH RECORD ✓ — age 0 ✓ + the header rule ✓.
    const std::string fresh =
        cm.buildMemoryBlock(scope, "the staleness pin fact", 4096);
    // THE FRESH RECORD ✓ — the age parses as 0 ✓ (INT ✓ — fixture-derived:
    // the record is fresh ✓); the fact part is compared EXACT ✓ against
    // the fixture's own string ✓. The header rule's WORDING
    // ("POINT-IN-TIME"/"verify") is the product's ✓ never pinned ✓
    // (degraded — the age-at-the-line IS the recall-time-staleness proof
    // ✓).
    CHECK(ageOfFact(fresh, "the staleness pin fact rides the age suffix") == 0);
    // BACKDATE the record 5 days ✓ (the raw SQL ✓ — updatedAt is the
    // store's column ✓).
    const long long now =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(cm.dbPath().c_str(), &raw) == SQLITE_OK);
    if (raw) {
      sqlite3_stmt* st = nullptr;
      if (sqlite3_prepare_v2(raw, "UPDATE memory_record SET updated_at = ? "
                                  "WHERE id = ?;",
                             -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, now - 5LL * 24 * 60 * 60 * 1000);
        sqlite3_bind_text(st, 2, idS.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
      }
      sqlite3_close(raw);
    }
    // THE AGED RECORD ✓ — "(saved 5 days ago)" ✓.
    const std::string aged =
        cm.buildMemoryBlock(scope, "the staleness pin fact", 4096);
    // THE AGED RECORD ✓ — the age parses as 5 ✓ (INT ✓ — computed from
    // the fixture's own 5-day backdate ✓).
    CHECK(ageOfFact(aged, "the staleness pin fact rides the age suffix") == 5);
    cm.deleteRecord(idS);  // clean up ✓
  }

  // 16. THE INJECTION RANKING/FILTER/BUDGET ✓ (G4 — Task 6):
  //     (a) 40 bookkeeping rows in the scope can no longer push real facts
  //     past the 32-row cap ✓ (the SQL-side internal filter runs BEFORE the
  //     LIMIT ✓ — the usage.*-crowding shape ✓); (b) the budget charges the
  //     SHIPPED LINE once ✓ — the payload never ships, never charges ✓;
  //     (c) the ranking is the combined score ✓ (sim * (0.6 + 0.4 *
  //     confidence) ✓ — similarity survives, confidence modulates, recency
  //     tie-breaks ✓ — the confidence-only re-sort is gone ✓).
  {
    // (a) THE FILTER ✓ — 5 real KV facts ✓ THEN 40 usage.* rows crowd the
    //     scope ✓ (the newer bookkeeping rows occupy the LIMIT's slots in
    //     the old shape ✓ — the facts are pushed out unseen ✓).
    const std::vector<std::string> kvFacts = {
        "fact-alpha rides the injection filter pin",
        "fact-beta rides the injection filter pin",
        "fact-gamma rides the injection filter pin",
        "fact-delta rides the injection filter pin",
        "fact-epsilon rides the injection filter pin"};
    for (const auto& fact : kvFacts)
      cm.setMemory(scope, "kv-" + fact.substr(5, 5), fact);
    for (int i = 0; i < 40; ++i)
      cm.setMemory(scope, "usage.counter-" + std::to_string(i), "x");
    const std::string blockA =
        cm.buildMemoryBlock(scope, "the injection filter", 16384);
    // Typed ✓ — each fact rides as an EXACT line ✓ (computed with the
    // SAME key derivation the fixture feeds the product ✓).
    for (const auto& fact : kvFacts)
      CHECK(hasExactLine(blockA, "- kv-" + fact.substr(5, 5) + ": " + fact));
    // The bookkeeping rows never ride ✓ (the internal filter ✓) — typed:
    // exact-line absence for EVERY fixture-written usage row ✓.
    for (int i = 0; i < 40; ++i)
      CHECK(countLinesEqual(blockA,
                            "- usage.counter-" + std::to_string(i) + ": x") == 0);

    // (b) THE ONE ESTIMATOR ✓ — a record whose payload is huge ✓ (the
    //     payload NEVER ships ✓) still fits a tight budget ✓ (the old
    //     fact+payload charge ≈ 1000 tokens evicted it ✓).
    const std::string bigPayload(4000, 'p');
    const std::string idB = cm.rememberRecord(
        scope, "the tight budget record for the estimator pin", "distill",
        bigPayload, 0.9, "open");
    CHECK(!idB.empty());
    const auto pickedB = cm.selectRecords(
        scope, "the tight budget record for the estimator pin", 200);
    bool bPicked = false;
    for (const auto& r : pickedB)
      if (r.id == idB) bPicked = true;
    CHECK(bPicked);  // the shipped line ≈ 17 tokens ✓ fits 200 ✓.

    // (c) THE RANKING ✓ — the combined formula with pinned numbers ✓.
    //     H: verbatim to the query, LOW confidence ✓. L: loosely related,
    //     HIGH confidence ✓. The old confidence-only sort put L first ✓;
    //     the formula puts H first ✓.
    const std::string query =
        "the deployment pipeline runs on the northern cluster";
    const std::string factH = query;
    const std::string factL =
        "the build cache is warmed on the southern cluster nightly";
    const std::string idH =
        cm.rememberRecord("main", factH, "distill", "{}", 0.1, "open");
    const std::string idL =
        cm.rememberRecord("main", factL, "distill", "{}", 1.0, "open");
    CHECK(!idH.empty() && !idL.empty());
    // The formula's precondition, computed with the SAME sketch seam ✓.
    const auto qs = nexus::sketchVector(query, 64);
    double simH = 0.0;
    double simL = 0.0;
    for (const auto& r : cm.listRecords("main")) {
      if (r.id == idH) simH = nexus::sketchSimilarity(qs, r.sketch);
      if (r.id == idL) simL = nexus::sketchSimilarity(qs, r.sketch);
    }
    const double scoreH = simH * (0.6 + 0.4 * 0.1);
    const double scoreL = simL * (0.6 + 0.4 * 1.0);
    CHECK(scoreH > scoreL);  // the fixture's premise ✓ (else the facts
                             // need widening ✓ — the CHECK says so loudly ✓)
    const std::string blockC = cm.buildMemoryBlock("main", query, 16384);
    // Typed ✓ — the order is read off the PARSED lines ✓: the line INDEX
    // of each record line whose fact part equals the fixture's own string
    // EXACT ✓ (ints ✓ — the product wording never lands on the assertion
    // side ✓).
    const long long idxH = lineIndexOfFact(blockC, factH);
    const long long idxL = lineIndexOfFact(blockC, factL);
    CHECK(idxH >= 0);
    CHECK(idxL >= 0);
    CHECK(idxH < idxL);  // H rides BEFORE L ✓ — the formula's order ✓.
    cm.deleteRecord(idB);
    cm.deleteRecord(idH);
    cm.deleteRecord(idL);
  }

  std::filesystem::remove(db);
  if (failures == 0) std::printf("memory_store: all passed\n");
  return failures == 0 ? 0 : 1;
}
