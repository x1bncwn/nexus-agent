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

struct CompactionPlan {
  bool needed = false;                     // true => use toSummarize+recent
  std::vector<CompactionMsg> toSummarize;  // oldest overflow (chronological)
  std::vector<CompactionMsg> recent;       // kept verbatim (newest keepRecent)
};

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
//
// Trigger mirrors Soul's should_auto_compact: estimated tokens of the whole
// history crossing 85% of the budget, OR budget minus reserved. Below-budget
// histories ship verbatim; a toSummarize side smaller than kMinSummarizeTokens
// is not worth an LLM call and also ships verbatim (compacting 3 short lines
// costs more latency than the context is worth).
inline CompactionPlan planCompaction(const std::vector<CompactionMsg>& history,
                                     long long maxContextTokens,
                                     long long reservedContextTokens,
                                     int keepRecent) {
  CompactionPlan plan;
  plan.recent = history;  // default posture: verbatim, exactly as before
  if (maxContextTokens <= 0 || history.empty()) return plan;

  int total = 0;
  for (const auto& m : history)
    total += estimateTokens(m.content) +
             static_cast<int>(m.role.size()) / 4 + 1;

  // When the caller reserves no room for the pending reply, use the 85%-of-
  // budget ratio trigger alone. A positive reserve fires EARLIER than the
  // ratio only when it clears a 60%-of-budget floor — a reserve bigger than
  // ~40% of the window (e.g. the legacy 50000-on-128000 default) would start
  // throwing away verbatim history while 60% of the context was still empty,
  // which is the "context length must persist until ~80%" regression.
  const long long ratioTrigger = (maxContextTokens * 85) / 100;
  long long trigger = ratioTrigger;
  if (reservedContextTokens > 0) {
    const long long floor = (maxContextTokens * 60) / 100;
    const long long reserveTrigger = maxContextTokens - reservedContextTokens;
    trigger = std::max(reserveTrigger, floor);
  }
  const bool triggered = total >= trigger;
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

  // Not worth an LLM round-trip for a couple of short lines.
  constexpr int kMinSummarizeTokens = 1000;
  if (overflowTokens < kMinSummarizeTokens) return plan;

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
    const std::vector<CompactionMsg>& toSummarize) {
  std::string body =
      "Summarize the following conversation excerpt for an agent that will "
      "continue working in the same session with no other record of it.\n"
      "Preserve: decisions made, facts stated, who said what, "
      "links/paths/numbers, open questions and unfinished threads.\n"
      "Drop: greetings, small talk, tool mechanics.\n"
      "Write a terse chronological summary as plain prose. No JSON, no "
      "markdown headers, no commentary.\n\n---\n";
  for (const auto& m : toSummarize) {
    body += "[" + m.role + "] " + m.content + "\n";
  }
  body += "---\n";
  return body;
}

// Prefix stamped onto the stored/resent summary message so the model (and
// operators reading dumps) can tell compacted context from live turns.
inline const char* kCompactionPrefix =
    "[Earlier conversation, automatically summarized]\n";

}  // namespace nexus

#endif  // NEXUS_CONTEXT_COMPACTION_H
