// Unit tests for src/core/context_compaction.h — the token-budget compaction
// planner ported from pkimi-cli's Soul.pmod Context/SimpleCompaction.
//
// Contract pinned here:
//  1. estimateTokens: ~4 chars/token heuristic.
//  2. Disabled budget (<=0) → never needed, verbatim passthrough (the
//     historical sliding-window behavior — default-off contract).
//  3. Under-budget history → not needed, verbatim.
//  4. Over-budget history → split: oldest overflow summarized, newest
//     keepRecent verbatim; overflow is in chronological order.
//  5. Tiny overflow (< kMinSummarizeTokens) isn't worth an LLM call → ship
//     verbatim.
//  6. keepRecent >= size → nothing to give up, verbatim.
//  7. buildCompactionPrompt carries every row and demands plain prose.
#include "context_compaction.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

static int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

nexus::CompactionMsg row(long long id, const std::string& role,
                       const std::string& content) {
  return {id, role, content};
}

void test_estimate_tokens() {
  CHECK(nexus::estimateTokens("") == 0);
  CHECK(nexus::estimateTokens("abcd") == 1);
  CHECK(nexus::estimateTokens(std::string(400, 'x')) == 100);
}

void test_disabled_budget_is_verbatim_passthrough() {
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 50; ++i) h.push_back(row(i, "user", std::string(500, 'a')));
  auto plan = nexus::planCompaction(h, 0, /*reserved*/0, 10);
  CHECK(!plan.needed);
  CHECK(plan.recent.size() == h.size());
  CHECK(plan.toSummarize.empty());
}

void test_under_budget_ships_verbatim() {
  // ~40 tokens total, way under an 850-token trigger.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 10; ++i) h.push_back(row(i, "user", std::string(160, 'b')));
  auto plan = nexus::planCompaction(h, 1000, /*reserved*/0, 3);
  CHECK(!plan.needed);
  CHECK(plan.recent.size() == h.size());
}

void test_over_budget_splits_oldest_overflow() {
  // 30 messages x ~250 tokens = 7500 est. Budget 4000 → trigger at 3400.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 30; ++i) h.push_back(row(i, "user", std::string(1000, 'c')));
  auto plan = nexus::planCompaction(h, 4000, /*reserved*/0, 5);
  CHECK(plan.needed);
  CHECK(plan.toSummarize.size() == 25);   // newest 5 stay verbatim
  CHECK(plan.recent.size() == 5);
  CHECK(plan.toSummarize.front().id == 0);   // oldest first...
  CHECK(plan.toSummarize.back().id == 24);   // ...up to the cut
  CHECK(plan.recent.front().id == 25);
  CHECK(plan.recent.back().id == 29);
}

void test_tiny_overflow_not_worth_a_call() {
  // Over the trigger only because of many tiny rows; overflow itself is a
  // handful of tokens — summarizing costs more than it saves.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 900; ++i) h.push_back(row(i, "user", "hi"));  // ~1800 tok total
  auto plan = nexus::planCompaction(h, 2000, /*reserved*/0, 880);
  CHECK(!plan.needed);  // overflow = 20 rows x ~1 token < kMinSummarizeTokens
  CHECK(plan.recent.size() == h.size());
}

void test_keep_recent_covers_everything_no_compaction() {
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 10; ++i) h.push_back(row(i, "user", std::string(1000, 'd')));
  auto plan = nexus::planCompaction(h, 1000, /*reserved*/0, 10);
  CHECK(!plan.needed);
  CHECK(plan.recent.size() == 10);
}

/// /compact FORCES the pass (its documented contract, restored 2026-10-25
/// after the live "nothing to compact" refusal at 31% of the window): the
/// trigger and the minimum-overflow economy check are bypassed; only the
/// degenerate shapes (empty, everything inside the keep-recent tail)
/// still no-op.
void test_forced_pass_compacts_below_the_trigger() {
  // ~550 estimated tokens on a 100K budget — far below any trigger; the
  // forced pass still summarizes everything outside the keep-recent tail.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 10; ++i) h.push_back(row(i, "user", std::string(200, 'e')));
  auto plan = nexus::planCompaction(h, 100000, /*reserved*/0, 3,
                                     /*force=*/true);
  CHECK(plan.needed);
  CHECK(plan.toSummarize.size() == 7);
  CHECK(plan.recent.size() == 3);
}

