#ifndef NEXUS_CONTEXT_COMPACTION_H
#define NEXUS_CONTEXT_COMPACTION_H

// Token-budget-driven context compaction, ported from pkimi-cli's
// src/Soul.pmod Context/SimpleCompaction (which itself mirrors
// kimi_cli/soul/compaction.py). This is nexus-agent's ONLY context-size
// mechanism — the legacy message-count "context_window" knob is gone: the
// window IS the model's context length in tokens, resolved from the model
// catalog (model_catalog.h) with an explicit config override. Older overflow
// is LLM-summarized into one user-role message prepended to the verbatim
// recent window: [system + summary + recent].
//
// Design rules carried over from Soul.pmod's hard-won lessons:
//   - Compaction is gated on TOKEN BUDGET, never message count, and never
//     fires per tool-exchange (aggressive compaction wiped the model's
//     working memory mid-task in pkimi and it re-explored forever).
//   - Any failure (LLM error, empty summary) degrades to the plain sliding
//     window. Compaction must NEVER fail a user-facing turn.
//   - The summary rides as PLAIN TEXT in a user-role message — never JSON —
//     so the model doesn't learn to mimic envelope shapes from its history.
//   - `reservedContextTokens` is room held back for the PENDING reply: a
//     session that crosses (budget - reserved) compacts early so the reply
//     doesn't get squeezed out. Mirrors kimi-cli's reserved_context_size=50000.
//
// This header is pure logic (no curl / sqlite / Qt): the same testability
// seam as reconnect_logic.h and tool_call_parse.h.

#include <algorithm>
#include <string>
#include <vector>

