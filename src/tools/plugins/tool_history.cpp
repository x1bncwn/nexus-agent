// history tool plugin — reads the SESSION's typed event log so the model
// can read back its own history. The projection truncates tool results and
// the typed log is the only complete record — without this tool the model
// cannot read back what it did. Agent-only (not in child-tools.json).
//
// THE ONLY tool path is dynamic (tool_abi.h + tools/tools.json;
// qt-irc-test tool_manager port). Schema and description live in
// tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "core/context_manager.h"
#include "core/tool_output.h"

#include <cstddef>
#include <string>
#include <vector>

namespace {

using namespace nexus;

// The injected context store — published/consumed through the atomic
// helpers (the plugin-global race; tool_abi.h). The PluginOwner type has
// NO operator->, so a call straight through the injected owner does not
// compile (the trap is a compile error, not a runtime race).
nexus::PluginOwner<nexus::ContextManager> g_ctx;

/// Format one typed event as a single display line.
std::string formatEvent(const SessionEvent& ev) {
  std::string preview = ev.data;
  if (preview.size() > 120) preview = preview.substr(0, 120) + "…";
  return "[" + std::to_string(ev.seq) + "] " + ev.type + " " + preview + "\n";
}

}  // namespace

extern "C" void tool_set_context_manager(std::shared_ptr<nexus::ContextManager> ctx) {
  g_ctx.publish(std::move(ctx));
}

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  auto ctx = g_ctx.acquire();
  if (!ctx) return "Error: no persistence layer";

  const std::string sessionId = getString(args, "session");
  if (sessionId.empty()) return "Error: history needs a session id";

  long long fromSeq = 0;
  if (args.HasMember("from_seq") && args["from_seq"].IsNumber())
    fromSeq = args["from_seq"].GetInt64();

  int limit = 0;
  if (args.HasMember("limit") && args["limit"].IsNumber())
    limit = args["limit"].GetInt();

  auto events = ctx->getEvents(sessionId, fromSeq, limit);

  std::string out;
  std::size_t totalBytes = 0;
  for (const auto& ev : events) {
    std::string line = formatEvent(ev);
    totalBytes += line.size();
    out += line;
  }

  // Bound to the tool_output cap (16 KiB / 1000 lines) + delivery line on
  // truncation (the REA contract). The model can page the rest via a later
  // history call with from_seq set past the last shown seq.
  ToolOutputLimits limits;
  if (tool_output_detail::overLimits(out, limits.maxBytes, limits.maxLines)) {
    out = tool_output_detail::cutText(out, limits.maxBytes, limits.maxLines);
    out += tool_output_detail::truncationMarker(out.size(), totalBytes);
  }

  return out;
}
