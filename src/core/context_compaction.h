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
//   - the COMPACTION BUFFER (the config key is
//     `inference.compaction_buffer_tokens`; the FIELD kept its old name,
//     `reservedContextTokens`): the tokens kept free
//     below the model's limit — the compaction fires at (window - buffer).
//     0 = unset -> 15% of the window, minimum 16000 (opencode's shape,
//     2026-11-11). The old shape also subtracted the pending reply's room
//     (kimi-cli's reserved_context_size), which fired the compaction at
//     68.75% of a 262144 window — no agent does that.
//
// This header is pure logic (no curl / sqlite / Qt): the same testability
// seam as reconnect_logic.h and tool_call_parse.h.

#include <algorithm>
#include <string>
#include <vector>

#include "session_fold.h"  // the surface's node (the span selector)

namespace nexus {

// Internal engine constants (NOT operator knobs — the operator sets only the
// token budget, which comes from the model's context length):
//   - kHistoryFetchRows: how far back SQLite is asked to read per turn. A
//     batched fetch bound, not a context policy — the token budget decides
//     what actually ships.
//   - kCompactionKeepTokens: how many tokens of the NEWEST conversation stay
//     verbatim beside the summary (opencode's `compaction.keep.tokens`) — a
//     TOKEN budget, never a row count: a row-count tail kept ~84% of a
//     tool-heavy session and made the compaction shrink nothing.
inline constexpr int kHistoryFetchRows = 4096;
inline constexpr long long kCompactionKeepTokens = 15000;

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

// THE CEILING (opencode's calculateCeiling, 2026-11-11): the compaction
// fires when the context crosses the window minus the free buffer. The
// buffer is 15% of the window (16000 minimum) unless the operator sets one
// explicitly. NO reserved-output subtraction: the old shape
// (window - reserved - 65536) fired at 68.75% of a 262144 window and, with
// a large output budget, would have halved the usable window — no agent
// does that.
inline constexpr long long kCompactionReserveMin = 16000;
inline constexpr int kCompactionReserveSharePct = 15;

/// The compaction ceiling: the largest context that still ships verbatim.
/// `bufferTokens` <= 0 means "unset" — the free buffer is 15% of the
/// window, or RESERVE_MIN when the window is at least twice it.
inline long long compactionCeiling(long long window, long long bufferTokens) {
  if (window <= 0) return 0;
  if (bufferTokens > 0) return window - bufferTokens;
  const long long share = (window * kCompactionReserveSharePct) / 100;
  const long long reserve =
      window >= 2 * kCompactionReserveMin ? kCompactionReserveMin : 0;
  return window - std::max(share, reserve);
}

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
  std::vector<CompactionMsg> recent;       // kept verbatim (the token tail)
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

/// The occupancy floor from the provider's last MEASURED prompt count
/// (2026-10-31, the measured-baseline compaction plan): the measured
/// token count plus the chars/4 estimate of the rows appended since the
/// measurement's anchor row.
///
/// WHY (measured, not theory): on minimax-m3.1-flash (NIM, 262144-token
/// window) a ~660KB request body estimated at ~165K tokens was counted by
/// the provider at 192385 — the chars/4 heuristic UNDER-estimates dense
/// text by ~28%. The estimate alone therefore fired the compaction
/// trigger at ~78% of the TRUE occupancy; the next request crossed the
/// window and the provider rejected it with a context_length 400 (the
/// operator's live session, 2026-10-31). The provider's own count is
/// exact, so it is the baseline and the estimate only covers the delta.
///
/// `anchorRowId` is the newest history row the measurement covered
/// (the db rowid — monotonic, so it survives the checkpoint trim). Rows
/// with a greater id are the content appended since.
///
/// Returns -1 when there is no usable measurement (no anchor or no
/// measured count): the caller then falls back to the estimate alone.
inline long long measuredOccupancy(long long measuredTokens,
                                   long long anchorRowId,
                                   const std::vector<CompactionMsg>& history) {
  // The anchor must be a REAL row: row ids start at 1, so 0 (and -1) mean
  // "no usable anchor". Treating 0 as valid made the floor the provider's
  // count PLUS the whole history (the audit's finding, 2026-11-12).
  if (measuredTokens < 0 || anchorRowId <= 0) return -1;
  long long total = measuredTokens;
  for (const auto& m : history)
    if (m.id > anchorRowId) total += estimateTokens(m.content);
  return total;
}

/// The minimum overflow worth a BLOCKING summarizer round-trip: a couple of
/// short lines cost more latency than the context they free (the Soul.pmod
/// economy rule). Shared by BOTH planners (the legacy one and the surface
/// one — the 2026-11-20 audit found the surface path paid the call for any
/// overflow). `/compact` always pays it (the operator asked explicitly).
inline constexpr int kMinSummarizeTokens = 1000;

/// TRUE when the overflow is worth a summarizer call: forced passes always
/// are; otherwise the overflow must clear the economy threshold.
inline bool summarizeWorthwhile(long long overflowTokens, bool force) {
  return force || overflowTokens >= kMinSummarizeTokens;
}

// Decide how to assemble this turn's history.
//
//   history               — full candidate set, OLDEST-FIRST (getHistory order)
//   maxContextTokens      — token budget. <= 0 disables compaction entirely
//                           (plan.needed == false, recent == history): callers
//                           then behave exactly as before this feature existed.
//   bufferTokens          — the free buffer below the window. <= 0 means
//                           "unset": the buffer is 15% of the window, or
//                           kCompactionReserveMin when the window is at least
//                           twice it. The compaction fires when the context
//                           crosses window - buffer (85% of a 262144 window).
//   keepTokens            — how many tokens of the NEWEST conversation stay
//                           VERBATIM beside the summary (opencode's
//                           `compaction.keep.tokens`). A token budget, not a
//                           row count: the tail starts at a user message so
//                           an assistant's tool calls stay with their
//                           results, and the newest message is always kept.
//   force                  — the /compact contract ("forces one pass"):
//                           summarize everything outside the keep-token tail
//                           regardless of the token estimate — the operator
//                           asked explicitly, so the trigger and the
//                           minimum-overflow economy check do not apply.
//                           Degenerate shapes still no-op honestly (empty
//                           history; everything inside the tail).
//   occupancyFloor         — the provider's MEASURED occupancy for this
//                           session (measuredOccupancy(): the last reported
//                           prompt_tokens + the rows appended since). The
//                           trigger compares max(estimate, floor): the
//                           estimate under-counts dense text by ~28%, so
//                           the provider's exact count must win when it is
//                           higher. < 0 (the default) = no measurement →
//                           the estimate alone, exactly as before.
//
// The trigger is opencode's shape (2026-11-11): the context crosses the
// window minus the free buffer. Below the ceiling, histories ship verbatim;
// a toSummarize side smaller than kMinSummarizeTokens is not worth an LLM
// call and also ships verbatim (compacting 3 short lines costs more latency
// than the context is worth) — UNLESS forced.
inline CompactionPlan planCompaction(const std::vector<CompactionMsg>& history,
                                     long long maxContextTokens,
                                     long long bufferTokens,
                                     long long keepTokens, bool force = false,
                                     long long occupancyFloor = -1) {
  CompactionPlan plan;
  plan.recent = history;  // default posture: verbatim, exactly as before
  if (maxContextTokens <= 0 || history.empty()) return plan;

  long long total = 0;
  for (const auto& m : history)
    total += estimateTokens(m.content) +
             static_cast<int>(m.role.size()) / 4 + 1;
  // THE MEASURED BASELINE (2026-10-31): the provider's own count of the
  // last request's prompt is exact; the chars/4 estimate above can be ~28%
  // low on dense text. The floor wins when it is higher — it is the
  // provider's word, not a guess.
  if (occupancyFloor > total) total = occupancyFloor;

  // THE TRIGGER (opencode's ceiling): the context crosses the window minus
  // the free buffer (15% of the window, 16000 minimum). No reserved-output
  // subtraction — the old shape fired at 68.75% of a 262144 window.
  const long long ceiling = compactionCeiling(maxContextTokens, bufferTokens);
  const bool triggered = force || total >= ceiling;
  if (!triggered) return plan;

  // THE TAIL (opencode's keep.tokens): a TOKEN budget, never a row count.
  // Walk back from the newest message while the cumulative estimate fits;
  // the newest message is ALWAYS kept, even when it alone exceeds the
  // budget (opencode's "always keep the newest one").
  std::size_t tailStart = history.size();
  long long tailTokens = 0;
  while (tailStart > 0) {
    const CompactionMsg& m = history[tailStart - 1];
    const long long cost = estimateTokens(m.content) +
                           static_cast<int>(m.role.size()) / 4 + 1;
    if (tailStart < history.size() && tailTokens + cost > keepTokens) break;
    tailTokens += cost;
    --tailStart;
  }
  // The tail starts at a USER message: if it would begin on an assistant
  // row (the model's own reply, or its tool call), move back to the
  // nearest preceding user row so the tail reads as a whole exchange
  // instead of starting mid-conversation. The move NEVER empties the
  // span: with the user row as the FIRST message there would be nothing
  // left to summarize and the compaction would silently stop happening
  // (the review's finding, 2026-11-12).
  if (tailStart < history.size() && history[tailStart].role != "user") {
    std::size_t back = tailStart;
    while (back > 0 && history[back - 1].role != "user") --back;
    if (back > 1) tailStart = back - 1;
  }
  if (tailStart == 0) return plan;  // everything is "recent" — nothing to give up
  const std::size_t cut = tailStart;

  int overflowTokens = 0;
  for (std::size_t i = 0; i < cut; ++i)
    overflowTokens += estimateTokens(history[i].content);

  // Not worth an LLM round-trip for a couple of short lines — unless the
  // pass was FORCED (/compact): the operator pays the round-trip on
  // purpose (flushing polluted/bloated history is worth it).
  if (!summarizeWorthwhile(overflowTokens, force)) return plan;

  plan.toSummarize.assign(history.begin(), history.begin() + cut);
  plan.recent.assign(history.begin() + cut, history.end());
  plan.needed = true;
  return plan;
}

/// The shape to ship after a compaction: the summary (ONE user-role
/// message, no row id — it is not a database row) followed by the tail,
/// unchanged. The caller prepends the system message and appends the
/// conversation's own tail (the in-turn exchanges) around it.
inline std::vector<CompactionMsg> composeCompactedShape(
    const std::vector<CompactionMsg>& tail, const std::string& summary) {
  std::vector<CompactionMsg> shape;
  shape.reserve(tail.size() + 1);
  shape.push_back({0, "user", summary});
  for (const auto& m : tail) shape.push_back(m);
  return shape;
}

/// The gate's per-turn attempt budget: a refused or failed compaction must
/// not cost a blocking summarizer round-trip on EVERY request of the turn
/// (the request object lives for the whole turn, so this is per turn).
inline constexpr int kCompactionAttemptBudget = 2;

inline bool compactionAttemptAllowed(int attempts, int budget) {
  return attempts < budget;
}

/// The verbatim tail's TOKEN budget: the configured keep (opencode's
/// `keep.tokens`) capped by the window's free space. The tail must fit
/// INSIDE the buffer, or the compaction frees nothing — with an 8K window
/// and a 15k tail, every message was "recent" and the compaction could
/// never fire (the live e2e, 2026-11-12). Half the buffer, so the summary
/// has room beside the tail.
inline long long compactionKeepTokens(long long window, long long bufferTokens) {
  if (window <= 0) return 0;
  const long long free = window - compactionCeiling(window, bufferTokens);
  if (free <= 0) return 0;
  // Never zero: a zero budget means "keep the newest row and summarize
  // everything else" — a posture change driven by a config value alone
  // (the audit's finding, 2026-11-12). One token still keeps the newest
  // message (the walk always keeps it) without inverting the shape.
  return std::max<long long>(1, std::min(kCompactionKeepTokens, free / 2));
}

/// The checkpoint's covers_id: the last DURABLE row the summary replaces.
/// A row id of 0 means "not a database row" (the system message, the
/// summary itself, an unpersisted in-turn message) — it is never claimed.
/// -1 when the span holds no durable row at all: a checkpoint that would
/// cover nothing is refused (it would ship the summary AND the whole
/// history, and the context would grow).
inline long long lastDurableRowId(const std::vector<CompactionMsg>& span) {
  long long last = -1;
  for (const auto& m : span)
    if (m.id > last) last = m.id;
  return last > 0 ? last : -1;
}

/// The compacted shape must fit UNDER the ceiling: the summary + the
/// verbatim tail. A summary that does not fit is refused — the shape would
/// still be over the ceiling, so the next request's gate would fire again
/// (a blocking summarizer round-trip per request) and the provider could
/// 400 in between. A ceiling of 0 means "unknown" → no check.
inline bool compactedShapeFits(long long summaryTokens, long long tailTokens,
                               long long ceiling) {
  if (ceiling <= 0) return true;
  return summaryTokens + tailTokens <= ceiling;
}

/// The compaction's span over the SURFACE (Phase 3): the oldest
/// conversation nodes, leaving the newest `keepTokens` worth verbatim.
///
/// `nodeTokens` holds each node's estimated size, and `nodeRoles` its
/// MODEL-VISIBLE role (index-aligned with `surface` ✓ — the caller reads
/// both out of the projection ✓).
///
/// THE BOUNDARY RULES ARE LOCAL (the 2026-12-13 live audit — see
/// `plans/reference-notes/compaction-span-user-boundary.md`):
///   1. the tail never starts on a tool result whose assistant is in the
///      span: the cut walks back over the tool run to the assistant that
///      owns it, so the pair (the call + its result) stays together;
///   2. the cut moves back ONE more row when the row right before it is a
///      `user` row — the tail then reads as one whole exchange (the
///      request + the replies).
///
/// WHY LOCAL (the live defect): the boundary rules may only move the cut
/// back to a boundary NEAR the token budget's cut. The old rule walked back
/// to the nearest `user` row ANYWHERE in the session — and an agentic loop
/// (a child lane's whole turn) has no `user` row inside it, so the cut
/// travelled to the session's first prompt row and the span collapsed to
/// the seed alone (868 tokens). The compaction then refused itself every
/// request ("the overflow is below the summarize threshold") while the
/// context sat at 98% of the window. opencode's `recentStart()` applies the
/// same "nearest user row" rule, but ITS surface carries a tool result as a
/// PART of the assistant message, so the nearest user row is always one
/// round away — the rule does not port verbatim.
///
/// The system node (the surface's first) is NEVER in the span: the
/// replacement must not shadow the stable prefix ✓.
inline std::vector<SurfaceNode> selectCompactionSpan(
    const std::vector<SurfaceNode>& surface,
    const std::vector<long long>& nodeTokens,
    const std::vector<std::string>& nodeRoles, long long keepTokens) {
  std::vector<SurfaceNode> span;
  if (surface.size() < 2) return span;  // the system node alone
  auto roleAt = [&](std::size_t i) -> const std::string& {
    static const std::string kEmpty;
    return i < nodeRoles.size() ? nodeRoles[i] : kEmpty;
  };
  // The tail: the newest nodes within the budget (the newest node is
  // always kept ✓ — the same rule the planner's tail follows ✓).
  std::size_t tailStart = surface.size();
  long long tailTokens = 0;
  while (tailStart > 1) {  // never past the system node ✓
    const long long cost =
        tailStart < nodeTokens.size() ? nodeTokens[tailStart - 1] : 0;
    if (tailStart < surface.size() && tailTokens + cost > keepTokens) break;
    tailTokens += cost;
    --tailStart;
  }
  // RULE 1: never split an assistant from its tool results — the cut walks
  // back over the tool run to the assistant that owns the results (the
  // walk is over ONE tool run, so it stays local ✓).
  while (tailStart > 1 && roleAt(tailStart) == "tool") --tailStart;
  // RULE 2: the whole-exchange preference — the row right before the cut
  // is a `user` row → the cut moves back ONE row, so the tail reads as
  // [user, assistant, results] instead of starting mid-exchange. The move
  // is ONE row by contract ✓ (the unbounded search is what collapsed the
  // child's span ✓). `tailStart > 2` keeps the span non-empty ✓ (moving to
  // 2 would leave the seed as the only summarizable node ✓; moving to 1
  // would empty the span ✓).
  if (tailStart > 2 && roleAt(tailStart - 1) == "user") --tailStart;
  if (tailStart <= 1) return span;  // no safe boundary — refuse the pass
  // The span: everything between the system node and the tail.
  for (std::size_t i = 1; i < tailStart; ++i) span.push_back(surface[i]);
  return span;
}

/// THE TEMPLATE VALIDATION (the 2026-12-27 echo fix): does the summary FILL
/// the contract's structure? True iff some line starts with "## " (a markdown
/// section heading — the shape buildCompactionPrompt demands). The LIVE echo
/// (the summarizer copied a conversation message — 166 tokens replacing
/// 779K, log :1190) carries none → the caller's nudge retry fires ✓; a
/// second unstructured reply is refused (the previous shape ships ✓).
/// LENIENT by design: ANY "## " heading counts (a fixture heading passes
/// ✓); "###" subsections alone do NOT (the template demands the ##).
inline bool summaryLooksStructured(const std::string& summary) {
  std::size_t pos = 0;
  while (pos <= summary.size()) {
    const std::size_t nl = summary.find('\n', pos);
    const std::string line =
        summary.substr(pos, nl == std::string::npos ? std::string::npos
                                                    : nl - pos);
    if (line.rfind("## ", 0) == 0) return true;
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return false;
}

/// The NUDGE (opencode parity — compaction.ts:248-249): the retry
/// instruction carried when the first reply did not fill the template.
inline const char* const kCompactionNudge =
    "The previous response did not fill in the required summary template. "
    "Do not call tools. Return the summary as text using the exact section "
    "headings from the template.";

/// THE SUMMARIZER'S SYSTEM PROMPT (the 2026-12-27 contradiction fix, Task
/// 2): the user message (buildCompactionPrompt) carries the structured-
/// markdown contract; the system prompt must MATCH it — the system prompt
/// OUTRANKS the user message, so the old default ("concise plain prose")
/// contradicted the contract and produced flat (and, in the live incident,
/// echoed) output. Compaction is the ONLY default-system caller of
/// generateRaw ✓ (the memory distiller always passes its own ✓).
inline const char* const kCompactionSystemPrompt =
    "You are the compaction summarizer for an agent session. You output ONLY "
    "the structured Markdown summary the user message specifies — the exact "
    "## section headings and terse bullets. You never substitute prose "
    "paragraphs for the template, never repeat or quote the conversation "
    "back, never add commentary, and never output JSON.";

// Build the summarizer payload: chronological transcript + instructions.
//
// THE OUTPUT CONTRACT (opencode parity — the 2026-12-13 live audit): the
// summary is a STRUCTURED MARKDOWN document, not plain prose. opencode's
// summarizer prompt (`packages/core/src/session/compaction.ts`) demands the
// section headings below, and its checkpoint carries the same markdown.
//
// WHY (the live report: "the compaction summary is not colored/highlighted
// like opencode — it just looks like formatted bolded text"): the old
// contract said "plain prose … no markdown headers", so the summary carried
// NO markdown at all — there was nothing for the markdown renderer to color,
// and the body painted as flat text. The prompt is the other half of the
// rendering fix: the summary must ASK for the structure the UI paints.
//
// No JSON (the call ships no response_format — the envelope habits stay
// banned, and the caller refuses a JSON-looking summary anyway ✓).
inline std::string buildCompactionPrompt(
    const std::vector<CompactionMsg>& toSummarize,
    const std::string& prevSummary = "") {
  std::string body =
      "Summarize the following conversation excerpt for an agent that will "
      "continue working in the same session with no other record of it.\n"
      // THE ANTI-ECHO LEAD (opencode compaction.ts:217 — the 2026-12-27
      // live incident WAS an echo: a copied conversation message). The
      // instructions the assistant was GIVEN are not conversation to
      // carry; the next agent receives them separately ✓.
      "Summarize only what the user and the assistant said and did. Leave "
      "out instructions and setup the assistant was given rather than told "
      "by the user: repository conventions, instruction files such as "
      "AGENTS.md, and environment details like this session's ID. The next "
      "agent receives current versions of all of these separately.\n"
      "Preserve: decisions made, facts stated, who said what, "
      "links/paths/numbers, open questions and unfinished threads.\n"
      "Drop: greetings, small talk, tool mechanics.\n"
      "No JSON, no commentary.\n\n"
      "You MUST summarize the conversation below into a structured summary "
      "that will be given to another agent to resume the work. Use this "
      "Markdown format (you may omit sections that aren't applicable):\n\n"
      "## Objective\n"
      "- [one or two brief sentences describing what the user is trying to "
      "accomplish]\n\n"
      "## Requirements\n"
      "- [constraints, preferences, requirements, and scope boundaries "
      "stated by the user, or \"(none)\"]\n\n"
      "## Decisions\n"
      "- [decisions already made and why, or \"(none)\"]\n\n"
      "## Work State\n"
      "Break the objective into smaller goals and report which are "
      "completed, which are being worked on, and which are blocked.\n"
      "### Completed\n"
      "- [goals that have been completed; otherwise \"(none)\"]\n\n"
      "### Active\n"
      "- [goals currently being worked on; otherwise \"(none)\"]\n\n"
      "### Blocked\n"
      "- [anything blocking progress, and why; otherwise \"(none)\"]\n\n"
      "## Next Move\n"
      "1. [ordered list of next actions, or \"(none)\"]\n\n"
      "## Relevant Files\n"
      // THE FILE-LIST RULE (opencode compaction.ts:200 — the enrichment:
      // bounded 15, most important first, outside-cwd included; a bare
      // bullet invites a list of EVERY file touched ✓).
      "List the files and directories, other than the current working "
      "directory, that another agent would need to open to continue this "
      "work. Include at most 15, most important first. Do not list every "
      "file that was read or changed. Include paths outside the current "
      "working directory when relevant. If none, write \"(none)\".\n"
      "- `[file or directory path]`: [brief reason it matters]\n\n"
      "## Important Context\n"
      "- [facts the next agent cannot continue without and cannot easily "
      "find on its own; or \"(none)\"]\n\n"
      "Rules:\n"
      "- Keep each section concise. Use terse, single-line bullets, not "
      "prose paragraphs or nested lists.\n"
      "- Prefer short references over detailed restatement.\n"
      "- Preserve exact file paths, symbols, commands, error strings, URLs, "
      "and identifiers.\n"
      // THE WORKFLOW-STATE RULE (opencode compaction.ts:212): the git/ship
      // state is consequential context the next agent cannot rederive ✓.
      "- Preserve consequential workflow state, including whether changes "
      "are uncommitted, committed, pushed, under review, or merged.\n"
      "- Carry forward only user questions or requests that remain "
      "unanswered or require further action.\n"
      "- Do not mention the summary process or that context was compacted.\n"
      "- Return only the structured summary in the requested format. Do not "
      "include a preamble, explanation, or other commentary.\n\n";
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
