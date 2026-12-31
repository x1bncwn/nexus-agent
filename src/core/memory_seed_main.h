#ifndef NEXUS_MEMORY_SEED_MAIN_H
#define NEXUS_MEMORY_SEED_MAIN_H

/** @file memory_seed_main.h
 *  @brief The MAIN-AGENT seed section — the marked, strippable block that
 *         carries the established-head set in the system prompt.
 *
 *  The main seed is the REA seed (seed_snapshot.h ✓) composed from the
 *  store's ESTABLISHED HEADS ✓ — query-INDEPENDENT ✓ (ContextManager
 *  ::selectEstablishedHeads ✓: chain heads ranked by confidence × recency,
 *  capped by kMainSeedTokenBudget ✓). It carries FACT ENTRIES ONLY ✓ —
 *  the checkpoint parameter is empty ✓ (the resumed surface already ships
 *  the compaction checkpoint ✓; a second copy would duplicate it in every
 *  request ✓, and a fresh session never has one ✓).
 *
 *  The section rides the system prompt between two marker lines ✓. The
 *  CHILD DISPATCH PATH STRIPS it ✓ (stripMainSeedSection ✓): children are
 *  dispatched with the parent's composed system prompt, so without the
 *  strip every child would ship the parent's start-time seed PLUS its own
 *  task-selected seed ✓. With the strip, the child's system prompt is
 *  exactly the parent's prompt without the section ✓ (the child's own
 *  seed handoff is untouched ✓).
 *
 *  An EMPTY established-head set yields NO section ✓ (mainSeedSection
 *  returns "" ✓ — never an empty or garbage block ✓).
 *
 *  PURE — header-only ✓ (the memory_sketch.h pattern). Unit-tested by
 *  tests/test_memory_seed_main.cpp ✓.
 */

#include <cstddef>
#include <string>

#include "core/seed_snapshot.h"  // SeedSnapshot ✓, seedPromptText ✓

namespace nexus {

/// The main seed's token budget ✓ — the established-facts cap ✓ (the
/// subagent's seed budget is 1024 ✓; the main set runs against
/// kMemoryInjectionTokenBudget ✓).
inline constexpr long long kMainSeedTokenBudget = 4096;

/// The section's marker lines ✓ — THE STRIP KEYS ON THEM ✓ (unique strings
/// ✓; the composition places the section between them ✓).
inline constexpr const char* kMainSeedBeginMarker =
    "--- BEGIN nexus-main-seed ---";
inline constexpr const char* kMainSeedEndMarker = "--- END nexus-main-seed ---";

/// The marked section ✓ — "" when the snapshot carries nothing ✓ (an empty
/// store omits the section entirely ✓).
inline std::string mainSeedSection(const SeedSnapshot& snapshot) {
  const std::string text = seedPromptText(snapshot);
  if (text.empty()) return std::string();
  return std::string(kMainSeedBeginMarker) + "\n" + text +
         std::string(kMainSeedEndMarker) + "\n";
}

/// THE STRIP ✓ — removes the marked section AND the two newlines the
/// composition places before it ✓, so strip(base + "\n\n" + section) ==
/// base byte for byte ✓. A prompt without the section is returned
/// unchanged ✓; a torn section (begin without end) is left alone ✓.
inline std::string stripMainSeedSection(const std::string& prompt) {
  const std::string begin(kMainSeedBeginMarker);
  const std::string end(kMainSeedEndMarker);
  const std::size_t at = prompt.find(begin);
  if (at == std::string::npos) return prompt;
  const std::size_t close = prompt.find(end, at);
  if (close == std::string::npos) return prompt;
  std::size_t stop = close + end.size();
  if (stop < prompt.size() && prompt[stop] == '\n') ++stop;
  std::size_t start = at;
  std::size_t removed = 0;
  while (start > 0 && removed < 2 && prompt[start - 1] == '\n') {
    --start;
    ++removed;
  }
  return prompt.substr(0, start) + prompt.substr(stop);
}

}  // namespace nexus

#endif  // NEXUS_MEMORY_SEED_MAIN_H
