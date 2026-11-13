// The typed session log's BACKFILL (Phase 2, 2026-11-12): the legacy
// conversation_history rows become typed events.
//
// The legacy table is the backfill's SOURCE (never modified): the rows are
// read oldest-first and emitted as the vocabulary's events. A session that
// already has events is left alone (the backfill is idempotent), and the
// rows a durable checkpoint already covers are NOT re-emitted — the
// checkpoint stays the shape until Phase 3's compaction replaces it.
#include "core/session_backfill.h"

#include <json/json.h>

#include "core/context_compaction.h"
#include "core/session_fold.h"

namespace nexus {

namespace {

/// The event payload's JSON (compact — the log's rows are folded, not
/// displayed).
std::string writeJson(const Json::Value& v) {
  Json::StreamWriterBuilder w;
  w["indentation"] = "";
  return Json::writeString(w, v);
}

/// Is this legacy row the FOLDED tool results (a user row that carries a
/// tool round)? The same marker the tool-result pruner recognizes ✓.
bool isFoldedToolResult(const Message& row) {
  return row.role == "user" &&
         row.content.rfind("Tool results:", 0) == 0;
}

}  // namespace

BackfillResult backfillSession(ContextManager& ctx,
                                const std::string& sessionId) {
  BackfillResult result;
  if (sessionId.empty()) {
    result.ok = false;
    result.error = "no session id";
    return result;
  }
  // IDEMPOTENT: a session that already has events is left alone ✓.
  if (!ctx.getEvents(sessionId, 0, 1).empty()) return result;

  // The durable checkpoint's cover: the rows it already replaced are NOT
  // re-emitted (the checkpoint stays the shape until Phase 3's replacement
  // lands on the fold).
  ContextManager::CompactionRow ckpt;
  const bool haveCkpt = ctx.latestCompaction(sessionId, ckpt);

  // The legacy rows (oldest-first ✓).
  const auto history = ctx.getHistory(sessionId, kHistoryFetchRows);
  // The checkpoint's summary is part of the shape: the rows it covers are
  // not re-emitted, but the summary ITSELF ships (the framed checkpoint
  // message, exactly as the legacy path built it ✓). It goes first — it
  // stands in for the rows it replaces ✓.
  if (haveCkpt) {
    Json::Value body;
    body["role"] = "user";
    body["message"]["content"] = nexus::checkpointMessage(ckpt.summary);
    ctx.appendEvent(sessionId, "user/message", surfacePayload(writeJson(body)));
    ++result.events;
  }
  for (const auto& row : history) {
    if (haveCkpt && row.id <= ckpt.coversId) continue;
    Json::Value body;
    if (isFoldedToolResult(row)) {
      // The folded tool results: the type says what they are ✓ (the
      // native pairing — role=tool with its call id — lands with Phase 3).
      body["message"]["role"] = "tool";
      body["message"]["toolCallId"] = "";
      body["message"]["content"] = row.content;
      ctx.appendEvent(sessionId, "tool/result", surfacePayload(writeJson(body)));
    } else if (row.role == "assistant") {
      body["role"] = "assistant";
      body["message"]["content"] = row.content;
      ctx.appendEvent(sessionId, "assistant/message",
                      surfacePayload(writeJson(body)));
    } else {
      body["role"] = "user";
      body["message"]["content"] = row.content;
      ctx.appendEvent(sessionId, "user/message", surfacePayload(writeJson(body)));
    }
    ++result.events;
  }
  if (result.events > 0) ++result.sessions;
  return result;
}

}  // namespace nexus
