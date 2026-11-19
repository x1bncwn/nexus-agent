// remember tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"
#include "schema_helpers.h"
#include "core/context_manager.h"

#include <cstring>

#include <json/json.h>

namespace {

using namespace nexus;
std::shared_ptr<nexus::ContextManager> g_ctx;

std::string executeRemember(const Json::Value& args) {
  if (!g_ctx) return "Error: no persistence layer";
  const std::string action =
      args.isMember("action") && args["action"].isString()
          ? args["action"].asString() : "list";
  const std::string key =
      args.isMember("key") && args["key"].isString()
          ? args["key"].asString() : std::string();
  const std::string value =
      args.isMember("value") && args["value"].isString()
          ? args["value"].asString() : std::string();
  const std::string scope =
      (args.isMember("scope") && args["scope"].isString() &&
       !args["scope"].asString().empty())
          ? args["scope"].asString() : std::string("main");
  if (action == "set") {
    if (key.empty() || value.empty()) return "Error: set needs key+value";
    g_ctx->setMemory(scope, key, value);
    // THE RECORD STORE ✓ (the 2026-11-16 memory system redesign, phase 4
    // §4a ✓ — "remember merges, it does not append" ✓): the fact also
    // lands as a RECORD ✓ — with its sketch ✓ — so a reworded fact
    // REVISES the chain ✓ (the revision chain ✓) instead of accumulating
    // near-duplicates ✓. The KV row stays ✓ (the EXPLICIT channel ✓ —
    // always live ✓ — the injection's first section ✓).
    g_ctx->rememberRecord(scope, key + ": " + value, "operator", value, 1.0,
                          "open");
    return "remembered " + key + " = " + value;
  }
  if (action == "get") {
    if (key.empty()) return "Error: get needs key";
    nexus::ContextManager::MemoryEntry e;
    if (!g_ctx->getMemory(scope, key, &e)) return "(no memory '" + key + "')";
    return e.value;
  }
  if (action == "clear") {
    if (key.empty()) return "Error: clear needs key";
    return g_ctx->deleteMemory(scope, key) ? "cleared " + key
                                           : "(no memory '" + key + "')";
  }
  if (action == "list") {
    auto rows = g_ctx->listMemories(scope, 64);
    if (rows.empty()) return "(no memories)";
    std::string out;
    for (const auto& r : rows) out += r.key + "\t" + r.value + "\n";
    return out;
  }
  return "Error: unknown action " + action;
}

}  // namespace

extern "C" void tool_set_context_manager(std::shared_ptr<nexus::ContextManager> ctx) {
  g_ctx = std::move(ctx);
}
extern "C" std::string tool_execute(const Json::Value& args) {
  return executeRemember(args);
}