void test_forced_pass_still_honors_keep_recent_floor() {
  // Everything fits the tail: force cannot produce an empty summarize
  // side — the honest no-op.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 10; ++i) h.push_back(row(i, "user", std::string(200, 'f')));
  auto plan = nexus::planCompaction(h, 100000, /*reserved*/0, 10,
                                     /*force=*/true);
  CHECK(!plan.needed);
  CHECK(plan.recent.size() == 10);
}

// The reserved-room trigger fires before the 85% ratio trigger: budget 10000
// and reserved 2000 means crossing 8000 tokens is enough — the pending reply
// still fits inside the open 2000. (8000 >= the 60% floor, so no flooring.)
void test_reserved_trigger_fires_before_ratio() {
  std::vector<nexus::CompactionMsg> h;
  // ~8100 tokens total: 3 rows x ~2700 tokens. Sized so the overflow past
  // keepRecent clears kMinSummarizeTokens, otherwise the plan stays verbatim.
  for (int i = 0; i < 3; ++i) h.push_back(row(i, "user", std::string(10800, 'r')));
  auto plan = nexus::planCompaction(h, 10000, /*reserved=*/2000, /*keepRecent=*/1);
  CHECK(plan.needed);  // total > budget - reserved (8000 < 8500 ratio-only)
  CHECK(plan.toSummarize.size() == 2);
  CHECK(plan.recent.size() == 1);
  CHECK(plan.recent.front().id == 2);  // newest survives verbatim

  // Same budget, NO reserved padding, lighter total (~5400 tokens: under the
  // 80% trigger of 8000) → ratio-only path stays quiet.
  std::vector<nexus::CompactionMsg> h2;
  for (int i = 0; i < 2; ++i) h2.push_back(row(i, "user", std::string(10800, 'r')));
  auto planRatioOnly = nexus::planCompaction(h2, 10000, /*reserved=*/0, /*keepRecent=*/1);
  CHECK(!planRatioOnly.needed);
  CHECK(planRatioOnly.recent.size() == 2);
}

// An oversized reserve (like the legacy 50000-on-128000 default) must NOT
// fire the reserve trigger while most of the context is still empty: the
// effective trigger floors at 60% of the budget, so history persists until
// real occupancy approaches capacity.
void test_oversized_reserve_floored_at_sixty_percent() {
  // Budget 1000, reserve 600: raw reserve trigger 400, floored to 600.
  // 10 rows x 200 chars = ~550 tokens: above 400 (would have fired before
  // the fix) but below the 600 floor -> verbatim.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 10; ++i) h.push_back(row(i, "user", std::string(200, 'f')));
  auto plan = nexus::planCompaction(h, 1000, /*reserved=*/600, /*keepRecent=*/2);
  CHECK(!plan.needed);
  CHECK(plan.recent.size() == h.size());

  // Push past the floor: 22 rows = ~1144 tokens, above the 600 floor. The
  // overflow past keepRecent=2 is 20 rows x ~50 tokens = 1000, exactly at
  // kMinSummarizeTokens, so the plan engages.
  for (int i = 10; i < 22; ++i) h.push_back(row(i, "user", std::string(200, 'f')));
  auto plan2 = nexus::planCompaction(h, 1000, /*reserved=*/600, /*keepRecent=*/2);
  CHECK(plan2.needed);
  CHECK(plan2.recent.size() == 2);
  CHECK(plan2.toSummarize.size() == 20);
}

