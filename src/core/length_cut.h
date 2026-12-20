#ifndef NEXUS_LENGTH_CUT_H
#define NEXUS_LENGTH_CUT_H

/**
 * The length-cut surfacing contract — header-only pure logic (no JSON
 * library, no client state) following the envelope_text.h / tool_call_parse.h
 * pattern so tests/test_length_cut.cpp pins it without linking
 * LlamaClient (2026-10-19 plan A.3, step 3).
 *
 * The async engine auto-continues finish_reason=="length" cuts in-turn
 * (bounded at 3). When the continuation budget is EXHAUSTED the old
 * behavior was silent: join the partials, parse, accept — the operator
 * never learned the reply was cut mid-flight (the 2026-10-19 turn-death
 * aggravator: bodies grew to 283K chars and finish_reason was never
 * surfaced). These helpers decide exhaustion and produce the ONE honest
 * message. The engine keeps shipping the joined partial (cut text is
 * REAL content — never replaced by an error envelope) and fires the
 * message as an Info row + WARN log.
 */

#include <string>

namespace nexus {

/// True when a token-limit cut cannot be auto-continued: the cut flag
/// holds (finish_reason=="length", or a stream that died before [DONE])
/// AND the continuation budget (default 3 — the engine's bound in
/// llama_client.cpp ParsingReply) is fully spent.
inline bool lengthCutExhausted(const std::string& finishReason,
                               bool cutWithoutDone, int continuationCount,
                               int maxContinuations = 3) {
  const bool cut = finishReason == "length" || cutWithoutDone;
  return cut && continuationCount >= maxContinuations;
}

/// The honest operator-facing message for a budget-exhausted cut.
/// `passes` is the continuation count actually spent (the engine's
/// continuationCount). Thread-safety: pure; callable from any thread.
inline std::string lengthCutExhaustedMessage(int passes) {
  return "Reply cut by the max_tokens limit after " +
         std::to_string(passes) +
         " in-turn continuations — raise inference.max_tokens (the text "
         "below may be incomplete)";
}

}  // namespace nexus

#endif  // NEXUS_LENGTH_CUT_H
