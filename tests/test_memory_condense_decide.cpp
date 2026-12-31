// THE DETERMINISTIC CONDENSE DECIDER — the pure pins (the memory_sketch.h
// pattern ✓): fixture heads → expected actions; no DB, no network, no
// thread, no context_manager.h in the TU ✓. WHAT THIS PINS:
//   1. DELETE-ONLY ✓ — every emitted action is kind=="delete" ✓; no add
//      and no update ever ✓; no action names a record that is not a head ✓.
//   2. MERGE ✓ — a pair at or above kCondenseMergeThreshold (sim 0.7510 ✓
//      fixture, disjoint topics ✓) emits exactly ONE delete of the OLDER
//      head ✓; the tie-breaks (createdAt, then id) decide equal-`updatedAt`
//      pairs ✓.
//   3. SUPERSEDE ✓ — heads whose condenseTopic collides (sim below the
//      threshold ✓ — merge does not fire) keep the NEWEST ✓; a three-head
//      group deletes the two older ones ✓.
//   4. A pair firing BOTH rules emits ONE delete ✓.
//   5. DISJOINT heads (low sim, different topics) emit ZERO actions ✓; an
//      empty input emits ZERO ✓.
#include "../src/core/memory_condense_decide.h"

#include <cstdio>
#include <set>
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

/// A candidate ✓ — the sketch the STORE would have computed ✓ (the same
/// shape ✓ — sketchVector over the fact at the store's entry count ✓).
static nexus::CondenseCandidate cand(const std::string& id,
                                     const std::string& fact,
                                     long long updatedAt,
                                     long long createdAt = 0) {
  nexus::CondenseCandidate c;
  c.id = id;
  c.fact = fact;
  c.sketch = nexus::sketchVector(fact, 64);
  c.updatedAt = updatedAt;
  c.createdAt = createdAt != 0 ? createdAt : updatedAt;
  return c;
}

/// The fixture facts ✓ — the similarities are the sketch module's own ✓
/// (verified against sketchSimilarity ✓): the merge pair scores 0.7510
/// (at or above the 0.72 threshold ✓) with DISJOINT topics ✓; the
/// supersede pair scores 0.4129 (below it ✓) with a COLLIDING topic ✓.
static const char* kMergeA = "artifacts cache in the northern depot nightly";
static const char* kMergeB = "artifacts cache in the southern depot nightly";
static const char* kSuperA =
    "the merge freeze rule is absolute until the migration lands";
static const char* kSuperB =
    "the merge freeze rule now expires on the next release";

/// Every action is a delete naming an input head ✓.
static void checkDeleteOnly(const std::vector<nexus::CondenseAction>& actions,
                            const std::vector<nexus::CondenseCandidate>& heads) {
  std::set<std::string> ids;
  for (const auto& h : heads) ids.insert(h.id);
  for (const auto& a : actions) {
    CHECK(a.kind == "delete");
    CHECK(ids.count(a.id) == 1);
  }
}

