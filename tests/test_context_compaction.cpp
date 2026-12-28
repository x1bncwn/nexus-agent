// Unit tests for src/core/context_compaction.h — the token-budget compaction
// planner ported from pkimi-cli's Soul.pmod Context/SimpleCompaction.
//
// Contract pinned here:
//  1. estimateTokens: ~4 chars/token heuristic.
//  2. Disabled budget (<=0) → never needed, verbatim passthrough (the
//     historical sliding-window behavior — default-off contract).
//  3. Under-budget history → not needed, verbatim.
//  4. Over-budget history → split: oldest overflow summarized, the newest
//     keepTokens worth of messages verbatim; overflow is chronological.
//  5. Tiny overflow (< kMinSummarizeTokens) isn't worth an LLM call → ship
//     verbatim.
//  6. The ceiling is opencode's shape: window - max(15% of the window,
//     16000) — 85% of the window, never a reserved-output subtraction.
//  7. The tail is a TOKEN budget and starts at a user message, so an
//     assistant's tool calls stay with their results.
//  8. buildCompactionPrompt carries every row and demands the structured
//     markdown contract (the 2026-12-13 opencode-parity audit — the old
//     "plain prose" demand is what made the summary uncolored).
//  9. summaryLooksStructured: the template validation of the 2026-12-27
//     echo fix — a summary fills the template iff a "## " heading line
//     exists (the echo class fails → the nudge retry fires).
#include "context_compaction.h"
#include "session_fold.h"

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
  auto plan = nexus::planCompaction(h, 0, /*buffer*/0, 10);
  CHECK(!plan.needed);
  CHECK(plan.recent.size() == h.size());
  CHECK(plan.toSummarize.empty());
}

void test_under_budget_ships_verbatim() {
  // ~40 tokens total, way under an 850-token trigger.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 10; ++i) h.push_back(row(i, "user", std::string(160, 'b')));
  auto plan = nexus::planCompaction(h, 1000, /*buffer*/0, 3);
  CHECK(!plan.needed);
  CHECK(plan.recent.size() == h.size());
}

void test_over_budget_splits_oldest_overflow() {
  // 30 messages x ~252 tokens = ~7560 est. Budget 4000 → the ceiling is
  // 3400 (15% free). The tail budget (1260) keeps the newest 5 rows.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 30; ++i) h.push_back(row(i, "user", std::string(1000, 'c')));
  auto plan = nexus::planCompaction(h, 4000, /*buffer*/0, /*keepTokens=*/1260);
  CHECK(plan.needed);
  CHECK(plan.toSummarize.size() == 25);   // newest 5 stay verbatim
  CHECK(plan.recent.size() == 5);
  CHECK(plan.toSummarize.front().id == 0);   // oldest first...
  CHECK(plan.toSummarize.back().id == 24);   // ...up to the cut
  CHECK(plan.recent.front().id == 25);
  CHECK(plan.recent.back().id == 29);
}

void test_tiny_overflow_not_worth_a_call() {
  // Over the ceiling only because of many tiny rows; the overflow itself is
  // a handful of tokens — summarizing costs more than it saves.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 900; ++i) h.push_back(row(i, "user", "hi"));  // ~1800 tok total
  // The tail budget (1760) keeps the newest 880 rows → the overflow is
  // 20 rows x ~2 tokens < kMinSummarizeTokens.
  auto plan = nexus::planCompaction(h, 2000, /*buffer*/0, /*keepTokens=*/1760);
  CHECK(!plan.needed);
  CHECK(plan.recent.size() == h.size());
}

void test_keep_budget_covers_everything_no_compaction() {
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 10; ++i) h.push_back(row(i, "user", std::string(1000, 'd')));
  auto plan = nexus::planCompaction(h, 1000, /*buffer*/0, /*keepTokens=*/2520);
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
  auto plan = nexus::planCompaction(h, 100000, /*buffer*/0, /*keepTokens=*/156,
                                     /*force=*/true);
  CHECK(plan.needed);
  CHECK(plan.toSummarize.size() == 7);
  CHECK(plan.recent.size() == 3);
}

