// ask_user tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"

#include <atomic>
#include <cstring>

#include "core/json_util.h"

namespace {

using namespace nexus;
// The ask handler is published on the UI thread (tool_set_ask_handler /
// ToolManager::pushStateToPlugins) and consumed on the worker thread
// (tool_execute). Publish/consume ATOMICALLY as a (fn, userData) pair so a
// consumer never observes a mismatched pair straddling two publishes — the
// C1 use-after-free / torn-read race (the other eight plugin collaborators
// already use PluginOwner<T>; function pointers need an atomic pair instead).
struct AskHandlerSlot {
  NexusToolAskFn fn = nullptr;
  void* userData = nullptr;
};
std::atomic<AskHandlerSlot> g_askSlot{AskHandlerSlot{}};

std::string executeAsk(const rapidjson::Value& args) {
  const std::string q = getString(args, "question");
  if (q.empty()) return "Error: empty question";
  // Atomic snapshot: the copy holds fn + userData from a SINGLE publish,
  // so the call can never observe a torn or mismatched pair.
  const AskHandlerSlot h = g_askSlot.load();
  // Error:-prefixed per the model-facing failure convention: this fires
  // only when no ask handler is seeded — MCP serve mode (no TUI), where
  // ask_user must surface as a tool error, not a phantom "answer".
  if (!h.fn)
    return "Error: no user interface registered — ask_user is unavailable "
           "in this mode";
  char buf[4096];
  int rc = h.fn(q.c_str(), buf, sizeof(buf), h.userData);
  if (rc != 0 || buf[0] == '\0') return "(no answer)";
  return buf;
}

}  // namespace

extern "C" void tool_set_ask_handler(NexusToolAskFn fn, void* userData) {
  g_askSlot.store(AskHandlerSlot{fn, userData});
}
extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return executeAsk(args);
}
