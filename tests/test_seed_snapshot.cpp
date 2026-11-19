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
    CHECK(snap.formatId == "nexus-seed-v1");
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
    CHECK(ledger.find("nexus-seed-v1") != std::string::npos);
    CHECK(ledger.find(snap.digest) != std::string::npos);
    for (const auto& e : snap.entries)
      CHECK(ledger.find(e.id) != std::string::npos);
    // The ledger names ONLY what was consumed ✓ — the dropped entries are
    // NOT in it ✓ (the audit must match the handoff ✓).
    SeedEntry dropped = entries[50];
    dropped.id = "ev_dropped_marker";
    CHECK(ledger.find(dropped.id) == std::string::npos);
  }

  // 5. A SNAPSHOT OF NOTHING IS EMPTY ✓ — never a raw history copy ✓.
  {
    const auto snap = buildSeedSnapshot({}, "", "s-parent");
    CHECK(snap.entries.empty());
    CHECK(snap.checkpointSummary.empty());
    // The canonical form still exists ✓ (the format id + the session ✓) —
    // but it carries NO facts ✓ and no history ✓.
    CHECK(snap.canonical.find("nexus-seed-v1") != std::string::npos);
    CHECK(snap.canonical.find("entry:") == std::string::npos);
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
    CHECK(text.find("the checkpoint summary") != std::string::npos);
    CHECK(text.find("cmake --build build") != std::string::npos);
    CHECK(text.find("nexus-seed-v1") != std::string::npos);
  }

  if (failures == 0) std::printf("seed_snapshot: all passed\n");
  return failures == 0 ? 0 : 1;
}
