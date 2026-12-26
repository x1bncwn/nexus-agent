#ifndef NEXUS_SESSION_PROJECTION_H
#define NEXUS_SESSION_PROJECTION_H

/** @file session_projection.h
 *  @brief The surface -> the provider's messages.
 *
 *  The fold gives the model-visible surface (the ordered nodes); the
 *  projection maps it to the messages the request ships.
 *
 *  The mapping (the spec's table):
 *    - system/message (node 0)   -> the system message (the STABLE PREFIX:
 *      never compacted, never pruned)
 *    - developer/message         -> a developer message
 *    - user/message              -> a user message
 *    - assistant/message         -> an assistant message
 *    - tool/result               -> the tool result. INTERIM (Phase 2): it
 *      rides as the FOLDED user row the legacy rows carried; Phase 3's
 *      native pairing makes it a `role=tool` message with its call id.
 */

#include <string>
#include <vector>

#include "core/assistant_reply.h"
#include "core/session_fold.h"

namespace nexus {

/// One message the request ships.
struct ProjectedMessage {
  long long seq = 0;      ///< the log event it came from ✓
  std::string role;       ///< "system" | "developer" | "user" | "assistant" | "tool"
  std::string content;    ///< the message's text
  std::string toolCallId; ///< the call this result answers (the pairing ✓)
  std::string name;       ///< the tool's name (the pairing ✓)
  /// The assistant's tool calls, TYPED (parsed once from the log's
  /// toolCall blocks by projectSurface) — the same ToolCall the live
  /// round executes, so the request writer is shared with it.
  std::vector<nexus::ToolCall> toolCalls;

  /// The assistant's REASONING (2026-12-26 reasoning mirror, Task 3): the
  /// typed log's assistant/message event carries it as a top-level
  /// `reasoning` member — turn-atomic (one event holds the turn's reasoning
  /// + content + calls). Legacy events (pre-2026-12-26) lack the member →
  /// EMPTY (the resumed-pre-migration pin). This field PLUMBS the reasoning
  /// to the replay writer; the wire carriage is universal (the operator's
  /// 2026-12-26 ruling) — the history writers emit reasoning_content.
  std::string reasoning;

  /// The SEED HANDOFF's identity (2026-11-19 — the single child path): the
  /// seed event's payload carries the handoff's descriptor ✓ — the format
  /// id ✓, the fact count ✓, whether the parent's checkpoint rode along ✓,
  /// and the digest ✓ — and the projection LIFTS it here ✓ (STRUCTURED ✓ —
  /// never matched out of the message's text ✓). Empty on every message
  /// that is not the seed ✓.
  std::string seedFormat;
  long long seedFacts = 0;
  bool seedHasCheckpoint = false;
  std::string seedDigest;
};

/// The surface's nodes -> the provider's messages, in order.
std::vector<ProjectedMessage> projectSurface(const FoldResult& fold);

}  // namespace nexus

#endif  // NEXUS_SESSION_PROJECTION_H