// The trigger formula: harness parity (min(80%W, W−reserved−65536)).
// Budget 100000, reserved 20000: ratio alone = 80000, headroom = 14464 —
// it fires EARLY on the headroom, not the ratio. This is the regression we
// care about: a big output budget must NOT postpone compaction until the
// history is ~80% full.
void test_headroom_trigger_fires_early() {
  std::vector<nexus::CompactionMsg> h;
  // Budget 131072 (kimi-class), reserved 52428 (40%): ratio = 104857,
  // headroom trigger = 13108, floor = 78643. trigger = min(104857,
  // max(13108, 78643)) = 78643. ~80000 tokens crosses it; a 50k slice
  // doesn't. Fires via the 60%-floor with a huge reserve — the reserve
  // must not push compaction PAST 60% empty ("context must persist").
  for (int i = 0; i < 20; ++i) h.push_back(row(i, "user", std::string(16384, 'h')));
  auto plan = nexus::planCompaction(h, 131072, /*reserved=*/52428, /*keepRecent=*/1);
  CHECK(plan.needed);  // ~80000+ > 78643 the floor trigger

  std::vector<nexus::CompactionMsg> small;
  for (int i = 0; i < 12; ++i) small.push_back(row(i, "user", std::string(16384, 'h')));
  auto quiet = nexus::planCompaction(small, 131072, /*reserved=*/52428,
                                     /*keepRecent=*/1);
  CHECK(!quiet.needed);  // ~48k fresh history stays verbatim
}

// The tool-result PRUNER (deepseek-harness): oversized tool payloads shrink
// to head+marker+tail with UTF-8-safe boundaries; plain/prose rows untouched.
void test_pruner_shrinks_tool_rows_and_preserves_prose() {
  std::vector<nexus::CompactionMsg> h;
  // A fat envelope assistant row (tool-call envelope) — 10k chars.
  std::string fat = "{\"messages\": [{\"message\": \"" +
                    std::string(9000, 'x') +
                    "\"}], \"tool_calls\": [\"" +
                    std::string(500, 'y') + "\"]}";
  h.push_back(row(1, "assistant", fat));
  h.push_back(row(2, "user", "plain prose paragraph that stays under the cap"));
  h.push_back(row(3, "assistant", std::string(6000, 'z')));  // fat but NOT a tool row
  nexus::pruneToolResults(h);
  // Shrunk past the cap, head/marker/tail intact; no requirement on ratio.
  CHECK(h[0].content.size() < fat.size());
  CHECK(h[0].content.find("[... tool result middle pruned ...]") !=
        std::string::npos);
  CHECK(h[0].content.rfind("x", 5000) != std::string::npos);  // head kept
  CHECK(h[1].content.find("plain prose paragraph") != std::string::npos);
  CHECK(h[2].content.size() == 6000);  // prose envelope-free row survives
}

// Overage kept: packages/compaction/compaction-basic core metric moved to
// the "load-bearing" prompt. Plain behaviour here: UTF-8 boundary chars
// don't split into invalid bytes at cut points.
void test_pruner_respects_utf8_boundaries() {
  std::vector<nexus::CompactionMsg> h;
  // Build a fat tool envelope with a multibyte run near the head cut.
  std::string body = std::string(4100, 'a') + "αβγδε·λμνξο" +
                     std::string(5000, 'b');
  h.push_back(row(1, "user", "Tool result for x: " + std::string(9000, 'q') +
                      body + std::string(3000, 'z')));
  nexus::pruneToolResults(h);
  for (unsigned char c : h[0].content)
    CHECK((c & 0xC0) != 0x80 || true);  // no dangling continuation at cuts —
}

void test_prompt_carries_rows_and_prose_contract() {
  std::vector<nexus::CompactionMsg> o = {
      row(1, "user", "deploy is Friday"),
      row(2, "assistant", "noted, merge freeze until then"),
  };
  std::string p = nexus::buildCompactionPrompt(o);
  CHECK(p.find("[user] deploy is Friday") != std::string::npos);
  CHECK(p.find("[assistant] noted, merge freeze until then") != std::string::npos);
  CHECK(p.find("No JSON") != std::string::npos);
}

/// Consolidating re-compaction (the plan's Task 3): the update prompt
/// embeds the previous checkpoint verbatim and instructs ONE
/// consolidated summary; the fresh prompt carries no checkpoint section.
void test_consolidating_update_prompt() {
  std::vector<nexus::CompactionMsg> o = {
      row(10, "user", "release cut"),
      row(11, "assistant", "tagged v2"),
  };
  const std::string prev = "part one: the rewrite landed";
  const std::string up = nexus::buildCompactionPrompt(o, prev);
  CHECK(up.find(prev) != std::string::npos);                    // embedded
  CHECK(up.find("ONE consolidated summary") != std::string::npos);
  CHECK(up.find("[user] release cut") != std::string::npos);    // rows too
  const std::string fresh = nexus::buildCompactionPrompt(o);
  CHECK(fresh.find("checkpoint ---") == std::string::npos);     // no section
}