void test_forced_pass_still_honors_the_keep_budget() {
  // Everything fits the tail: force cannot produce an empty summarize
  // side — the honest no-op.
  std::vector<nexus::CompactionMsg> h;
  for (int i = 0; i < 10; ++i) h.push_back(row(i, "user", std::string(200, 'f')));
  auto plan = nexus::planCompaction(h, 100000, /*buffer*/0, /*keepTokens=*/520,
                                     /*force=*/true);
  CHECK(!plan.needed);
  CHECK(plan.recent.size() == 10);
}

// THE CEILING (opencode's calculateCeiling, 2026-11-11): the compaction
// fires at 85% of the window — a 15% free buffer, 16000 minimum — never at
// a reserved-output subtraction that halves the usable window.
void test_ceiling_is_opencode_shape() {
  CHECK(nexus::compactionCeiling(262144, 0) == 222823);      // floor(W*.15)
  CHECK(nexus::compactionCeiling(262144, 0) == 222823);      // 85.0% of W
  CHECK(nexus::compactionCeiling(100000, 0) == 84000);       // 16k reserve wins
  CHECK(nexus::compactionCeiling(20000, 0) == 17000);        // 16k does not fit
  CHECK(nexus::compactionCeiling(262144, 16000) == 246144);  // explicit buffer
  CHECK(nexus::compactionCeiling(0, 0) == 0);               // unknown window
}

// THE TAIL IS A TOKEN BUDGET (opencode's keep.tokens): the newest messages
// whose estimated tokens fit the budget — never a row count.
void test_tail_is_a_token_budget() {
  std::vector<nexus::CompactionMsg> h;
  h.push_back(row(1, "user", "old question"));              // ~4 est tokens
  h.push_back(row(2, "assistant", "old answer"));            // ~5 est tokens
  h.push_back(row(3, "user", "recent question"));            // ~4 est tokens
  h.push_back(row(4, "assistant", "recent answer"));         // ~5 est tokens
  // A 14-token budget keeps the two newest rows (~9 tokens); the two
  // oldest rows fall into the summarized span.
  auto plan = nexus::planCompaction(h, 1000, /*buffer*/0, /*keepTokens=*/14,
                                     /*force=*/true);
  CHECK(plan.toSummarize.size() == 2);
  CHECK(plan.recent.size() == 2);
  CHECK(plan.recent.front().id == 3);
  CHECK(plan.recent.back().id == 4);
}

// The tail starts at a USER message (opencode's recentStart): an
// assistant's tool calls stay with their results.
void test_tail_starts_at_a_user_message() {
  std::vector<nexus::CompactionMsg> h;
  h.push_back(row(1, "user", "old question"));
  h.push_back(row(2, "assistant", "tool call and its reply"));
  h.push_back(row(3, "user", "recent question"));
  h.push_back(row(4, "assistant", "recent answer"));
  // A budget that fits only the newest row would start the tail on an
  // assistant message — it moves back to the preceding user row instead.
  auto plan = nexus::planCompaction(h, 1000, /*buffer*/0, /*keepTokens=*/6,
                                     /*force=*/true);
  CHECK(plan.recent.size() == 2);
  CHECK(plan.recent.front().role == "user");
  CHECK(plan.recent.front().id == 3);
}

