#ifndef NEXUS_SESSION_BACKFILL_H
#define NEXUS_SESSION_BACKFILL_H

/** @file session_backfill.h
 *  @brief The legacy conversation_history rows -> the typed event log.
 *
 *  The typed log (core/session_fold.h) becomes the session's durable
 *  record in Phase 2. The LEGACY table is its source: the rows are read
 *  (never modified) and emitted as the vocabulary's events, so a session
 *  that predates the log keeps working.
 *
 *  The backfill is IDEMPOTENT: a session that already has events is left
 *  alone. The rows a durable checkpoint already covers are NOT re-emitted
 *  (the checkpoint stays the shape until Phase 3's compaction replaces it).
 */

#include <string>

#include "core/context_manager.h"

namespace nexus {

/// What a backfill did.
struct BackfillResult {
  long long events = 0;   ///< the events appended
  long long sessions = 0;  ///< the sessions touched
  bool ok = true;
  std::string error;
};

/// Backfill one session's legacy rows into the typed log. No-op when the
/// session already has events ✓ (idempotent ✓).
BackfillResult backfillSession(ContextManager& ctx, const std::string& sessionId);

}  // namespace nexus

#endif  // NEXUS_SESSION_BACKFILL_H