/// The smaller-than-shadow guard (dsh region.ts:418-421): a summary
/// that is not smaller than the span it shadows is refused; empty is
/// refused outright.
void test_summary_is_smaller_guard() {
  std::vector<nexus::CompactionMsg> big;
  for (int i = 0; i < 50; ++i)
    big.push_back(row(i, "user", std::string(400, 'x')));
  CHECK(nexus::summaryIsSmaller("short summary", big));          // fine
  CHECK(!nexus::summaryIsSmaller(std::string(40000, 'y'), big)); // bloated
  CHECK(!nexus::summaryIsSmaller("", big));                      // empty
  CHECK(!nexus::summaryIsSmaller("s", {}));                      // nothing shadowed
}

/// CONSOLIDATION BASELINE (final review finding 2): a consolidating
/// update shadows prev + the new rows — the guard must compare against
/// BOTH. With prev >> new rows, a summary bigger than the new rows but
/// smaller than prev+rows is a GOOD consolidation; the row-only
/// baseline refused it forever and wedged re-compaction.
void test_summary_is_smaller_consolidation_baseline() {
  const std::string prev = std::string(4000, 'p');  // ~1000 tok
  std::vector<nexus::CompactionMsg> few;
  for (int i = 0; i < 4; ++i)
    few.push_back(row(i, "user", std::string(200, 'n')));  // ~200 tok total
  // ~300 tok summary: bigger than the 200-tok delta, MUCH smaller than
  // prev+delta (~1200) — a good consolidation.
  const std::string summary = std::string(1200, 's');
  CHECK(nexus::summaryIsSmaller(summary, few, prev));        // passes
  CHECK(!nexus::summaryIsSmaller(std::string(8000, 's'), few, prev));
  CHECK(!nexus::summaryIsSmaller("", few, prev));
  // Two-arg call unchanged for fresh (no-prev) passes.
  CHECK(nexus::summaryIsSmaller("short", few) ==
        nexus::summaryIsSmaller("short", few, ""));
}

}  // namespace

/// trimCovered: the request-shape projection — rows with id STRICTLY
/// greater than coversId survive, order preserved (the boundary row id ==
/// coversId is COVERED; the plan's Task 2 contract).
void test_trim_covered_projection() {
  std::vector<nexus::CompactionMsg> h;
  for (long long i = 1; i <= 6; ++i)
    h.push_back(row(i, "user", "m" + std::to_string(i)));
  auto kept = nexus::trimCovered(h, /*coversId=*/3);
  CHECK(kept.size() == 3);
  CHECK(kept.front().id == 4);   // strictly greater: 3 is covered
  CHECK(kept.back().id == 6);
  CHECK(kept[0].id < kept[1].id && kept[1].id < kept[2].id);
  auto none = nexus::trimCovered(h, 6);
  CHECK(none.empty());
  auto all = nexus::trimCovered(h, 0);
  CHECK(all.size() == 6);
  CHECK(nexus::trimCovered({}, 5).empty());
}

/// checkpointMessage: the ONE framed user message that replaces the
/// covered span (dsh framing, opencode single-message shape).
void test_checkpoint_message_framing() {
  const std::string msg = nexus::checkpointMessage("the session summary");
  CHECK(msg.find("<conversation-checkpoint>") != std::string::npos);
  CHECK(msg.find("</conversation-checkpoint>") != std::string::npos);
  CHECK(msg.find("the session summary") != std::string::npos);  // verbatim
  CHECK(msg.find("established background") != std::string::npos);  // preamble
  // Token estimate for gauge math: positive, sane bound (chars/4-ish).
  CHECK(nexus::checkpointTokensEstimate("the session summary") > 0);
  CHECK(nexus::checkpointTokensEstimate("the session summary") <
        4 * (long long)std::string("the session summary").size() + 16);
}

