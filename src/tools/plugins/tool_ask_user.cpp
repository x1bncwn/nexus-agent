// ask_user tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"

#include <cstring>

#include <json/json.h>

namespace {

using namespace nexus;
// The ask channel is installed by the Agent at startup
// (tool_set_ask_handler). A missing handler answers "" so the model sees
// "(no answer)" instead of stalling — the no-UI-registered case.
NexusToolAskFn g_ask = nullptr;
void* g_askUserData = nullptr;

std::string executeAsk(const Json::Value& args) {
  const std::string q =
      (args.isMember("question") && args["question"].isString())
          ? args["question"].asString() : std::string();
  if (q.empty()) return "Error: empty question";
  // Error:-prefixed per the model-facing failure convention: this fires
  // only when no ask handler is seeded — MCP serve mode (no TUI), where
  // ask_user must surface as a tool error, not a phantom "answer".
  if (!g_ask)
    return "Error: no user interface registered — ask_user is unavailable "
           "in this mode";
  char buf[4096];
  int rc = g_ask(q.c_str(), buf, sizeof(buf), g_askUserData);
  if (rc != 0 || buf[0] == '\0') return "(no answer)";
  return buf;
}

}  // namespace

extern "C" void tool_set_ask_handler(NexusToolAskFn fn, void* userData) {
  g_ask = fn;
  g_askUserData = userData;
}
extern "C" std::string tool_execute(const Json::Value& args) {
  return executeAsk(args);
}