int main() {
  // 1. MERGE ✓ — the older head is the one deleted ✓.
  {
    const std::vector<nexus::CondenseCandidate> heads = {
        cand("new", kMergeA, 2000), cand("old", kMergeB, 1000)};
    const auto actions = nexus::decideCondense(heads);
    CHECK(actions.size() == 1);
    if (actions.size() == 1) {
      CHECK(actions[0].kind == "delete");
      CHECK(actions[0].id == "old");
    }
    checkDeleteOnly(actions, heads);
  }
  // 1b. The pair order does not matter ✓ (the older wins regardless ✓).
  {
    const std::vector<nexus::CondenseCandidate> heads = {
        cand("old", kMergeB, 1000), cand("new", kMergeA, 2000)};
    const auto actions = nexus::decideCondense(heads);
    CHECK(actions.size() == 1);
    if (actions.size() == 1) CHECK(actions[0].id == "old");
  }
  // 2. THE TIE-BREAKS ✓ — equal updatedAt → createdAt decides ✓; equal
  //    both → the id order decides ✓ (the order is total ✓).
  {
    const std::vector<nexus::CondenseCandidate> heads = {
        cand("a", kMergeA, 1000, 2000), cand("b", kMergeB, 1000, 1500)};
    const auto actions = nexus::decideCondense(heads);
    CHECK(actions.size() == 1);
    if (actions.size() == 1) CHECK(actions[0].id == "b");  // the older createdAt ✓
  }
  {
    const std::vector<nexus::CondenseCandidate> heads = {
        cand("zz", kMergeA, 1000, 1000), cand("aa", kMergeB, 1000, 1000)};
    const auto actions = nexus::decideCondense(heads);
    CHECK(actions.size() == 1);
    if (actions.size() == 1) CHECK(actions[0].id == "aa");  // the lower id ✓
  }
  // 3. SUPERSEDE ✓ — the topic collides, the similarity does not reach the
  //    threshold ✓: the older head is deleted, the newest stands ✓.
  {
    const std::vector<nexus::CondenseCandidate> heads = {
        cand("old", kSuperA, 1000), cand("new", kSuperB, 2000)};
    const auto actions = nexus::decideCondense(heads);
    CHECK(actions.size() == 1);
    if (actions.size() == 1) {
      CHECK(actions[0].kind == "delete");
      CHECK(actions[0].id == "old");
    }
    checkDeleteOnly(actions, heads);
  }
  // 3b. A THREE-HEAD topic group ✓ — the newest stands, the two older go ✓.
  {
    const char* superC =
        "the merge freeze rule was lifted after the migration landed";
    const std::vector<nexus::CondenseCandidate> heads = {
        cand("oldest", kSuperA, 1000), cand("middle", superC, 2000),
        cand("newest", kSuperB, 3000)};
    const auto actions = nexus::decideCondense(heads);
    CHECK(actions.size() == 2);
    std::set<std::string> deleted;
    for (const auto& a : actions) deleted.insert(a.id);
    CHECK(deleted.count("oldest") == 1);
    CHECK(deleted.count("middle") == 1);
    CHECK(deleted.count("newest") == 0);
    checkDeleteOnly(actions, heads);
  }
  // 4. BOTH RULES ✓ — a pair over the threshold WITH a colliding topic
  //    (sim 0.9703 ✓) emits ONE delete ✓ (the same head, once ✓).
  {
    const std::vector<nexus::CondenseCandidate> heads = {
        cand("old", kMergeA, 1000),
        cand("new", "artifacts cache in the northern depot nightly runs",
             2000)};
    const auto actions = nexus::decideCondense(heads);
    CHECK(actions.size() == 1);
    if (actions.size() == 1) CHECK(actions[0].id == "old");
    checkDeleteOnly(actions, heads);
  }
  // 5. DISJOINT heads ✓ — low similarity, different topics → ZERO ✓.
  {
    const std::vector<nexus::CondenseCandidate> heads = {
        cand("a", kMergeA, 1000), cand("b", kSuperB, 2000)};
    CHECK(nexus::decideCondense(heads).empty());
  }
  // 5b. A single head → ZERO ✓; an empty input → ZERO ✓.
  {
    const std::vector<nexus::CondenseCandidate> one = {
        cand("a", kMergeA, 1000)};
    CHECK(nexus::decideCondense(one).empty());
    CHECK(nexus::decideCondense({}).empty());
  }
  // 6. THE TOPIC CANONICALIZATION ✓ — the extractor's structured templates
  //    share their leading words ✓; two different commands/paths do not
  //    collide on the template ✓, and the same subject does ✓.
  {
    CHECK(nexus::condenseTopic("ran the command: cmake --build build") !=
          nexus::condenseTopic("ran the command: ctest --test-dir build"));
    CHECK(nexus::condenseTopic("read the file: src/agent.cpp") ==
          nexus::condenseTopic("wrote the file: src/agent.cpp"));
    CHECK(nexus::condenseTopic("the").empty());  // one content token → "" ✓
    CHECK(nexus::condenseTopic("").empty());
  }

  if (failures == 0) std::printf("memory_condense_decide: all passed\n");
  return failures == 0 ? 0 : 1;
}