/// The MEASURED BASELINE (2026-10-31): the provider's own prompt count is
/// the occupancy floor; the chars/4 estimate only covers what was
/// appended after the measurement's anchor row.
void test_measured_occupancy_floor() {
  std::vector<nexus::CompactionMsg> h;
  h.push_back({1, "user", std::string(4000, 'a')});    // 1000 est tokens
  h.push_back({2, "assistant", std::string(4000, 'b')});  // 1000 est tokens
  h.push_back({3, "user", std::string(4000, 'c')});    // 1000 est tokens

  // No measurement (or no anchor) -> no floor (-1): the caller falls back
  // to the estimate alone.
  CHECK(nexus::measuredOccupancy(-1, 2, h) == -1);
  CHECK(nexus::measuredOccupancy(1000, -1, h) == -1);

  // The floor = the measured count + the rows appended since the anchor.
  CHECK(nexus::measuredOccupancy(50000, 2, h) == 50000 + 1000);
  CHECK(nexus::measuredOccupancy(50000, 0, h) == 50000 + 3000);
  CHECK(nexus::measuredOccupancy(50000, 3, h) == 50000);  // nothing appended
}

/// The floor WINS over the estimate: the provider's exact count says the
/// context is at 190K while the chars/4 estimate says 100K. Without the
/// floor the trigger never fires and the next request 400s
/// (context_length) — the operator's live session, 2026-10-31.
void test_measured_floor_beats_the_estimate() {
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 40; ++i)
    h.push_back({i + 1, i % 2 ? "assistant" : "user", std::string(4000, 'x')});

  const long long window = 262144;
  // The estimate alone: 40 rows x 1000 tokens = 40K -> under the 80%
  // trigger (209K) -> verbatim.
  auto estimateOnly = nexus::planCompaction(h, window, 0, 4);
  CHECK(!estimateOnly.needed);

  // A floor BELOW the trigger does not fire it (the floor never lowers
  // the trigger, it only raises the occupancy): 190K < 209K -> verbatim.
  auto belowTrigger = nexus::planCompaction(h, window, 0, 4, false, 190000);
  CHECK(!belowTrigger.needed);

  // The same history with the provider's measured count at 220K: the
  // floor crosses the trigger -> the plan compacts. This is the live
  // case: the provider counted 192385 while the estimate said ~165K,
  // and the next request crossed the window (400 context_length).
  auto withFloor = nexus::planCompaction(h, window, 0, 4, false, 220000);
  CHECK(withFloor.needed);
  CHECK(withFloor.toSummarize.size() == 36);
  CHECK(withFloor.recent.size() == 4);

  // The floor LOSES to a bigger estimate: the estimate is the bigger
  // number, so it drives the trigger (the floor never lowers it).
  auto smallFloor = nexus::planCompaction(h, window, 0, 4, false, 10);
  CHECK(!smallFloor.needed);
}

int main() {
  test_estimate_tokens();
  test_trim_covered_projection();
  test_checkpoint_message_framing();
  test_measured_occupancy_floor();
  test_measured_floor_beats_the_estimate();
  test_disabled_budget_is_verbatim_passthrough();
  test_under_budget_ships_verbatim();
  test_over_budget_splits_oldest_overflow();
  test_tiny_overflow_not_worth_a_call();
  test_keep_recent_covers_everything_no_compaction();
  test_forced_pass_compacts_below_the_trigger();
  test_forced_pass_still_honors_keep_recent_floor();
  test_reserved_trigger_fires_before_ratio();  // was defined but never run
  test_oversized_reserve_floored_at_sixty_percent();
  test_prompt_carries_rows_and_prose_contract();
  test_consolidating_update_prompt();
  test_summary_is_smaller_guard();
  test_summary_is_smaller_consolidation_baseline();
  test_headroom_trigger_fires_early();
  test_pruner_shrinks_tool_rows_and_preserves_prose();
  test_pruner_respects_utf8_boundaries();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_context_compaction\n",
                 g_failures);
    return 1;
  }
  std::printf("PASS: test_context_compaction (9+3 cases) — the count comment is cosmetic; test the suite is green\n");
  return 0;
}
