#ifndef NEXUS_SESSION_EXPORT_H
#define NEXUS_SESSION_EXPORT_H

/** @file session_export.h
 *  @brief The session EXPORT: markdown for humans, JSON for machines.
 *
 *  The export reads the FOLD (the surface ✓) — the exported transcript is
 *  what the MODEL saw ✓, not the raw log's plumbing ✓ (the request
 *  headers, the turn markers and the compaction brackets are the agent's
 *  internals ✓).
 *
 *  opencode parity (`packages/tui/src/routes/session/index.tsx:3752-3782`):
 *  the markdown export is `# <title>` / `**Session ID:**` / `## User` /
 *  `## Assistant` / `## Shell` sections ✓. The JSON export is the machine
 *  shape (the session's info + the messages ✓ — ours adds the raw typed
 *  log ✓ so the export is a complete record ✓).
 */

#include <string>
#include <vector>

#include "core/session_fold.h"

namespace nexus {

/// The markdown export ✓ (the human shape ✓).
///
/// `title` empty → the session id is the heading ✓ (the untitled label
/// ✓). The system node is skipped ✓ (the agent's own prefix ✓).
std::string exportSessionMarkdown(const std::vector<SessionEvent>& events,
                                  const std::string& title,
                                  const std::string& sessionId);

/// The JSON export ✓ (the machine shape ✓): the session's info, the
/// surface the model saw, and the raw typed log ✓.
std::string exportSessionJson(const std::vector<SessionEvent>& events,
                              const std::string& title,
                              const std::string& sessionId);

}  // namespace nexus

#endif  // NEXUS_SESSION_EXPORT_H