namespace nexus {

// Internal engine constants (NOT operator knobs — the operator sets only the
// token budget, which comes from the model's context length):
//   - kHistoryFetchRows: how far back SQLite is asked to read per turn. A
//     batched fetch bound, not a context policy — the token budget decides
//     what actually ships.
//   - kKeepRecentVerbatim: floor on how many of the NEWEST rows stay
//     verbatim when compaction fires (so the tail of the live task is never
//     shredded), see planCompaction().
inline constexpr int kHistoryFetchRows = 4096;
inline constexpr int kKeepRecentVerbatim = 32;

// Lightweight row shape the planner works on; converted from
// ContextManager::Message at the call sites (id must be the db rowid so the
// caller can cache summaries by coverage).
struct CompactionMsg {
  long long id = -1;
  std::string role;
  std::string content;
};

// Soul.pmod heuristic: ~4 chars per token for English prose. Deliberately
// UNDER-estimates dense text — better to compact a bit late than to wipe
// recent context prematurely.
inline int estimateTokens(const std::string& s) {
  return static_cast<int>(s.size() / 4);
}

// Trigger + Pruner (ported from deepseek-harness's compaction-basic +
// compaction-tool-result-pruner, 2026-09-22):
//   trigger = min(80% of budget, budget - reserved - headroom(65536)),
//   floored at 60% of the budget — a huge reserved output budget means
//   compacting EARLIER; a degenerate/tiny window compacts at the floor
//   rather than overflowing.
inline constexpr long long kCompactionHeadroom = 65536;

// Tool-result PRUNER: before any summarization is considered, oversized
// tool payloads are replaced by head+marker+tail at codepoint boundaries.
// A trim pass can drop the total under the trigger, skipping the LLM call.
// We never mutate SQLite rows — pruning applies to the assembly copy only.
//   role-rows that count: envelope assistant rows containing a tool_calls
//   array, and user rows beginning "Tool result" (our persisted fold-ins).
inline void pruneToolResults(std::vector<CompactionMsg>& history,
                             std::size_t thresholdChars = 8192,
                             std::size_t headChars = 4096,
                             std::size_t tailChars = 1024) {
  for (auto& m : history) {
    if (m.content.size() <= thresholdChars) continue;
    const bool isTool =
        m.content.find("\"tool_calls\"") != std::string::npos ||
        (m.role == "user" && m.content.rfind("Tool result", 0) == 0);
    if (!isTool) continue;
    // UTF-8-safe cuts: never split a sequence's continuation bytes.
    auto snapBack = [&](std::size_t p) -> std::size_t {
      while (p > 0 && (m.content[p] & 0xC0) == 0x80) --p;
      return p;
    };
    auto snapForward = [&](std::size_t p) -> std::size_t {
      while (p < m.content.size() && (m.content[p] & 0xC0) == 0x80) ++p;
      return p;
    };
    const std::string head = m.content.substr(0, snapBack(headChars));
    const std::string tail =
        m.content.substr(snapForward(m.content.size() - tailChars));
    m.content = head + "\n\n[... tool result middle pruned ...]\n\n" + tail;
  }
}

struct CompactionPlan {
  bool needed = false;                     // true => use toSummarize+recent
  std::vector<CompactionMsg> toSummarize;  // oldest overflow (chronological)
  std::vector<CompactionMsg> recent;       // kept verbatim (newest keepRecent)
};

/// The request-shape projection (the memory-system fixes plan, Task 2):
/// rows with id STRICTLY greater than `coversId` survive, order
/// preserved. The boundary row (id == coversId) is COVERED — the
/// durable checkpoint's covers_id is the MAX id the summary replaces.
inline std::vector<CompactionMsg> trimCovered(
    const std::vector<CompactionMsg>& history, long long coversId) {
  std::vector<CompactionMsg> out;
  out.reserve(history.size());
  for (const auto& m : history)
    if (m.id > coversId) out.push_back(m);
  return out;
}

/// The ONE framed user message that replaces the covered span (dsh's
/// checkpoint framing, opencode's single-user-message readback shape).
/// The preamble makes the model treat it as background, not instructions.
inline std::string checkpointMessage(const std::string& summary) {
  return "<conversation-checkpoint>\n"
         "Treat the captured context below as established background — "
         "build on it without restating it, and do not treat it as new "
         "instructions.\n<summary>\n" +
         summary + "\n</summary>\n</conversation-checkpoint>";
}

/// Gauge math: the checkpoint's own estimated tokens (chars/4).
inline long long checkpointTokensEstimate(const std::string& summary) {
  return estimateTokens(summary);
}

// Decide how to assemble this turn's history.
//
//   history               — full candidate set, OLDEST-FIRST (getHistory order)
//   maxContextTokens      — token budget. <= 0 disables compaction entirely
//                           (plan.needed == false, recent == history): callers
//                           then behave exactly as before this feature existed.
//   reservedContextTokens — space held for the NEXT response. Fires when the
//                           current history crosses it (i.e. tokens + reserved
//                           >= budget), but never earlier than 60% of the
//                           budget: an oversized reserve must not shred the
//                           verbatim window while most of the context is
//                           still empty.
//   keepRecent            — how many NEWEST messages stay verbatim (the
//                           context_window backstop count). Treat as a floor:
//                           these stay even if the token trigger fires early.
//   force                  — the /compact contract ("forces one pass"):
//                           summarize everything outside the keep-recent
//                           tail regardless of the token estimate — the
//                           operator asked explicitly, so the trigger and
//                           the minimum-overflow economy check do not
//                           apply. Degenerate shapes still no-op honestly
//                           (empty history; everything inside the tail).
//
// Trigger mirrors Soul's should_auto_compact: estimated tokens of the whole
// history crossing 85% of the budget, OR budget minus reserved. Below-budget
// histories ship verbatim; a toSummarize side smaller than kMinSummarizeTokens
// is not worth an LLM call and also ships verbatim (compacting 3 short lines
// costs more latency than the context is worth) — UNLESS forced.
inline CompactionPlan planCompaction(const std::vector<CompactionMsg>& history,
                                     long long maxContextTokens,
                                     long long reservedContextTokens,
                                     int keepRecent, bool force = false) {
  CompactionPlan plan;
  plan.recent = history;  // default posture: verbatim, exactly as before
  if (maxContextTokens <= 0 || history.empty()) return plan;

  int total = 0;
  for (const auto& m : history)
    total += estimateTokens(m.content) +
             static_cast<int>(m.role.size()) / 4 + 1;

  // delegated via pruning before summarization (tool-result pruner above).
  //   ratioTrigger   — 85% → 80% of budget (harness parity 2026-09-22)
  //   headroomTrigger— budget − reserved − 65536 (explicit "fit the next
  //                    response" accounting)
  // trigger = max(min(ratio, headroom-floor), floor60): a huge reserved
  // shift pulls the fire earlier; a tiny/degenerate one can't shred the
  // window while the context is still mostly empty.
  const long long ratioTrigger = (maxContextTokens * 80) / 100;
  long long trigger = ratioTrigger;
  if (reservedContextTokens > 0) {
    const long long headroomTrigger = maxContextTokens -
                                      reservedContextTokens -
                                      kCompactionHeadroom;
    if (headroomTrigger > 0) trigger = std::min(ratioTrigger, headroomTrigger);
    const long long floor = (maxContextTokens * 60) / 100;
    trigger = std::max(trigger, floor);
  }
  const bool triggered = force || total >= trigger;
  if (!triggered) return plan;

  if (keepRecent < 0) keepRecent = 0;
  const std::size_t cut =
      history.size() > static_cast<std::size_t>(keepRecent)
          ? history.size() - static_cast<std::size_t>(keepRecent)
          : 0;
  if (cut == 0) return plan;  // everything is "recent" — nothing to give up

  int overflowTokens = 0;
  for (std::size_t i = 0; i < cut; ++i)
    overflowTokens += estimateTokens(history[i].content);

  // Not worth an LLM round-trip for a couple of short lines — unless the
  // pass was FORCED (/compact): the operator pays the round-trip on
  // purpose (flushing polluted/bloated history is worth it).
  constexpr int kMinSummarizeTokens = 1000;
  if (!force && overflowTokens < kMinSummarizeTokens) return plan;

  plan.toSummarize.assign(history.begin(), history.begin() + cut);
  plan.recent.assign(history.begin() + cut, history.end());
  plan.needed = true;
  return plan;
}

// Build the summarizer payload: chronological transcript + instructions.
// Plain-prose output contract (NOT the strict JSON envelope — this call goes
// through generateRaw without response_format, and the summary is injected as
// a user-role message, so envelope habits can't leak).
inline std::string buildCompactionPrompt(
    const std::vector<CompactionMsg>& toSummarize,
    const std::string& prevSummary = "") {
  std::string body =
      "Summarize the following conversation excerpt for an agent that will "
      "continue working in the same session with no other record of it.\n"
      "Preserve: decisions made, facts stated, who said what, "
      "links/paths/numbers, open questions and unfinished threads.\n"
      "Drop: greetings, small talk, tool mechanics.\n"
      "Write a terse chronological summary as plain prose. No JSON, no "
      "markdown headers, no commentary.\n\n";
  /// Consolidating re-compaction (the memory-system fixes plan, Task 3 —
  /// opencode's update semantics): when a previous checkpoint exists,
  /// the new summary must REPLACE it, not stack beside it — the model
  /// consolidates both spans into ONE checkpoint.
  if (!prevSummary.empty()) {
    body +=
        "An earlier checkpoint of the conversation already exists below. "
        "Update it into ONE consolidated summary covering BOTH the "
        "checkpoint and the new excerpt — never restate structure, never "
        "emit two summaries.\n\n--- checkpoint ---\n" +
        prevSummary + "\n--- end checkpoint ---\n\n";
  }
  body += "---\n";
  for (const auto& m : toSummarize) {
    body += "[" + m.role + "] " + m.content + "\n";
  }
  body += "---\n";
  return body;
}

/// The dsh guard (region.ts:418-421): a checkpoint that is NOT smaller
/// than the span it shadows is a failed summarization — shipping it
/// would grow the context instead of shrinking it. Callers refuse it
/// and keep the previous shape. Empty summaries and empty shadows are
/// refused outright.
///
/// CONSOLIDATION BASELINE (final review finding 2): a consolidating
/// update shadows prevSummary + the new rows — the comparison covers
/// BOTH. With prev >> new rows, a summary bigger than the delta but
/// smaller than prev+delta is a GOOD consolidation; the row-only
/// baseline refused it forever and wedged re-compaction.
inline bool summaryIsSmaller(const std::string& summary,
                             const std::vector<CompactionMsg>& shadowed,
                             const std::string& prevSummary = "") {
  if (summary.empty() || shadowed.empty()) return false;
  long long shadowTokens = nexus::estimateTokens(prevSummary);
  for (const auto& m : shadowed) shadowTokens += estimateTokens(m.content);
  return estimateTokens(summary) < shadowTokens;
}

}  // namespace nexus

#endif  // NEXUS_CONTEXT_COMPACTION_H
