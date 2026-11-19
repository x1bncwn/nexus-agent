// The LSH sketch — the memory record's INDEX (the 2026-11-16 memory
// system redesign, phase 4, task 1).
//
// The sketch is a FIXED-SIZE weighted token-hash vector per record ✓
// (Ghidra's compressed form ✓ — `LSHCosineVector.java:87-108` ✓), and
// the bands are k×L buckets over a signed-random-projection hash ✓
// (`Partition.java:63-85` ✓) with a DETERMINISTIC seed ✓
// (`LSHMultiHash.java:32-45` ✓ — `new Random(23)` ✓).
//
// The properties this pins (the spec §4a ✓):
//   - the sketch's size is BOUNDED ✓ (whatever the record's length ✓),
//   - the same text always yields the SAME sketch ✓ (the determinism ✓ —
//     a drifting sketch would miss the near-duplicate ✓),
//   - near-duplicate texts score a HIGH similarity ✓,
//   - DISJOINT texts score NO similarity ✓ (the no-false-collapse ✓ —
//     two unrelated records must never merge ✓),
//   - the band buckets are stable ✓ and bounded ✓.
//
// Pure logic: no DB, no network, no UI.
#include "../src/core/memory_sketch.h"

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

  // 1. THE SIZE IS BOUNDED ✓ — a 50 KB record and a 10-byte record both
  //    produce the same fixed-size vector ✓.
  const std::string big(50000, 'a');
  std::string word = "the quick brown fox jumps over the lazy dog ";
  for (int i = 0; i < 500; ++i) word += "more words to tokenize here ";
  const auto smallSketch = sketchVector(word, 64);
  const auto bigSketch = sketchVector(big, 64);
  CHECK(smallSketch.size() <= 64);
  CHECK(bigSketch.size() <= 64);

  // 2. THE DETERMINISM ✓ — the same text → the same sketch ✓ (the band
  //    buckets are derived from it ✓).
  CHECK(sketchVector(word, 64) == smallSketch);
  const auto buckets = bandBuckets(smallSketch, 4, 8);
  CHECK(buckets.size() == 4);            // k bands ✓
  CHECK(bandBuckets(smallSketch, 4, 8) == buckets);

  // 3. NEAR-DUPLICATES SCORE HIGH ✓ — the same fact with a different
  //    wording shares its salient tokens ✓.
  {
    const auto a = sketchVector(
        "the deploy script lives in scripts/loadtest/deploy.sh", 64);
    const auto b = sketchVector(
        "the deploy script lives in scripts/loadtest/deploy.sh (updated)", 64);
    const double sim = sketchSimilarity(a, b);
    CHECK(sim > 0.5);
    CHECK(sim <= 1.0);
  }

  // 4. DISJOINT TEXTS SCORE NOTHING ✓ — the no-false-collapse property ✓.
  {
    const auto a = sketchVector("the deploy script lives in deploy.sh", 64);
    const auto b = sketchVector("the user prefers dark mode in the editor", 64);
    const double sim = sketchSimilarity(a, b);
    CHECK(sim < 0.2);
    // And they land in DIFFERENT buckets ✓ (the banded lookup separates
    // them ✓ — the merge probe must not offer them as candidates ✓).
    const auto ba = bandBuckets(a, 4, 8);
    const auto bb = bandBuckets(b, 4, 8);
    bool shared = false;
    for (std::size_t i = 0; i < ba.size() && i < bb.size(); ++i)
      if (ba[i].second == bb[i].second) shared = true;
    CHECK(!shared);
  }

  // 5. AN EMPTY TEXT ✓ — the sketch is empty ✓ and the similarity is 0 ✓.
  {
    const auto empty = sketchVector("", 64);
    CHECK(empty.empty());
    CHECK(sketchSimilarity(empty, empty) == 0.0);
    CHECK(bandBuckets(empty, 4, 8).size() == 4);   // the bands still exist ✓
  }

  // 6. THE CRC32 ✓ — the known vector ✓ (the hash must not drift ✓).
  CHECK(crc32("") == 0u);
  CHECK(crc32("123456789") == 0xCBF43926u);

  // 7. THE RECALL ✓ — a near-duplicate must SHARE A BAND with its base ✓
  //    (the merge depends on it ✓ — a missed band means a missed merge ✓
  //    and a duplicate record ✓). The projection's sign depends on the
  //    TOKEN HASH ✓, not on the vector's position ✓ — so a reworded fact
  //    still agrees on a band ✓ (a position-dependent sign would shift the
  //    window and miss ✓).
  {
    const std::string base =
        "the deploy script lives in scripts/loadtest/deploy.sh";
    const auto baseBuckets = bandBuckets(sketchVector(base, 64), 8, 4);
    const std::vector<std::string> variants = {
        "the deploy script lives in scripts/loadtest/deploy.sh (updated)",
        "the deploy script lives in scripts/loadtest/deploy.sh, and it works",
        "the deploy script lives in scripts/loadtest/deploy.sh - fixed today",
        "the deploy script lives in scripts/loadtest/deploy.sh now handles "
        "the timeout",
        "THE deploy script lives in scripts/loadtest/deploy.sh",
    };
    for (const auto& v : variants) {
      const auto vb = bandBuckets(sketchVector(v, 64), 8, 4);
      bool shared = false;
      for (std::size_t i = 0; i < baseBuckets.size() && i < vb.size(); ++i)
        if (baseBuckets[i].second == vb[i].second) shared = true;
      CHECK(shared);  // the merge's recall ✓
    }
  }

  if (failures == 0) std::printf("memory_sketch: all passed\n");
  return failures == 0 ? 0 : 1;
}
