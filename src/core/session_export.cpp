// The session export (2026-11-13): markdown for humans, JSON for machines.
#include "core/session_export.h"

#include <json/json.h>

#include <sstream>

#include "core/session_projection.h"

namespace nexus {

namespace {

/// The heading the human export uses: the title, or the id when the
/// session is untitled ✓ (opencode's fallback label ✓).
std::string exportHeading(const std::string& title,
                           const std::string& sessionId) {
  return title.empty() ? sessionId : title;
}

/// The section heading for a projected role ✓ ("## User" / "## Assistant"
/// / "## Tool" ✓ — opencode's shape ✓).
std::string sectionHeading(const std::string& role) {
  if (role == "assistant") return "## Assistant";
  if (role == "tool") return "## Tool";
  if (role == "developer") return "## Environment";
  return "## User";
}

/// The projected messages of the session ✓ (the surface the model saw ✓).
std::vector<ProjectedMessage> projectForExport(
    const std::vector<SessionEvent>& events) {
  const FoldResult folded = foldSession(events);
  if (!folded.ok) return {};
  return projectSurface(folded);
}

}  // namespace

std::string exportSessionMarkdown(const std::vector<SessionEvent>& events,
                                  const std::string& title,
                                  const std::string& sessionId) {
  std::string out = "# " + exportHeading(title, sessionId) + "\n\n";
  out += "**Session ID:** " + sessionId + "\n\n";
  for (const auto& m : projectForExport(events)) {
    // THE SYSTEM PREFIX IS NOT TRANSCRIPT ✓ (the agent's own prompt ✓).
    if (m.role == "system") continue;
    const std::string heading = sectionHeading(m.role);
    if (out.size() < 2 || out.compare(out.size() - 2, 2, "\n\n") != 0)
      out += "\n";
    out += heading + "\n\n" + m.content + "\n\n";
  }
  return out;
}

std::string exportSessionJson(const std::vector<SessionEvent>& events,
                              const std::string& title,
                              const std::string& sessionId) {
  Json::Value root;
  root["session"]["id"] = sessionId;
  root["session"]["title"] = title;
  Json::Value surface(Json::arrayValue);
  for (const auto& m : projectForExport(events)) {
    if (m.role == "system") continue;
    Json::Value entry;
    entry["role"] = m.role;
    entry["content"] = m.content;
    if (!m.toolCallId.empty()) entry["toolCallId"] = m.toolCallId;
    if (!m.name.empty()) entry["name"] = m.name;
    surface.append(entry);
  }
  root["surface"] = surface;
  Json::Value raw(Json::arrayValue);
  for (const auto& e : events) {
    Json::Value entry;
    entry["seq"] = Json::Int64(e.seq);
    entry["type"] = e.type;
    entry["ts"] = Json::Int64(e.ts);
    entry["data"] = e.data;
    raw.append(entry);
  }
  root["events"] = raw;
  Json::StreamWriterBuilder wb;
  wb["indentation"] = "  ";
  return Json::writeString(wb, root);
}

}  // namespace nexus
