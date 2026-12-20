// The session export (2026-11-13): markdown for humans, JSON for machines.
#include "core/session_export.h"

#include "core/json_util.h"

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
  rapidjson::Document root;
  root.SetObject();
  auto& alloc = root.GetAllocator();
  rapidjson::Value session(rapidjson::kObjectType);
  session.AddMember("id", makeString(sessionId, alloc), alloc);
  session.AddMember("title", makeString(title, alloc), alloc);
  root.AddMember("session", session, alloc);
  rapidjson::Value surface(rapidjson::kArrayType);
  for (const auto& m : projectForExport(events)) {
    if (m.role == "system") continue;
    rapidjson::Value entry(rapidjson::kObjectType);
    entry.AddMember("role", makeString(m.role, alloc), alloc);
    entry.AddMember("content", makeString(m.content, alloc), alloc);
    if (!m.toolCallId.empty())
      entry.AddMember("toolCallId", makeString(m.toolCallId, alloc), alloc);
    if (!m.name.empty())
      entry.AddMember("name", makeString(m.name, alloc), alloc);
    surface.PushBack(entry, alloc);
  }
  root.AddMember("surface", surface, alloc);
  rapidjson::Value raw(rapidjson::kArrayType);
  for (const auto& e : events) {
    rapidjson::Value entry(rapidjson::kObjectType);
    entry.AddMember("seq", makeInt64(e.seq), alloc);
    entry.AddMember("type", makeString(e.type, alloc), alloc);
    entry.AddMember("ts", makeInt64(e.ts), alloc);
    entry.AddMember("data", makeString(e.data, alloc), alloc);
    raw.PushBack(entry, alloc);
  }
  root.AddMember("events", raw, alloc);
  return serializeJsonPretty(root);
}

}  // namespace nexus
