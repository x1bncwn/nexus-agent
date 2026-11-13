#ifndef NEXUS_SESSION_FOLD_H
#define NEXUS_SESSION_FOLD_H

/** @file session_fold.h
 *  @brief The typed session log's event shape, and the FOLD that turns the
 *         log into the model-visible surface.
 *
 *  The session's durable record becomes a TYPED EVENT LOG (dsh's
 *  `SessionEventMap`): one row per event, append-only, with the seqs
 *  contiguous per session. The model's context is a FOLD over that log
 *  (the surface) — not a table of rows.
 *
 *  This header is dependency-free on purpose: the fold is pure logic (the
 *  same seam as `context_compaction.h`), so it can be unit-tested without
 *  SQLite and without jsoncpp. The ContextManager includes it for the
 *  event shape and hands the fold plain rows.
 */

#include <string>
#include <vector>

namespace nexus {

/// One typed event: the log's row.
///
/// `seq` is contiguous per session, starting at 0 (dsh's `SessionSeq`).
/// `type` is the vocabulary's type (e.g. "user/message", "tool/result").
/// `data` is the kind-specific JSON payload.
/// `ts` is the epoch milliseconds.
struct SessionEvent {
  long long seq = 0;
  std::string type;
  std::string data;
  long long ts = 0;
};

}  // namespace nexus

#endif  // NEXUS_SESSION_FOLD_H
