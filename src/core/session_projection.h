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

#include "core/session_fold.h"

namespace nexus {

/// One message the request ships.
struct ProjectedMessage {
  long long seq = 0;      ///< the log event it came from ✓
  std::string role;       ///< "system" | "developer" | "user" | "assistant" | "tool"
  std::string content;    ///< the message's text
  std::string toolCallId; ///< the call this result answers (the pairing ✓)
  std::string name;       ///< the tool's name (the pairing ✓)
  std::string toolCalls;  ///< the assistant's tool-call entries (JSON)
};

/// The surface's nodes -> the provider's messages, in order.
std::vector<ProjectedMessage> projectSurface(const FoldResult& fold);

}  // namespace nexus

#endif  // NEXUS_SESSION_PROJECTION_H
