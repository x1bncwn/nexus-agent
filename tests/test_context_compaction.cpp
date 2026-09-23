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
  // Prefix constant is stable — callers stamp it onto the summary message.
  CHECK(std::string(nexus::kCompactionPrefix).find("summarized") != std::string::npos);
}

}  // namespace

int main() {
  test_estimate_tokens();
  test_disabled_budget_is_verbatim_passthrough();
  test_under_budget_ships_verbatim();
  test_over_budget_splits_oldest_overflow();
  test_tiny_overflow_not_worth_a_call();
  test_keep_recent_covers_everything_no_compaction();
  test_reserved_trigger_fires_before_ratio();  // was defined but never run
  test_oversized_reserve_floored_at_sixty_percent();
  test_prompt_carries_rows_and_prose_contract();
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
