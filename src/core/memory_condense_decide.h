#ifndef NEXUS_MEMORY_CONDENSE_DECIDE_H
#define NEXUS_MEMORY_CONDENSE_DECIDE_H

/** @file memory_condense_decide.h
 *  @brief The DETERMINISTIC CONDENSE DECIDER — delete-only consolidation.
 *
 *  decideCondense takes the store's chain heads (the caller maps each
 *  MemoryRecord to a CondenseCandidate — the LOCAL VIEW keeps this seam
 *  header-only and free of context_manager.h/sqlite) and emits DELETE
 *  actions under two rules:
 *
 *   - MERGE: a pair whose sketch similarity is at or above
 *     kCondenseMergeThreshold — LOWER than the write-time chain's 0.75,
 *     the band write-time chaining misses — deletes the OLDER record
 *     (the newer already exists; there is nothing to add).
 *   - SUPERSEDE: heads whose canonicalized topic (condenseTopic) collides
 *     delete the older ones — the newest of each topic group stands.
 *
 *  The decider AUTHORS NOTHING: no add, no update — every emitted action
 *  is kind=="delete" and names an input head. The apply-time guards
 *  (unknown-id drop, >50%-destructive whole-pass reject, backup veto)
 *  remain the safety net; deterministic code deletes nothing on its own
 *  judgment.
 *
 *  PURE — header-only, no DB, no network, no thread (the memory_sketch.h
 *  pattern). Unit-tested by tests/test_memory_condense_decide.cpp.
 */

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/memory_condense.h"  // CondenseAction ✓
#include "core/memory_sketch.h"    // SketchEntry ✓, sketchSimilarity ✓, sketchTokens ✓

namespace nexus {

/// The decider's input view — one chain head (the caller maps
/// MemoryRecord → CondenseCandidate; the view keeps the seam free of
/// context_manager.h ✓).
struct CondenseCandidate {
  std::string id;          ///< the record's content-addressed id ✓
  std::string fact;        ///< the fact text ✓
  std::vector<nexus::SketchEntry> sketch;  ///< the stored sketch ✓
  long long updatedAt = 0; ///< epoch ms ✓
  long long createdAt = 0; ///< epoch ms ✓
};

/// The merge threshold ✓ — a pair AT or above it merges (the older is
/// deleted ✓); below it both records stand ✓. LOWER than the write-time
/// chain's 0.75: the band in between is condense's ground ✓.
inline constexpr double kCondenseMergeThreshold = 0.72;

/// The topic's leading subject ✓ — the fact's first content tokens
/// (stopwords stripped, lowercased ✓ — the sketch tokenization ✓). The
/// supersede rule's collision key ✓. Fewer than TWO content tokens → ""
/// (an empty topic NEVER collides ✓). The extractor's structured fact
/// templates share their leading words ("ran the command:", "read the
/// file:") — those words are stopwords here ✓, so two different commands
/// or paths do not collide on the template ✓.
inline std::string condenseTopic(const std::string& fact) {
  static const std::vector<std::string> kStop = {
      "the", "a",   "an",  "is",    "was",  "were",  "be",   "been",
      "being", "to", "of", "in",    "on",   "at",    "for",  "and",
      "or",  "but", "if",  "then",  "than", "that",  "this", "these",
      "those", "it", "its", "with", "from", "by",    "as",   "into",
      "onto", "has", "have", "had", "do",   "does",  "did",  "will",
      "would", "can", "could", "should", "must", "may", "might", "not",
      "no",  "yes", "all", "any",  "some", "we",   "you",   "they",
      "i",   "he",  "she", "ran",  "run",  "command", "cmd", "file",
      "files", "read", "wrote", "write", "edited", "edit", "searched",
      "matching", "pattern", "path", "project", "there", "their",
      "them", "his", "her", "our", "us", "me", "my", "up", "down",
      "out", "off", "over", "under"};
  const auto tokens = sketchTokens(fact);
  std::vector<std::string> content;
  for (const auto& t : tokens) {
    if (std::find(kStop.begin(), kStop.end(), t) != kStop.end()) continue;
    content.push_back(t);
    if (content.size() >= 3) break;
  }
  if (content.size() < 2) return std::string();
  std::string topic = content[0];
  for (std::size_t i = 1; i < content.size(); ++i) topic += " " + content[i];
  return topic;
}

/// Is `a` older than `b` ✓? updatedAt first ✓, createdAt as the tie-break
/// ✓, the content-addressed id last ✓ (the order is total and
/// deterministic ✓).
inline bool condenseIsOlder(const CondenseCandidate& a,
                            const CondenseCandidate& b) {
  if (a.updatedAt != b.updatedAt) return a.updatedAt < b.updatedAt;
  if (a.createdAt != b.createdAt) return a.createdAt < b.createdAt;
  return a.id < b.id;
}

/// THE DECIDER ✓ — the heads in, the delete-only actions out ✓ (in head
/// order ✓ — deterministic ✓). MERGE pairs over the threshold delete the
/// older ✓; SUPERSEDE topic groups keep the newest ✓; everything else is
/// untouched ✓. Every action names an input head ✓ and is kind=="delete"
/// ✓ — the decider never adds, never updates ✓.
inline std::vector<CondenseAction> decideCondense(
    const std::vector<CondenseCandidate>& heads) {
  std::vector<bool> mergeDoomed(heads.size(), false);
  std::vector<bool> supersedeDoomed(heads.size(), false);
  // MERGE ✓ — every pair over the threshold; the older side goes ✓.
  for (std::size_t i = 0; i < heads.size(); ++i) {
    for (std::size_t j = i + 1; j < heads.size(); ++j) {
      if (nexus::sketchSimilarity(heads[i].sketch, heads[j].sketch) <
          kCondenseMergeThreshold)
        continue;
      mergeDoomed[condenseIsOlder(heads[j], heads[i]) ? j : i] = true;
    }
  }
  // SUPERSEDE ✓ — topic collisions: the newest of each group stands ✓.
  std::unordered_map<std::string, std::vector<std::size_t>> byTopic;
  for (std::size_t i = 0; i < heads.size(); ++i) {
    const std::string topic = condenseTopic(heads[i].fact);
    if (!topic.empty()) byTopic[topic].push_back(i);
  }
  for (const auto& kv : byTopic) {
    if (kv.second.size() < 2) continue;
    std::size_t newest = kv.second[0];
    for (std::size_t idx : kv.second)
      if (condenseIsOlder(heads[newest], heads[idx])) newest = idx;
    for (std::size_t idx : kv.second)
      if (idx != newest) supersedeDoomed[idx] = true;
  }
  std::vector<CondenseAction> actions;
  for (std::size_t i = 0; i < heads.size(); ++i) {
    if (!mergeDoomed[i] && !supersedeDoomed[i]) continue;
    CondenseAction a;
    a.kind = "delete";
    a.id = heads[i].id;
    if (mergeDoomed[i] && supersedeDoomed[i])
      a.reason = "merge + supersede";
    else if (mergeDoomed[i])
      a.reason = "merge: near-duplicate of a newer head";
    else
      a.reason = "supersede: topic collision, the newer record stands";
    actions.push_back(std::move(a));
  }
  return actions;
}

}  // namespace nexus

#endif  // NEXUS_MEMORY_CONDENSE_DECIDE_H
