// THE MAIN-AGENT SEED — the established-head set (query-INDEPENDENT ✓) +
// the marked section + the child strip (the deterministic memory distill,
// Task 3). A temporary SQLite file ✓ (never the production DB ✓); no
// network, no TUI. WHAT THIS PINS:
//   1. selectEstablishedHeads — the chain HEADS only ✓ (a superseded
//      revision is excluded ✓), ranked by confidence × recency ✓, capped
//      by the token budget ✓; an EMPTY store yields EMPTY ✓.
//   2. THE COMPOSITION — the established heads become a SeedSnapshot with
//      an EMPTY checkpoint ✓; seedPromptText renders the fact lines ✓;
//      mainSeedSection wraps them in the markers ✓.
//   3. REVIEW FOCUS #2 — a FRESH session with an EMPTY store OMITS the
//      section entirely ✓ (no empty/garbage block ✓).
//   4. REVIEW FOCUS #5 — the child strip removes the marked section,
//      leaving the prompt BYTE-IDENTICAL to the no-seed composition ✓.
#include "../src/core/context_manager.h"
#include "../src/core/memory_seed_main.h"
#include "../src/core/seed_snapshot.h"

#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

// --- TYPED LINE READS ✓ (delimiter splits; assertions on PARSED lines ✓) --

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

/// True iff some line EXACTLY equals the given line ✓.
static bool hasExactLine(const std::string& text, const std::string& line) {
  for (const auto& l : splitLines(text))
    if (l == line) return true;
  return false;
}

/// The fixture facts ✓ — DISJOINT on purpose ✓ (the store merges
/// near-duplicates into one chain ✓ — a collapsed fixture would silently
/// change what the selection sees ✓).
static const char* kFactA =
    "the northern deploy pipeline lives in infra/deploy-north";
static const char* kFactB =
    "the southern build cache lives in infra/cache-south";
static const char* kFactC = "the eastern test rig lives in infra/rig-east";

/// A fresh temp DB ✓ (the file is removed on teardown ✓).
struct Fixture {
  std::string db;
  std::shared_ptr<nexus::ContextManager> ctx;
  explicit Fixture(const std::string& name) {
    db = (std::filesystem::temp_directory_path() /
          ("nexus-seed-main-" + std::to_string(::getpid()) + "-" + name +
           ".db"))
             .string();
    std::filesystem::remove(db);
    ctx = std::make_shared<nexus::ContextManager>(db);
  }
  ~Fixture() {
    ctx.reset();
    std::filesystem::remove(db);
    std::filesystem::remove(db + "-wal");
    std::filesystem::remove(db + "-shm");
  }
};

