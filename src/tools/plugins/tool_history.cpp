// history tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
//
// Serve-mode contract (the IRC-bot MCP bridge, 2026-11-01): an external MCP
// client reads the SAME SQLite conversation history the TUI writes. Read-only
// by construction — this plugin only calls ContextManager read APIs
// (listSessions / getHistory); it never writes. The serve path opens the DB
// in the host (main.cpp --mcp-serve) and hands this plugin the shared
// ContextManager through tool_set_context_manager.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "core/context_manager.h"
#include "core/session_fold.h"
#include "core/session_projection.h"

#include <algorithm>
#include <cstdio>

#include <json/json.h>

namespace {

using namespace nexus;
std::shared_ptr<nexus::ContextManager> g_ctx;

/// One history message rendered as a bounded plain-text block:
/// `[<rowid>] <role>: <content>` with tool-call linkage noted. Long bodies
/// are head+tail trimmed IN-BAND (the caller can re-read with a bigger
/// limit); never silently dropped.
std::string renderMessage(const std::string& role, const std::string& body,
                           std::size_t cap) {
  std::string text = body;
  if (text.size() > cap) {
    const std::size_t head = cap * 3 / 4;
    const std::size_t tail = cap - head;
    text = text.substr(0, head) + "\n…[" +
           std::to_string(body.size() - cap) + " bytes trimmed]…\n" +
           body.substr(body.size() - tail);
  }
  std::string out = role + ": " + text;
  out += "\n";
  return out;
}

std::string executeHistory(const Json::Value& args) {
  if (!g_ctx) return "Error: no persistence layer";
  const std::string action =
      args.isMember("action") && args["action"].isString()
          ? args["action"].asString() : "recent";
  const std::string sessionArg =
      args.isMember("session") && args["session"].isString()
          ? args["session"].asString() : std::string();
  int limit = 20;
  if (args.isMember("limit") && args["limit"].isInt())
    limit = args["limit"].asInt();
  limit = std::max(1, std::min(limit, 200));

  if (action == "sessions") {
    auto sessions = g_ctx->listSessions();
    if (sessions.empty()) return "(no sessions)";
    // Newest first (the caller usually wants the live session), bounded.
    std::sort(sessions.begin(), sessions.end(),
              [](const auto& a, const auto& b) { return a.lastUsed > b.lastUsed; });
    std::string out;
    const std::size_t kMax = 40;
    for (std::size_t i = 0; i < sessions.size() && i < kMax; ++i) {
      // The id + the TITLE (the untitled label falls back to the id ✓).
      out += sessions[i].id;
      if (!sessions[i].title.empty()) out += "  (" + sessions[i].title + ")";
      out += "\t" + std::to_string(sessions[i].lastUsed) + "\n";
    }
    if (sessions.size() > kMax)
      out += "…(" + std::to_string(sessions.size() - kMax) +
             " older sessions omitted; pass session=<id> to read one)\n";
    return out;
  }

  if (action == "recent") {
    std::string session = sessionArg;
    if (session.empty()) {
      // Default = the most recent session: the one the TUI is writing.
      auto sessions = g_ctx->listSessions();
      if (sessions.empty()) return "(no sessions)";
      session = std::max_element(
                    sessions.begin(), sessions.end(),
                    [](const auto& a, const auto& b) {
                      return a.lastUsed < b.lastUsed;
                    })
                    ->id;
    }
    // THE SURFACE (2026-11-13): the model's own view of the session ✓ —
    // the typed log's fold, projected ✓ (the legacy table is not a source
    // anymore ✓).
    const auto events = g_ctx->getEvents(session);
    if (events.empty())
      return "(no history for session '" + session + "')";
    const auto folded = nexus::foldSession(events);
    if (!folded.ok)
      return "(the session log could not be folded: " + folded.error + ")";
    auto rows = nexus::projectSurface(folded);
    // The system node is the agent's own prefix ✓ — not transcript ✓.
    rows.erase(std::remove_if(rows.begin(), rows.end(),
                              [](const nexus::ProjectedMessage& m) {
                                return m.role == "system";
                              }),
               rows.end());
    if (rows.empty()) return "(no history for session '" + session + "')";
    // The newest N (the tail is what the caller wants ✓).
    if ((int)rows.size() > limit)
      rows.erase(rows.begin(), rows.end() - limit);
    std::string out = "session " + session + " — last " +
                      std::to_string(rows.size()) + " message(s):\n";
    const std::size_t kPerMsgCap = 4096;  // head+tail per message, in-band
    for (const auto& m : rows)
      out += renderMessage(m.role, m.content, kPerMsgCap);
    return out;
  }

  return "Error: unknown action " + action + " (use sessions|recent)";
}

}  // namespace

extern "C" void tool_set_context_manager(std::shared_ptr<nexus::ContextManager> ctx) {
  g_ctx = std::move(ctx);
}
extern "C" std::string tool_execute(const Json::Value& args) {
  return executeHistory(args);
}
