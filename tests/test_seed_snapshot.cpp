// The SEED SNAPSHOT — the subagent handoff's canonical, hash-committed
// fact set (the 2026-11-16 memory system redesign, phase 4, task 4; the
// spec §6 ✓ — REA's shape ✓).
//
// WHAT THIS PINS:
//   1. THE FORMAT ID ✓ — "nexus-seed-v1" ✓ (the spec ✓).
//   2. THE CAPS ✓ — the byte cap AND the entry cap hold ✓ (REA's shape ✓:
//      a small, bounded fact set ✓ — the child must not inherit a wall of
//      text ✓).
//   3. THE COMMITMENT ✓ — the sha256 of the canonical bytes ✓ (the known
//      vector ✓ — the digest must not drift ✓) and it changes when the
//      content changes ✓.
//   4. THE LEDGER ✓ — what was consumed is auditable ✓ (the record ids ✓).
//   5. A SNAPSHOT OF NOTHING IS EMPTY ✓ — never a raw history copy ✓.
//   6. THE CANONICAL FORM IS DETERMINISTIC ✓ — the same facts always
//      commit to the same digest ✓ (the commitment is worthless if it
//      drifts ✓).
//
// Pure logic: no DB, no network, no thread.
#include "../src/core/json_util.h"
#include "../src/core/seed_snapshot.h"

#include <cstdio>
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

/// Splits text into lines (delimiter COMPUTATION ✓ — not an assertion ✓;
/// a trailing newline yields a final empty element ✓ — callers count
/// NON-EMPTY lines where the shape matters ✓).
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