int main() {
  // 1. AN EMPTY STORE → EMPTY ✓ (the fresh-session case ✓).
  {
    Fixture f("empty");
    CHECK(f.ctx->selectEstablishedHeads("main", 100000).empty());
    // A non-positive budget yields nothing ✓.
    f.ctx->rememberRecord("main", kFactA, "operator", "{}", 0.9, "open");
    CHECK(f.ctx->selectEstablishedHeads("main", 0).empty());
    CHECK(f.ctx->selectEstablishedHeads("main", -5).empty());
  }
  // 2. THE RANKING ✓ — confidence × recency: the same-day records rank by
  //    confidence ✓ (A 0.9 > C 0.7 > B 0.5 ✓).
  {
    Fixture f("rank");
    const std::string idA =
        f.ctx->rememberRecord("main", kFactA, "operator", "{}", 0.9, "open");
    const std::string idB =
        f.ctx->rememberRecord("main", kFactB, "operator", "{}", 0.5, "open");
    const std::string idC =
        f.ctx->rememberRecord("main", kFactC, "operator", "{}", 0.7, "open");
    CHECK(!idA.empty() && !idB.empty() && !idC.empty());
    const auto heads = f.ctx->selectEstablishedHeads("main", 100000);
    CHECK(heads.size() == 3);
    if (heads.size() == 3) {
      CHECK(heads[0].id == idA);
      CHECK(heads[1].id == idC);
      CHECK(heads[2].id == idB);
    }
  }
  // 2b. THE CAP ✓ — a budget that fits nothing yields NOTHING ✓ (the
  //    charge is the shipped line ✓ — one line alone exceeds 1 token ✓).
  {
    Fixture f("cap");
    f.ctx->rememberRecord("main", kFactA, "operator", "{}", 0.9, "open");
    f.ctx->rememberRecord("main", kFactB, "operator", "{}", 0.5, "open");
    CHECK(f.ctx->selectEstablishedHeads("main", 1).empty());
    CHECK(f.ctx->selectEstablishedHeads("main", 100000).size() == 2);
  }
  // 2c. HEADS ONLY ✓ — a near-duplicate insert chains (the write-time
  //    revision ✓), and the superseded revision is NOT a head ✓.
  {
    Fixture f("heads");
    const std::string oldId = f.ctx->rememberRecord(
        "main", "the northern build cache warms on every fresh checkout",
        "operator", "{}", 0.9, "open");
    const std::string newId = f.ctx->rememberRecord(
        "main", "the northern build cache warms on a fresh checkout",
        "operator", "{}", 0.9, "open");
    CHECK(!oldId.empty() && !newId.empty());
    CHECK(oldId != newId);  // two rows ✓ — the chain links them ✓
    const auto heads = f.ctx->selectEstablishedHeads("main", 100000);
    bool hasNew = false, hasOld = false;
    for (const auto& r : heads) {
      if (r.id == newId) hasNew = true;
      if (r.id == oldId) hasOld = true;
    }
    CHECK(hasNew);    // the chain head rides ✓
    CHECK(!hasOld);   // the superseded revision is excluded ✓
  }
  // 3. THE COMPOSITION ✓ — the established heads become a snapshot with an
  //    EMPTY checkpoint ✓; the section carries the markers + the fact lines
  //    ✓ and NO checkpoint section ✓.
  {
    Fixture f("compose");
    f.ctx->rememberRecord("main", kFactA, "operator", "{}", 0.9, "open");
    f.ctx->rememberRecord("main", kFactC, "operator", "{}", 0.7, "open");
    std::vector<nexus::SeedEntry> entries;
    for (const auto& r : f.ctx->selectEstablishedHeads("main", 100000)) {
      nexus::SeedEntry e;
      e.id = r.id;
      e.fact = r.fact;
      e.confidence = r.confidence;
      e.provenance = r.provenance;
      entries.push_back(std::move(e));
    }
    CHECK(entries.size() == 2);
    const auto snapshot =
        nexus::buildSeedSnapshot(entries, std::string(), "s-seed");
    CHECK(snapshot.checkpointSummary.empty());  // FACT ENTRIES ONLY ✓
    CHECK(snapshot.entries.size() == 2);
    const std::string section = nexus::mainSeedSection(snapshot);
    CHECK(!section.empty());
    CHECK(hasExactLine(section, nexus::kMainSeedBeginMarker));
    CHECK(hasExactLine(section, nexus::kMainSeedEndMarker));
    // Typed ✓ — each fact line is EXACTLY the fixture's own fact ✓.
    CHECK(hasExactLine(section, "- " + std::string(kFactA)));
    CHECK(hasExactLine(section, "- " + std::string(kFactC)));
    // The checkpoint section is absent ✓ (the main seed carries none ✓).
    CHECK(!hasExactLine(section, "## The parent's checkpoint"));
  }
  // 4. REVIEW FOCUS #2 ✓ — an EMPTY store OMITS the section entirely ✓.
  {
    Fixture f("omit");
    const auto heads = f.ctx->selectEstablishedHeads("main", 100000);
    std::vector<nexus::SeedEntry> entries;
    for (const auto& r : heads) {
      nexus::SeedEntry e;
      e.id = r.id;
      e.fact = r.fact;
      e.confidence = r.confidence;
      e.provenance = r.provenance;
      entries.push_back(std::move(e));
    }
    const auto snapshot =
        nexus::buildSeedSnapshot(entries, std::string(), "s-fresh");
    CHECK(snapshot.entries.empty());
    CHECK(nexus::seedPromptText(snapshot).empty());
    CHECK(nexus::mainSeedSection(snapshot).empty());  // OMITTED ✓
  }
  // 5. REVIEW FOCUS #5 ✓ — the strip removes the marked section and leaves
  //    the prompt BYTE-IDENTICAL to the no-seed composition ✓.
  {
    Fixture f("strip");
    f.ctx->rememberRecord("main", kFactA, "operator", "{}", 0.9, "open");
    std::vector<nexus::SeedEntry> entries;
    for (const auto& r : f.ctx->selectEstablishedHeads("main", 100000)) {
      nexus::SeedEntry e;
      e.id = r.id;
      e.fact = r.fact;
      e.confidence = r.confidence;
      e.provenance = r.provenance;
      entries.push_back(std::move(e));
    }
    const auto snapshot =
        nexus::buildSeedSnapshot(entries, std::string(), "s-strip");
    const std::string section = nexus::mainSeedSection(snapshot);
    CHECK(!section.empty());
    // The composition's shape ✓: base + "\n\n" + section.
    const std::string baseWithNl = "the system prompt\n";
    const std::string basePlain = "the system prompt";
    const std::string composed = baseWithNl + "\n\n" + section;
    CHECK(nexus::stripMainSeedSection(composed) == baseWithNl);
    CHECK(nexus::stripMainSeedSection(basePlain + "\n\n" + section) ==
          basePlain);
    // A prompt WITHOUT the section is untouched ✓.
    CHECK(nexus::stripMainSeedSection(basePlain) == basePlain);
    // The section ALONE strips to empty ✓.
    CHECK(nexus::stripMainSeedSection("\n\n" + section).empty());
  }
  // 6. THE BUDGET CONSTANT ✓ — positive ✓ (the value is the builder's ✓).
  CHECK(nexus::kMainSeedTokenBudget > 0);

  if (failures == 0) std::printf("memory_seed_main: all passed\n");
  return failures == 0 ? 0 : 1;
}
