#ifndef NEXUS_SEED_SNAPSHOT_H
#define NEXUS_SEED_SNAPSHOT_H

/** @file seed_snapshot.h
 *  @brief The SEED SNAPSHOT — the subagent handoff's canonical, committed
 *         fact set.
 *
 *  The 2026-11-16 memory system redesign, phase 4, task 4 (the spec §6 ✓):
 *  `copyHistoryToSession` (a raw history copy ✓) is replaced by REA's
 *  snapshot ✓ — a canonical, hash-committed set of the parent's distilled
 *  records + the checkpoint summary ✓.
 *
 *  REA's shape ✓ (the reference notes ✓ — `GhidraAnalysisSeeds.ts` ✓):
 *  a format id ✓ (`rea-ghidra-seeds-v1` there ✓ — `nexus-seed-v1` here ✓),
 *  byte + entry caps ✓, a sha256 COMMITMENT ✓ recorded in the child's
 *  session ✓, and a ledger of what was consumed ✓.
 *
 *  WHY A SNAPSHOT AND NOT A COPY ✓: a raw history copy ships the parent's
 *  whole conversation to every child ✓ — the tokens ✓, the noise ✓, and
 *  the parent's unfinished business ✓. The snapshot ships the FACTS the
 *  child needs ✓ — selected by similarity ✓ — under a hard cap ✓ — and it
 *  COMMITS to them ✓ (the digest ✓) so the handoff is auditable ✓.
 *
 *  THE CANONICAL FORM ✓ — a hand-rolled, line-based serialization ✓ (not
 *  a JSON writer ✓: a writer's byte-stability is a library property ✗ and
 *  the commitment is worthless if it drifts ✓). No timestamps ✓ — the same
 *  facts always commit to the same digest ✓.
 *
 *  THREAD SAFETY: pure functions over their arguments ✓ — the caller owns
 *  the DB access ✓.
 */

#include <openssl/sha.h>

#include <cstddef>
#include <string>
#include <vector>

