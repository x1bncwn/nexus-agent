// The LSH sketch — a memory record's INDEX (the 2026-11-16 memory system
// redesign, phase 4, task 1; the spec §4a ✓).
//
// THE PAYLOAD vs THE INDEX SPLIT ✓: the LLM summary is the PAYLOAD ✓; the
// sketch is the INDEX ✓. Retrieval is an INDEXED LOOKUP ✓, never a scan ✓.
//
// The sketch: a FIXED-SIZE weighted token-hash vector per record ✓ —
// CRC32 over the record's tokens ✓, weighted by the token's salience ✓,
// sorted and deduped ✓ (Ghidra's compressed form ✓ —
// `Framework/Generic/.../lsh/vector/LSHCosineVector.java:87-108` ✓).
// The bands: k×L buckets over a signed-random-projection hash ✓ (Ghidra ✓
// — `Partition.java:63-85` ✓) with a DETERMINISTIC, hard-coded seed ✓
// (Ghidra's `new Random(23)` ✓ — `LSHMultiHash.java:32-45` ✓). A banded
// lookup retrieves candidates by BUCKET ✓, never by scanning the store ✓
// (`LSHMultiHash.java:109-131` ✓).
//
// WHY IT IS HERE (the spec ✓): the injected records live in the SYSTEM
// PROMPT ✓ — outside the compacted span ✓ — so an unbounded memory block is
// a hole no compaction can close ✓. The sketch is what makes the injection
// bounded AND relevant ✓: a similarity-selected set under a token budget ✓,
// and a store that MERGES instead of growing ✓.
//
// Thread safety: pure functions over their arguments ✓ (no state, no
// globals ✓) — the store's writes are the DB's concurrency boundary ✓
// (WAL + busy_timeout ✓).
#ifndef NEXUS_MEMORY_SKETCH_H
#define NEXUS_MEMORY_SKETCH_H

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nexus {

/// The band's deterministic seed (Ghidra's `new Random(23)` ✓ — hard-coded
/// ✓ so the same record always lands in the same buckets ✓).
inline constexpr std::uint64_t kSketchSeed = 23;

/// The salience cap (a long token is more specific ✓ — but the weight must
/// stay bounded ✓ so one huge token cannot dominate the vector ✓).
inline constexpr std::uint32_t kSketchMaxTokenWeight = 16;

/// CRC32 (the IEEE polynomial ✓ — the reflected 0xEDB88320 ✓). The known
/// vector: crc32("123456789") == 0xCBF43926 ✓.
inline std::uint32_t crc32(const std::string& s) {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (unsigned char c : s) {
    crc ^= c;
    for (int k = 0; k < 8; ++k)
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xFFFFFFFFu;
}

/// One weighted hash entry (the compressed form ✓).
struct SketchEntry {
  std::uint32_t hash = 0;
  std::uint32_t weight = 0;
  bool operator==(const SketchEntry& o) const {
    return hash == o.hash && weight == o.weight;
  }
  bool operator<(const SketchEntry& o) const { return hash < o.hash; }
};

/// The tokens ✓ — the alphanumeric runs ✓, lowercased ✓ (the case must
/// not change the sketch ✓).
inline std::vector<std::string> sketchTokens(const std::string& text) {
  std::vector<std::string> out;
  std::string cur;
  for (char ch : text) {
    const unsigned char c = (unsigned char)ch;
    if (std::isalnum(c) || c == '_') {
      cur.push_back((char)std::tolower(c));
    } else if (!cur.empty()) {
      out.push_back(cur);
      cur.clear();
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

/// The FIXED-SIZE weighted vector ✓ — the same hash's weights are SUMMED ✓
/// (the dedup ✓), the entries are sorted by hash ✓, and the most salient
/// `maxEntries` are kept ✓ (the fixed size ✓ — the storage cost per record
/// does not grow with the record ✓).
inline std::vector<SketchEntry> sketchVector(const std::string& text,
                                             std::size_t maxEntries) {
  std::unordered_map<std::uint32_t, std::uint32_t> weights;
  for (const auto& tok : sketchTokens(text)) {
    if (tok.size() < 2) continue;  // a one-letter token carries no signal ✓
    const std::uint32_t w = (std::uint32_t)std::min<std::size_t>(
        tok.size(), kSketchMaxTokenWeight);
    weights[crc32(tok)] += w;
  }
  std::vector<SketchEntry> entries;
  entries.reserve(weights.size());
  for (const auto& kv : weights) entries.push_back({kv.first, kv.second});
  // The most salient first ✓ (the weight ✓, the hash as the tie-break ✓ —
  // the determinism ✓), then SORTED BY HASH ✓ (the compressed form ✓).
  std::sort(entries.begin(), entries.end(),
            [](const SketchEntry& a, const SketchEntry& b) {
              if (a.weight != b.weight) return a.weight > b.weight;
              return a.hash < b.hash;
            });
  if (entries.size() > maxEntries) entries.resize(maxEntries);
  std::sort(entries.begin(), entries.end());
  return entries;
}

/// The deterministic PRNG (splitmix64 ✓) — the projection's signs ✓.
inline std::uint64_t sketchMix(std::uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

/// The sign of a TOKEN HASH under a projection ✓.
///
/// The sign depends on the HASH ✓ — NOT on the vector's position ✓ — so
/// the same token carries the same sign in every projection ✓ and in every
/// record ✓. That is what makes the projection a projection over the SET
/// ✓ (a position-dependent sign would break the similarity property ✓:
/// two near-duplicate vectors would disagree on every band whose window
/// shifted ✓).
inline bool sketchSign(std::uint32_t hash, int projection) {
  const std::uint64_t mixed =
      sketchMix((std::uint64_t)hash * 0x9E3779B97F4A7C15ull +
                (std::uint64_t)projection + kSketchSeed);
  return (mixed & 1ull) != 0;
}

/// THE PROJECTION ✓ — the signed-random-projection hash over the weighted
/// vector ✓ (Ghidra's Partition ✓ — `Partition.java:63-85` ✓): the
/// weighted sum of the entries' signed weights ✓, and the projection's BIT
/// is that sum's sign ✓.
///
/// Two similar vectors agree on a projection's bit with probability ≈ their
/// cosine similarity ✓ — the property the banding turns into a bucket
/// collision ✓.
inline bool sketchProjectionBit(const std::vector<SketchEntry>& v,
                                int projection) {
  long long acc = 0;
  for (const auto& e : v) {
    const bool positive = sketchSign(e.hash, projection);
    acc += positive ? (long long)e.weight : -(long long)e.weight;
  }
  return acc >= 0;  // the sign ✓ (acc == 0 → true ✓ — deterministic ✓)
}

/// ONE band's bucket ✓ — the band's projection bits packed ✓ (k×L ✓ — the
/// caller picks the shape ✓). The key is the band's bit pattern ✓ — two
/// records share a bucket iff they agree on that band's projections ✓.
inline std::uint64_t bandBucket(const std::vector<SketchEntry>& v, int band,
                                int rows) {
  std::uint64_t key = 0;
  for (int i = 0; i < rows && i < 64; ++i) {
    if (sketchProjectionBit(v, band * rows + i)) key |= (1ull << i);
  }
  return key;
}

/// The k band buckets ✓ — (band, bucket) ✓ — the index rows ✓.
inline std::vector<std::pair<int, std::uint64_t>> bandBuckets(
    const std::vector<SketchEntry>& v, int k, int rows) {
  std::vector<std::pair<int, std::uint64_t>> out;
  out.reserve((std::size_t)std::max(0, k));
  for (int band = 0; band < k; ++band)
    out.emplace_back(band, bandBucket(v, band, rows));
  return out;
}

/// The sketch's WIRE FORM ✓ — the entries as (hash, weight) pairs ✓.
///
/// The stored column ✓ (the spec §4a ✓: "the sketch column lives on the
/// record itself" ✓). A record's payload is FROZEN ✓, so the stored
/// sketch can never drift from the fact ✓.
inline std::string encodeSketch(const std::vector<SketchEntry>& v) {
  std::string out;
  out.reserve(v.size() * 8);
  for (const auto& e : v) {
    out.append(reinterpret_cast<const char*>(&e.hash), 4);
    out.append(reinterpret_cast<const char*>(&e.weight), 4);
  }
  return out;
}

/// The stored sketch's entries ✓ (a malformed blob yields an empty vector
/// ✓ — a corrupt row must not crash the injection ✓).
inline std::vector<SketchEntry> decodeSketch(const std::string& blob) {
  std::vector<SketchEntry> out;
  if (blob.size() % 8 != 0) return out;
  out.reserve(blob.size() / 8);
  for (std::size_t i = 0; i + 8 <= blob.size(); i += 8) {
    SketchEntry e;
    std::memcpy(&e.hash, blob.data() + i, 4);
    std::memcpy(&e.weight, blob.data() + i + 4, 4);
    out.push_back(e);
  }
  return out;
}

/// The COSINE similarity over the weighted vectors ✓ — the shared hashes'
/// weights count once ✓, and an empty vector scores 0 ✓ (an empty record
/// is never similar to anything ✓ — the no-false-collapse ✓).
inline double sketchSimilarity(const std::vector<SketchEntry>& a,
                               const std::vector<SketchEntry>& b) {
  if (a.empty() || b.empty()) return 0.0;
  double dot = 0.0, na = 0.0, nb = 0.0;
  for (const auto& e : a) na += (double)e.weight * (double)e.weight;
  for (const auto& e : b) nb += (double)e.weight * (double)e.weight;
  std::size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    if (a[i].hash == b[j].hash) {
      dot += (double)a[i].weight * (double)b[j].weight;
      ++i;
      ++j;
    } else if (a[i].hash < b[j].hash) {
      ++i;
    } else {
      ++j;
    }
  }
  if (na <= 0.0 || nb <= 0.0) return 0.0;
  return dot / (std::sqrt(na) * std::sqrt(nb));
}

}  // namespace nexus

#endif  // NEXUS_MEMORY_SKETCH_H