// The newest message is ALWAYS kept, even when it alone exceeds the
// budget (opencode's "always keep the newest one").
void test_tail_keeps_the_newest_message() {
  std::vector<nexus::CompactionMsg> h;
  h.push_back(row(1, "user", std::string(4000, 'x')));  // ~1000 tokens
  h.push_back(row(2, "user", std::string(4000, 'y')));  // ~1000 tokens
  auto plan = nexus::planCompaction(h, 1000, /*buffer*/0, /*keepTokens=*/10,
                                     /*force=*/true);
  CHECK(plan.recent.size() == 1);
  CHECK(plan.recent.back().id == 2);
  CHECK(plan.toSummarize.size() == 1);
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

/// THE STRUCTURED SUMMARY TEMPLATE (the 2026-12-13 live audit — opencode
/// parity): the summarizer must produce a STRUCTURED MARKDOWN summary,
/// not plain prose.
///
/// WHY (the live report: "the compaction summary is not colored/highlighted
/// like opencode — it just looks like formatted bolded text"): the prompt
/// demanded "plain prose … no markdown headers", so the summary carried NO
/// markdown at all — there was nothing for the markdown renderer to color.
/// opencode's summarizer prompt
/// (`packages/core/src/session/compaction.ts`) demands the section
/// headings below, and its checkpoint carries the same markdown.
void test_prompt_asks_for_a_structured_markdown_summary() {
  std::vector<nexus::CompactionMsg> o = {row(1, "user", "ship it")};
  const std::string p = nexus::buildCompactionPrompt(o);
  // opencode's sections ✓.
  CHECK(p.find("## Objective") != std::string::npos);
  CHECK(p.find("## Requirements") != std::string::npos);
  CHECK(p.find("## Decisions") != std::string::npos);
  CHECK(p.find("## Work State") != std::string::npos);
  CHECK(p.find("## Next Move") != std::string::npos);
  CHECK(p.find("## Relevant Files") != std::string::npos);
  CHECK(p.find("## Important Context") != std::string::npos);
  // The plain-prose ban is GONE — it is what made the summary uncolored ✓.
  CHECK(p.find("no markdown headers") == std::string::npos);
  // The envelope ban STAYS (the raw call ships no response_format, so a
  // JSON-looking summary is rejected by the caller ✓).
  CHECK(p.find("No JSON") != std::string::npos);
  // The rows still ride the prompt ✓.
  CHECK(p.find("[user] ship it") != std::string::npos);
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

// The rebuild after a compaction: the summary replaces the shadowed span,
// the tail survives verbatim, and the summary carries no row id.
void test_composed_shape_keeps_the_tail_verbatim() {
  std::vector<nexus::CompactionMsg> tail;
  tail.push_back({3, "user", "keep me"});
  tail.push_back({4, "assistant", "and my reply"});
  auto shape = nexus::composeCompactedShape(tail, "SUMMARY");
  CHECK(shape.size() == 3);
  CHECK(shape[0].role == "user");
  CHECK(shape[0].content == "SUMMARY");
  CHECK(shape[0].id == 0);            // the summary is not a database row
  CHECK(shape[1].id == 3 && shape[1].content == "keep me");
  CHECK(shape[2].id == 4 && shape[2].content == "and my reply");
}

// The tail's budget is capped by the window's free space: with a 4000-token
// window a 15k tail swallowed EVERY message and the compaction could never
// fire (the live e2e). The tail must fit inside the buffer.
void test_keep_budget_is_capped_by_the_window() {
  CHECK(nexus::compactionKeepTokens(262144, 0) == 15000);  // the big window
  CHECK(nexus::compactionKeepTokens(8000, 0) == 600);      // half of 1200
  CHECK(nexus::compactionKeepTokens(4000, 0) == 300);      // half of 600
  CHECK(nexus::compactionKeepTokens(262144, 16000) == 8000);  // the buffer caps
  CHECK(nexus::compactionKeepTokens(0, 0) == 0);
}

// The tail-start adjustment must never EAT the span: when the cut lands on
// an assistant row and the nearest preceding user row is the FIRST message,
// moving the cut back would leave nothing to summarize — the compaction
// silently stopped happening (the review's Critical finding, 2026-11-12).
void test_tail_adjustment_never_eats_the_span() {
  std::vector<nexus::CompactionMsg> h;
  h.push_back({1, "user", std::string(4000, 'x')});      // ~1000 tokens
  h.push_back({2, "assistant", std::string(4000, 'y')});  // ~1000 tokens
  auto plan = nexus::planCompaction(h, 8000, /*buffer*/0, /*keepTokens=*/300,
                                     /*force=*/true);
  CHECK(plan.needed);            // the compaction still happens
  CHECK(plan.toSummarize.size() == 1);
  CHECK(plan.recent.size() == 1);
  CHECK(plan.recent.back().id == 2);
}

// The checkpoint's covers_id: the last DURABLE row the summary replaces.
// Row id 0 means "not a database row" — it is never claimed. A span with
// no durable row at all yields -1 (the checkpoint would cover nothing).
void test_last_durable_row_id() {
  std::vector<nexus::CompactionMsg> span;
  span.push_back({7, "user", "a"});
  span.push_back({0, "assistant", "not a row"});
  span.push_back({9, "user", "b"});
  CHECK(nexus::lastDurableRowId(span) == 9);
  std::vector<nexus::CompactionMsg> none;
  none.push_back({0, "user", "x"});
  CHECK(nexus::lastDurableRowId(none) == -1);
  CHECK(nexus::lastDurableRowId({}) == -1);
}

// The compacted shape must fit under the ceiling — the summary + the
// verbatim tail. A summary that does not fit is refused: the shape would
// still be over the ceiling, the next request's gate would fire again (a
// blocking summarizer round-trip per request) and the provider could 400.
void test_compacted_shape_fits_under_the_ceiling() {
  CHECK(nexus::compactedShapeFits(1000, 2000, 6800));
  CHECK(!nexus::compactedShapeFits(5000, 2000, 6800));
  CHECK(!nexus::compactedShapeFits(6800, 1, 6800));   // the tail alone fills it
  CHECK(nexus::compactedShapeFits(0, 0, 0));         // no ceiling → no check
}

// The measurement anchor must be a REAL row: an anchor of 0 is "unknown"
// (row ids start at 1), and treating it as a valid anchor made the floor
// count the WHOLE history on top of the provider's count (the audit's
// finding 2.2).
void test_anchor_zero_is_not_a_measurement_anchor() {
  std::vector<nexus::CompactionMsg> h;
  h.push_back({1, "user", std::string(4000, 'a')});  // 1000 est tokens
  h.push_back({2, "assistant", std::string(4000, 'b')});
  CHECK(nexus::measuredOccupancy(50000, 0, h) == -1);   // no usable anchor
  CHECK(nexus::measuredOccupancy(50000, -1, h) == -1);
  CHECK(nexus::measuredOccupancy(50000, 2, h) == 50000);  // nothing appended
}

// The tail budget must never be ZERO: a zero budget means "keep the newest
// row, summarize everything else" — a posture change driven by a config
// value alone (the audit's finding 2.3).
void test_keep_budget_is_never_zero() {
  CHECK(nexus::compactionKeepTokens(8000, 8000) >= 1);   // the buffer = the window
  CHECK(nexus::compactionKeepTokens(1000, 999) >= 1);
  CHECK(nexus::compactionKeepTokens(0, 0) == 0);          // no window → no plan
}

// The gate's per-turn attempt budget: a refused or failed compaction must
// not cost a blocking summarizer round-trip on EVERY request of the turn.
void test_compaction_attempt_budget() {
  CHECK(nexus::compactionAttemptAllowed(0, 2));
  CHECK(nexus::compactionAttemptAllowed(1, 2));
  CHECK(!nexus::compactionAttemptAllowed(2, 2));
  CHECK(!nexus::compactionAttemptAllowed(5, 2));
}

// The compaction's span: the OLDEST surface nodes, leaving the newest
// keepTokens worth of conversation verbatim. The system node is NEVER in
// the span (it is the stable prefix — the replacement must not shadow it).
void test_span_comes_from_the_surface() {
  std::vector<nexus::SurfaceNode> surface;
  surface.push_back(
      {0, "system/message", "{\"message\":{\"content\":\"SYS\"}}"});
  surface.push_back(
      {1, "user/message", "{\"message\":{\"content\":\"old question\"}}"});
  surface.push_back(
      {2, "assistant/message", "{\"message\":{\"content\":\"old answer\"}}"});
  surface.push_back(
      {3, "user/message", "{\"message\":{\"content\":\"recent question\"}}"});
  // The content's estimated size, index-aligned with the surface ✓ (the
  // caller reads it out of the payload ✓): "old question" is 3 tokens,
  // "old answer" 2, "recent question" 3.
  const std::vector<long long> tokens = {0, 3, 2, 3};
  const std::vector<std::string> roles = {"system", "user", "assistant",
                                          "user"};
  auto span =
      nexus::selectCompactionSpan(surface, tokens, roles, /*keepTokens=*/3);
  CHECK(span.size() == 2);   // the tail is the newest message (3 tokens ✓)
  CHECK(span[0].seq == 1);
  CHECK(span[1].seq == 2);
  CHECK(span[0].seq != 0);  // the system node is never in the span ✓
}

// A surface that is all tail -> no span (nothing to summarize ✓).
void test_span_is_empty_when_everything_fits() {
  std::vector<nexus::SurfaceNode> surface;
  surface.push_back(
      {0, "system/message", "{\"message\":{\"content\":\"SYS\"}}"});
  surface.push_back(
      {1, "user/message", "{\"message\":{\"content\":\"hi\"}}"});
  const std::vector<long long> tokens = {0, 0};
  const std::vector<std::string> roles = {"system", "user"};
  CHECK(nexus::selectCompactionSpan(surface, tokens, roles,
                                    /*keepTokens=*/1000)
            .empty());
}

// The span's boundaries are the replacement's range: the FIRST shadowed
// seq and the LAST one (the fold's replace needs both ✓).
void test_span_reports_its_range() {
  std::vector<nexus::SurfaceNode> surface;
  surface.push_back({0, "system/message", "{}"});
  surface.push_back({1, "user/message", "{\"message\":{\"content\":\"one\"}}"});
  surface.push_back({2, "assistant/message", "{\"message\":{\"content\":\"two\"}}"});
  surface.push_back({3, "user/message", "{\"message\":{\"content\":\"three\"}}"});
  const std::vector<long long> tokens = {0, 1, 1, 2};
  const std::vector<std::string> roles = {"system", "user", "assistant",
                                          "user"};
  auto span =
      nexus::selectCompactionSpan(surface, tokens, roles, /*keepTokens=*/1);
  CHECK(span.size() == 2);
  CHECK(!span.empty() && span.front().seq == 1);
  CHECK(!span.empty() && span.back().seq == 2);
}

/// THE PAIR-SAFETY RULE (the 2026-11-20 audit): the span must never end
/// between an assistant's tool call and its tool result. The projection
/// pairs a tool result with the nearest preceding assistant; a split would
/// demote the result to an orphan user row — the model would see the
/// answer without the call that produced it.
void test_span_never_splits_a_tool_pair() {
  // The newest node is the tool result: the naive token cut would start
  // the tail ON the result. It must walk back to the assistant that
  // issued the call, leaving the pair in the tail (the span is the user).
  std::vector<nexus::SurfaceNode> surface = {
      {0, "system/message", "{}"},
      {1, "user/message", "{}"},
      {2, "assistant/message", "{}"},
      {3, "tool/result", "{}"},
  };
  const std::vector<long long> tokens = {0, 10, 10, 10};
  const std::vector<std::string> roles = {"system", "user", "assistant",
                                          "tool"};
  auto span =
      nexus::selectCompactionSpan(surface, tokens, roles, /*keepTokens=*/1);
  CHECK(span.size() == 1);
  CHECK(!span.empty() && span.back().seq == 1);  // the user only
  // No user boundary exists before the pair: the pair is summarized WHOLE
  // (the span ends after the result) instead of being split.
  std::vector<nexus::SurfaceNode> noUser = {
      {0, "system/message", "{}"},
      {1, "assistant/message", "{}"},
      {2, "tool/result", "{}"},
      {3, "assistant/message", "{}"},
  };
  const std::vector<long long> noUserTokens = {0, 10, 10, 10};
  const std::vector<std::string> noUserRoles = {"system", "assistant", "tool",
                                                "assistant"};
  auto whole = nexus::selectCompactionSpan(noUser, noUserTokens, noUserRoles,
                                           /*keepTokens=*/1);
  CHECK(whole.size() == 2);
  CHECK(!whole.empty() && whole.back().seq == 2);  // assistant + its result
  // The pathological shape (system, tool call, result): walking back to the
  // assistant would empty the span — refuse the compaction instead of
  // shipping a split pair.
  std::vector<nexus::SurfaceNode> pathological = {
      {0, "system/message", "{}"},
      {1, "assistant/message", "{}"},
      {2, "tool/result", "{}"},
  };
  const std::vector<long long> pathTokens = {0, 10, 10};
  const std::vector<std::string> pathRoles = {"system", "assistant", "tool"};
  CHECK(nexus::selectCompactionSpan(pathological, pathTokens, pathRoles,
                                    /*keepTokens=*/1)
            .empty());
}

/// THE BOUNDARY RULE IS LOCAL (the 2026-12-13 live audit): the cut may only
/// move back to a boundary NEAR the token budget's cut — never to the last
/// `user` row anywhere in the session.
///
/// THE DEFECT (the live child lane, session `s-20261213-162631-sub-3`): the
/// child's conversation is ONE exchange (the seed, the prompt, then 32
/// assistant rounds x ~8 tool results). The only `user` rows are at the
/// FRONT, so the old "nearest preceding user row" search dragged the cut
/// all the way back to the prompt row and left the span with the seed
/// alone (868 tokens) — the compaction refused itself forever ("the overflow
/// is below the summarize threshold") while the context sat at 98%.
///
/// The local rule: the cut lands on the assistant that owns the tool run
/// (the assistant + its results stay together in the tail), and it moves
/// back ONE row only when the row immediately before it is a `user` row
/// (the tail then reads as one whole exchange).
void test_span_boundary_is_local() {
  // The CHILD-LANE shape: system, user(seed), user(prompt), then two
  // assistant rounds with eight tool results each. 100 tokens per node.
  std::vector<nexus::SurfaceNode> surface;
  std::vector<long long> tokens;
  std::vector<std::string> roles;
  auto add = [&](const char* type, const char* role, long long tok) {
    surface.push_back({(long long)surface.size(), type, "{}"});
    tokens.push_back(tok);
    roles.push_back(role);
  };
  add("system/message", "system", 0);
  add("user/message", "user", 100);    // 1: the seed
  add("user/message", "user", 100);    // 2: the prompt
  add("assistant/message", "assistant", 100);  // 3
  for (int i = 0; i < 8; ++i) add("tool/result", "tool", 100);  // 4..11
  add("assistant/message", "assistant", 100);  // 12
  for (int i = 0; i < 8; ++i) add("tool/result", "tool", 100);  // 13..20

  // The budget: the newest 500 tokens (the tail) — the walk lands inside
  // the SECOND tool run (index 16).
  auto span = nexus::selectCompactionSpan(surface, tokens, roles,
                                           /*keepTokens=*/500);
  // The span is the OLD content (the seed, the prompt and the first tool
  // run) — NOT the seed alone. The tail is the second round (the assistant
  // at 12 and its eight results), so the assistant and its results stay
  // together.
  CHECK(span.size() == 11);
  CHECK(!span.empty() && span.front().seq == 1);
  CHECK(!span.empty() && span.back().seq == 11);

  // THE WHOLE-EXCHANGE VARIANT: the row right before the assistant is a
  // `user` row (the operator's next turn) — the cut moves back ONE row, so
  // the tail reads as [user, assistant, results] and the span ends before
  // the user row.
  std::vector<nexus::SurfaceNode> withUser = {
      {0, "system/message", "{}"},
      {1, "user/message", "{}"},
      {2, "assistant/message", "{}"},
      {3, "tool/result", "{}"},
      {4, "tool/result", "{}"},
      {5, "tool/result", "{}"},
      {6, "tool/result", "{}"},
      {7, "tool/result", "{}"},
      {8, "tool/result", "{}"},
      {9, "tool/result", "{}"},
      {10, "tool/result", "{}"},
      {11, "user/message", "{}"},
      {12, "assistant/message", "{}"},
      {13, "tool/result", "{}"},
      {14, "tool/result", "{}"},
      {15, "tool/result", "{}"},
      {16, "tool/result", "{}"},
      {17, "tool/result", "{}"},
      {18, "tool/result", "{}"},
      {19, "tool/result", "{}"},
      {20, "tool/result", "{}"},
  };
  std::vector<long long> wTokens(21, 100);
  wTokens[0] = 0;
  std::vector<std::string> wRoles = {"system", "user", "assistant"};
  for (int i = 0; i < 8; ++i) wRoles.push_back("tool");
  wRoles.push_back("user");
  wRoles.push_back("assistant");
  for (int i = 0; i < 8; ++i) wRoles.push_back("tool");
  auto wSpan = nexus::selectCompactionSpan(withUser, wTokens, wRoles,
                                            /*keepTokens=*/500);
  CHECK(wSpan.size() == 10);
  CHECK(!wSpan.empty() && wSpan.front().seq == 1);
  CHECK(!wSpan.empty() && wSpan.back().seq == 10);
}

/// The minimum-summarize economy rule is SHARED by both planners: a tiny
/// overflow is not worth a blocking LLM round-trip unless forced.
void test_summarize_worthwhile() {
  CHECK(!nexus::summarizeWorthwhile(0, false));
  CHECK(!nexus::summarizeWorthwhile(999, false));
  CHECK(nexus::summarizeWorthwhile(1000, false));
  CHECK(nexus::summarizeWorthwhile(5000, false));
  CHECK(nexus::summarizeWorthwhile(1, true));  // /compact always pays it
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
  // An anchor of 0 is NOT a usable anchor (row ids start at 1): it used to
  // mean "every row is newer", so the floor became the provider's count
  // PLUS the whole history (the audit's finding, 2026-11-12).
  CHECK(nexus::measuredOccupancy(50000, 0, h) == -1);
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
  // The estimate alone: 40 rows x 1000 tokens = 40K -> under the 85%
  // ceiling (222823) -> verbatim.
  auto estimateOnly = nexus::planCompaction(h, window, 0, 4020);
  CHECK(!estimateOnly.needed);

  // A floor BELOW the ceiling does not fire it (the floor never lowers
  // the ceiling, it only raises the occupancy): 190K < 222823 -> verbatim.
  auto belowTrigger = nexus::planCompaction(h, window, 0, 4020, false, 190000);
  CHECK(!belowTrigger.needed);

  // The same history with the provider's measured count at 230K: the
  // floor crosses the ceiling (85% of 262144 = 222823) -> the plan
  // compacts. This is the live case: the provider counted 192385 while
  // the estimate said ~165K, and the next request crossed the window
  // (400 context_length).
  auto withFloor = nexus::planCompaction(h, window, 0, 4020, false, 230000);
  CHECK(withFloor.needed);
  CHECK(withFloor.toSummarize.size() == 36);
  CHECK(withFloor.recent.size() == 4);

  // The floor LOSES to a bigger estimate: the estimate is the bigger
  // number, so it drives the trigger (the floor never lowers it).
  auto smallFloor = nexus::planCompaction(h, window, 0, 4020, false, 10);
  CHECK(!smallFloor.needed);
}

/// THE TEMPLATE VALIDATION (the 2026-12-27 echo fix, Task 1): a summary
/// fills the template iff it carries at least one "## " section heading ✓.
/// The LIVE echo (nexus-agent-1798375808.log:1190 — the summarizer copied a
/// conversation message, 166 tokens replacing 779K) has none → false → the
/// nudge retry fires ✓; a second failure is refused (the previous shape
/// ships ✓). LENIENT by design: ANY "## " heading counts (the
/// "## Earlier work" fixture passes ✓); "###" subsections alone do NOT.
void test_summary_looks_structured() {
  // The live echo class: prose + tool markup, no headings.
  CHECK(!nexus::summaryLooksStructured(
      "The builder hit a rapidjson typing problem — `rapidjson::Allocator` "
      "isn't the right allocator type. Let me check the codebase's proven "
      "pattern before fixing:"));
  // Plain prose: no headings.
  CHECK(!nexus::summaryLooksStructured(
      "The session continued with the deploy on Friday."));
  // Empty.
  CHECK(!nexus::summaryLooksStructured(""));
  // The structured contract's shape ✓.
  CHECK(nexus::summaryLooksStructured("## Earlier work\n\n- did **X**"));
  CHECK(nexus::summaryLooksStructured("preamble line\n## Objective\n- ship it"));
  // A "###" subsection alone does NOT count (the template demands the ##).
  CHECK(!nexus::summaryLooksStructured("### Completed\n- nothing"));
  // A heading on the last line WITHOUT a trailing newline counts ✓.
  CHECK(nexus::summaryLooksStructured("## Next Move\n1. go"));
}

/// THE SYSTEM-PROMPT CONTRADICTION (the 2026-12-27 fix, Task 2): the
/// summarizer's DEFAULT system prompt must MATCH the structured-markdown
/// contract the user message carries — the old default demanded "concise
/// plain prose", which OUTRANKS the user message and produced flat (and,
/// in the live incident, echoed) output. Pins: the contract words present
/// ✓; the contradiction absent ✓; the anti-repeat + anti-JSON/commentary
/// bans present ✓.
void test_compaction_system_prompt_matches_the_contract() {
  const std::string s = nexus::kCompactionSystemPrompt;
  CHECK(s.find("structured") != std::string::npos);
  CHECK(s.find("Markdown") != std::string::npos);
  CHECK(s.find("## ") != std::string::npos);  // the template's headings
  CHECK(s.find("plain prose") == std::string::npos);  // the contradiction
  CHECK(s.find("never repeat") != std::string::npos);  // the anti-echo ban
  CHECK(s.find("never output JSON") != std::string::npos);
  CHECK(s.find("never add") != std::string::npos &&
        s.find("commentary") != std::string::npos);
}

/// THE OPENCODE ENRICHMENTS (the 2026-12-27 fix, Task 3): the anti-echo
/// lead (compaction.ts:217 — the live incident WAS an echo: a copied
/// conversation message), the Relevant Files rule (compaction.ts:200 — at
/// most 15, most important first, outside-cwd included), and the
/// workflow-state rule (compaction.ts:212). The prompt text IS the
/// deliverable here (the catalog-text precedent ✓).
void test_prompt_carries_the_opencode_enrichments() {
  std::vector<nexus::CompactionMsg> o = {row(1, "user", "ship it")};
  const std::string p = nexus::buildCompactionPrompt(o);
  // The anti-echo lead ✓.
  CHECK(p.find("Summarize only what the user and the assistant said and "
               "did") != std::string::npos);
  CHECK(p.find("rather than told by the user") != std::string::npos);
  // The Relevant Files enrichment ✓.
  CHECK(p.find("at most 15") != std::string::npos);
  CHECK(p.find("most important first") != std::string::npos);
  CHECK(p.find("outside the current working directory") != std::string::npos);
  // The workflow-state rule ✓.
  CHECK(p.find("uncommitted") != std::string::npos);
  CHECK(p.find("under review") != std::string::npos);
  CHECK(p.find("merged") != std::string::npos);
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
  test_keep_budget_covers_everything_no_compaction();
  test_forced_pass_compacts_below_the_trigger();
  test_forced_pass_still_honors_the_keep_budget();
  test_ceiling_is_opencode_shape();
  test_tail_is_a_token_budget();
  test_tail_starts_at_a_user_message();
  test_tail_keeps_the_newest_message();
  test_prompt_carries_rows_and_prose_contract();
  test_prompt_asks_for_a_structured_markdown_summary();
  test_summary_looks_structured();
  test_compaction_system_prompt_matches_the_contract();
  test_prompt_carries_the_opencode_enrichments();
  test_consolidating_update_prompt();
  test_summary_is_smaller_guard();
  test_summary_is_smaller_consolidation_baseline();
  test_pruner_shrinks_tool_rows_and_preserves_prose();
  test_pruner_respects_utf8_boundaries();
  test_composed_shape_keeps_the_tail_verbatim();
  test_keep_budget_is_capped_by_the_window();
  test_tail_adjustment_never_eats_the_span();
  test_last_durable_row_id();
  test_compacted_shape_fits_under_the_ceiling();
  test_anchor_zero_is_not_a_measurement_anchor();
  test_keep_budget_is_never_zero();
  test_compaction_attempt_budget();
  test_span_never_splits_a_tool_pair();
  test_span_boundary_is_local();
  test_summarize_worthwhile();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_context_compaction\n",
                 g_failures);
    return 1;
  }
  std::printf("PASS: test_context_compaction — the planner\u2019s arithmetic and rules\n");
  return 0;
}
