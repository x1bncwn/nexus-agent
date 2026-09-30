// skill tool plugin — the ONLY tool path is dynamic (tool_abi.h +
// tools/tools.json; qt-irc-test tool_manager port). Schema and description
// live in tools/tools.json; this file carries execution only.
#include "tool_abi.h"

#include <json/json.h>
#include "tools/skill_manager.h"
#include "core/logger.hpp"

namespace {

std::shared_ptr<nexus::SkillManager> g_skills;


std::string executeSkill(const Json::Value& args) {
  if (!args.isMember("name") || !args["name"].isString())
    return "Error: name parameter required";
  if (!g_skills) return "Error: skill registry unavailable";
  std::string out, err;
  if (!g_skills->getSkillBody(args["name"].asString(), out, err))
    return "Error: " + err;
  Logger::log("[skill] loaded \"" + args["name"].asString() + "\"",
              Logger::INFO, "tools");
  return out;
}

}  // namespace

extern "C" void tool_set_skill_manager(std::shared_ptr<nexus::SkillManager> skills) {
  g_skills = std::move(skills);
}
extern "C" std::string tool_execute(const Json::Value& args) {
  return executeSkill(args);
}
