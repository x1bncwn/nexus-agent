// skill tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"

#include "core/json_util.h"
#include "tools/skill_manager.h"
#include "core/logger.hpp"

namespace {

using namespace nexus;

// The injected skill registry — published/consumed through the atomic
// helpers (the plugin-global race; tool_abi.h). The PluginOwner type has
// NO operator->, so a call straight through the injected owner does not
// compile (the trap is a compile error, not a runtime race).
nexus::PluginOwner<nexus::SkillManager> g_skills;


std::string executeSkill(const rapidjson::Value& args) {
  if (!args.IsObject() || !args.HasMember("name") ||
      !args["name"].IsString())
    return "Error: name parameter required";
  // THE ACQUIRED COPY (the plugin-ABI race, 2026-12-08): the host
  // re-publishes the registry on the UI thread while this call runs on
  // the worker. A method call straight through the global holds NO
  // reference — the registry could be freed under the call. The
  // acquired copy holds one.
  auto skills = g_skills.acquire();
  if (!skills) return "Error: skill registry unavailable";
  std::string out, err;
  if (!skills->getSkillBody(getString(args, "name"), out, err))
    return "Error: " + err;
  Logger::log("[skill] loaded \"" + getString(args, "name") + "\"",
              Logger::INFO, "tools");
  return out;
}

}  // namespace

extern "C" void tool_set_skill_manager(std::shared_ptr<nexus::SkillManager> skills) {
  g_skills.publish(std::move(skills));
}
extern "C" std::string tool_execute(const rapidjson::Value& args) {
  return executeSkill(args);
}