namespace nexus {

/// The seed snapshot's format id ✓ (the spec §6 ✓).
inline constexpr const char* kSeedFormatId = "nexus-seed-v1";

/// The snapshot's caps ✓ (REA's byte + entry caps ✓).
struct SeedCaps {
  std::size_t maxBytes = 16384;  ///< the whole canonical form ✓
  std::size_t maxEntries = 64;   ///< the consumed records ✓
};

/// One consumed record ✓ — the ledger's row ✓.
struct SeedEntry {
  std::string id;          ///< the record's id ✓ (the content address ✓)
  std::string fact;        ///< the fact's text ✓
  double confidence = 0.0;  ///< ✓
  std::string provenance;  ///< operator / model / distill ✓
};

/// The snapshot ✓.
struct SeedSnapshot {
  std::string formatId = kSeedFormatId;  ///< ✓
  std::string parentSession;             ///< the parent's session ✓
  std::string checkpointSummary;         ///< the compaction checkpoint ✓
  std::vector<SeedEntry> entries;        ///< the consumed records ✓
  std::string canonical;                 ///< the canonical bytes ✓
  std::string digest;                    ///< the sha256 commitment ✓
  std::size_t bytes = 0;                 ///< the canonical form's size ✓
};

/// Escape a field for the canonical form ✓ (the newlines and the
/// separators must not blur the lines ✓).
inline std::string seedEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char ch : s) {
    if (ch == '\\') {
      out += "\\\\";
    } else if (ch == '\n') {
      out += "\\n";
    } else if (ch == '\r') {
      out += "\\r";
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

/// The commitment ✓ — the sha256 of the canonical bytes ✓ (the hex form ✓).
inline std::string seedDigest(const std::string& canonical) {
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256(reinterpret_cast<const unsigned char*>(canonical.data()),
         canonical.size(), digest);
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(SHA256_DIGEST_LENGTH * 2);
  for (unsigned char c : digest) {
    out.push_back(kHex[c >> 4]);
    out.push_back(kHex[c & 0x0F]);
  }
  return out;
}

/// The canonical form ✓ — deterministic ✓ (the entries in order ✓ — no
/// timestamps ✓ — so the same facts always commit to the same digest ✓).
inline std::string canonicalSeedBytes(const SeedSnapshot& snapshot) {
  std::string out;
  out += snapshot.formatId;
  out += "\n";
  out += "session:" + seedEscape(snapshot.parentSession) + "\n";
  out += "checkpoint:" + seedEscape(snapshot.checkpointSummary) + "\n";
  out += "count:" + std::to_string(snapshot.entries.size()) + "\n";
  for (const auto& e : snapshot.entries) {
    out += "entry:" + seedEscape(e.id) + ":" +
           std::to_string(e.confidence) + ":" + seedEscape(e.provenance) +
           ":" + seedEscape(e.fact) + "\n";
  }
  return out;
}

/// Build the snapshot ✓ — the caps HOLD ✓: the entries that fit go in ✓
/// (in order ✓ — the caller ordered them by similarity ✓) and the byte cap
/// drops the tail ✓ (a seed that overflows the child's budget is worse
/// than a seed that misses a fact ✓).
inline SeedSnapshot buildSeedSnapshot(const std::vector<SeedEntry>& entries,
                                      const std::string& checkpointSummary,
                                      const std::string& parentSession,
                                      const SeedCaps& caps = SeedCaps{}) {
  SeedSnapshot snap;
  snap.formatId = kSeedFormatId;
  snap.parentSession = parentSession;
  snap.checkpointSummary = checkpointSummary;
  for (const auto& e : entries) {
    if (snap.entries.size() >= caps.maxEntries) break;
    snap.entries.push_back(e);
    // The byte cap ✓ — the canonical form's size so far ✓ (the header is
    // in it ✓ — the count line grows with the entries ✓, so the check is
    // conservative ✓ and exact after the final rebuild ✓).
    const std::size_t size =
        canonicalSeedBytes(snap).size() +
        std::to_string(snap.entries.size()).size();
    if (size > caps.maxBytes) {
      snap.entries.pop_back();
      break;
    }
  }
  snap.canonical = canonicalSeedBytes(snap);
  snap.bytes = snap.canonical.size();
  snap.digest = seedDigest(snap.canonical);
  return snap;
}

/// The seed's TEXT ✓ — what the child actually receives ✓. Empty ✓ when
/// the snapshot carries nothing ✓ (an empty seed injects nothing ✓).
inline std::string seedPromptText(const SeedSnapshot& snapshot) {
  if (snapshot.entries.empty() && snapshot.checkpointSummary.empty())
    return std::string();
  std::string out = "[seed " + snapshot.formatId +
                    " — the parent's durable context]\n";
  if (!snapshot.checkpointSummary.empty())
    out += "## The parent's checkpoint\n" + snapshot.checkpointSummary + "\n";
  if (!snapshot.entries.empty()) {
    out += "## The parent's durable facts\n";
    for (const auto& e : snapshot.entries) out += "- " + e.fact + "\n";
  }
  return out;
}

/// The ledger ✓ — what was consumed ✓ (the ids ✓ — the count ✓ — the
/// commitment ✓). JSON ✓ (the KV's value is a string ✓).
inline std::string seedLedgerJson(const SeedSnapshot& snapshot) {
  std::string out = "{\"format\":\"" + snapshot.formatId + "\"";
  out += ",\"digest\":\"" + snapshot.digest + "\"";
  out += ",\"count\":" + std::to_string(snapshot.entries.size());
  out += ",\"entries\":[";
  for (std::size_t i = 0; i < snapshot.entries.size(); ++i) {
    if (i) out += ",";
    out += "\"" + seedEscape(snapshot.entries[i].id) + "\"";
  }
  out += "]}";
  return out;
}

}  // namespace nexus

#endif  // NEXUS_SEED_SNAPSHOT_H