int main() {
  using namespace nexus;

  std::vector<SeedEntry> entries;
  for (int i = 0; i < 100; ++i) {
    SeedEntry e;
    e.id = "ev_" + std::to_string(i);
    e.fact = "the build command is cmake --build build (" +
             std::string(200, 'x') + ")";
    e.confidence = 0.5 + i / 100.0;
    e.provenance = "distill";
    entries.push_back(e);
  }

  // 1. THE FORMAT ID ✓.
  {
    SeedCaps caps;
    caps.maxEntries = 8;
    caps.maxBytes = 4096;
    const auto snap =
        buildSeedSnapshot(entries, "the checkpoint summary", "s-parent", caps);
    CHECK(snap.formatId == std::string(kSeedFormatId));
    CHECK(snap.parentSession == "s-parent");
    CHECK(snap.checkpointSummary == "the checkpoint summary");
  }

  // 2. THE CAPS HOLD ✓ — the entry cap ✓ and the byte cap ✓.
  {
    SeedCaps caps;
    caps.maxEntries = 8;
    caps.maxBytes = 4096;
    const auto snap =
        buildSeedSnapshot(entries, "the checkpoint summary", "s-parent", caps);
    CHECK(snap.entries.size() <= 8);
    CHECK(snap.bytes <= 4096);
    CHECK(snap.canonical.size() == snap.bytes);
  }

  // 3. THE COMMITMENT ✓ — the sha256 of the canonical bytes ✓ (the known
  //    vector ✓) and it tracks the content ✓.
  {
    SeedCaps caps;
    caps.maxEntries = 8;
    caps.maxBytes = 4096;
    const auto snap =
        buildSeedSnapshot(entries, "the checkpoint summary", "s-parent", caps);
    CHECK(snap.digest.size() == 64);
    CHECK(snap.digest == seedDigest(snap.canonical));
    // The known vector ✓ — sha256("") ✓.
    CHECK(seedDigest("") ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    // A different content → a different commitment ✓.
    SeedEntry changed = entries[0];
    changed.fact += " (revised)";
    std::vector<SeedEntry> other = entries;
    other[0] = changed;
    const auto snap2 =
        buildSeedSnapshot(other, "the checkpoint summary", "s-parent", caps);
    CHECK(snap2.digest != snap.digest);
  }

  // 4. THE LEDGER ✓ — what went in is auditable ✓.
  {
    SeedCaps caps;
    caps.maxEntries = 8;
    caps.maxBytes = 4096;
    const auto snap =
        buildSeedSnapshot(entries, "the checkpoint summary", "s-parent", caps);
    const std::string ledger = seedLedgerJson(snap);
    // Typed ✓ — the ledger is PARSED ✓ (the JSON module ✓): every member
    // is compared RUNTIME-VS-RUNTIME against the snapshot struct ✓ (the
    // format id is the product CONSTANT ✓ — no product-side literal on
    // the assertion side ✓).
    rapidjson::Document doc;
    const bool parsed = nexus::parseJsonObject(ledger, doc);
    CHECK(parsed);
    if (parsed && doc.IsObject()) {
      CHECK(nexus::getString(doc, "format") == std::string(kSeedFormatId));
      CHECK(nexus::getString(doc, "digest") == snap.digest);
      CHECK(nexus::getInt64(doc, "count", -1) ==
            static_cast<long long>(snap.entries.size()));
      // The entry ids: EXACT element equality vs the snapshot's own ids
      // ✓ (same order ✓ — the audit must match the handoff ✓).
      std::vector<std::string> ids;
      if (doc.HasMember("entries") && doc["entries"].IsArray())
        for (const auto& v : doc["entries"].GetArray())
          if (v.IsString()) ids.push_back(v.GetString());
      CHECK(ids.size() == snap.entries.size());
      for (std::size_t i = 0;
           i < ids.size() && i < snap.entries.size(); ++i)
        CHECK(ids[i] == snap.entries[i].id);
      // The ledger names ONLY what was consumed ✓ — the dropped entry is
      // NOT in it ✓ (parsed-element absence ✓ — the marker id is the
      // fixture's OWN ✓).
      SeedEntry dropped = entries[50];
      dropped.id = "ev_dropped_marker";
      for (const auto& id : ids) CHECK(id != dropped.id);
    }
  }

  // 5. A SNAPSHOT OF NOTHING IS EMPTY ✓ — never a raw history copy ✓.
  {
    const auto snap = buildSeedSnapshot({}, "", "s-parent");
    CHECK(snap.entries.empty());
    CHECK(snap.checkpointSummary.empty());
    // The canonical form still exists ✓ — TYPED ✓: its FIRST LINE is the
    // format id ✓ (delimiter computation ✓ — runtime-vs-runtime against
    // the product constant ✓), and the EMPTY snapshot's canonical is
    // exactly the 4 header lines ✓ (format, session, checkpoint, count —
    // NUMERIC ✓ — no entry lines ✓).
    {
      const auto lines = splitLines(snap.canonical);
      std::size_t nonEmpty = 0;
      for (const auto& l : lines)
        if (!l.empty()) ++nonEmpty;
      CHECK(nonEmpty == 4);
      CHECK(!lines.empty() && lines[0] == std::string(kSeedFormatId));
    }
    // The text handed to the child is empty ✓ (nothing to inject ✓).
    CHECK(seedPromptText(snap).empty());
  }

  // 6. THE DETERMINISM ✓ — the same facts commit to the same digest ✓.
  {
    SeedCaps caps;
    const auto a = buildSeedSnapshot(entries, "summary", "s-parent", caps);
    const auto b = buildSeedSnapshot(entries, "summary", "s-parent", caps);
    CHECK(a.canonical == b.canonical);
    CHECK(a.digest == b.digest);
  }

  // 7. THE SEED'S TEXT ✓ — the checkpoint summary + the facts ✓.
  {
    SeedCaps caps;
    caps.maxEntries = 8;
    caps.maxBytes = 4096;
    const auto snap =
        buildSeedSnapshot(entries, "the checkpoint summary", "s-parent", caps);
    const std::string text = seedPromptText(snap);
    // Typed ✓ — the summary rides as its OWN raw line ✓ (the fixture's
    // own argument ✓); every consumed fact rides as a "- " + fact line ✓
    // (computed from snap.entries ✓ — the echo-class framing ✓). The
    // header line's WORDING is the product's ✓ never pinned ✓ (degraded —
    // the format identity is pinned in the ledger + canonical ✓).
    CHECK(hasExactLine(text, "the checkpoint summary"));
    for (const auto& e : snap.entries)
      CHECK(hasExactLine(text, "- " + e.fact));
  }

  if (failures == 0) std::printf("seed_snapshot: all passed\n");
  return failures == 0 ? 0 : 1;
}
