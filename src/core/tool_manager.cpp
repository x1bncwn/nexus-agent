#include "tool_manager.h"
#include "../tools/native_tool.h"
#include "core/logger.hpp"
#include "core/logger.hpp"
#include <algorithm>

namespace nexus {

void ToolManager::setContextManager(std::shared_ptr<ContextManager> ctx) {
  std::lock_guard<std::mutex> lock(mutex_);
  ctxManager_ = std::move(ctx);
  for (auto& t : tools_) t->setContext(ctxManager_);
}

bool ToolManager::registerTool(std::unique_ptr<NativeTool> tool) {
  if (!tool) return false;
  const std::string name = tool->name();

  // Schema sanity gate: the model reads these schemas verbatim, so a tool
  // with a non-object or empty schema is a registration bug, not a runtime
  // problem — reject at startup rather than shipping garbage to the LLM.
  const Json::Value schema = tool->parametersSchema();
  if (!schema.isObject() || !schema.isMember("type")) {
    Logger::log("Tool '" + name + "' rejected: parametersSchema must be a "
                "JSON Schema object with a 'type' member",
                Logger::ERROR, "tools");
    return false;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (defs_.count(name)) {
    Logger::log("Tool '" + name + "' already registered; ignoring duplicate",
                Logger::WARN, "tools");
    return false;
  }
  if (ctxManager_) tool->setContext(ctxManager_);

  ToolDefinition def;
  def.name = name;
  def.description = tool->description();
  def.adminOnly = tool->adminOnly();
  def.parameters = schema;
  defs_[name] = std::move(def);
  tools_.push_back(std::move(tool));

  Logger::log("Registered native tool: " + name, Logger::INFO, "tools");
  return true;
}

ReloadReport ToolManager::reload() {
  // Native tools are compiled in — nothing to reload. Report the static set.
  std::lock_guard<std::mutex> lock(mutex_);
  ReloadReport r;
  for (const auto& [name, def] : defs_) {
    (void)def;
    r.loadedNames.push_back(name);
  }
  r.totalAttempted = static_cast<int>(r.loadedNames.size());
  return r;
}

std::string ToolManager::executeTool(const std::string& toolName,
                                     const Json::Value& args) {
  NativeTool* impl = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = defs_.find(toolName);
    if (it == defs_.end()) {
      return "Error: unknown tool '" + toolName + "'";
    }
    // Find the owning implementation (parallel to defs_).
    for (auto& t : tools_) {
      if (t->name() == toolName) { impl = t.get(); break; }
    }
  }
  if (!impl) return "Error: tool implementation missing for '" + toolName + "'";

#ifdef HAVE_VALIJSON
  {
    ToolValidator validator;
    Json::Value cfg(Json::objectValue);
    Json::Value toolsArr(Json::arrayValue);
    Json::Value entry(Json::objectValue);
    entry["name"] = toolName;
    entry["parameters"] = impl->parametersSchema();
    toolsArr.append(entry);
    cfg["tools"] = toolsArr;
    if (validator.loadSchemas(cfg)) {
      std::string err = validator.validate(toolName, args);
      if (!err.empty()) {
        Logger::log("Tool arg validation failed for " + toolName + ": " + err,
                    Logger::WARN, "tools");
        return "Error: arguments failed schema validation for tool '" +
               toolName + "': " + err;
      }
    }
  }
#endif

  try {
    return impl->execute(args);
  } catch (const std::exception& e) {
    Logger::log("Tool '" + toolName + "' threw: " + e.what(),
                Logger::ERROR, "tools");
    return std::string("Error: tool '") + toolName + "' raised an exception";
  } catch (...) {
    return std::string("Error: tool '") + toolName + "' raised an exception";
  }
}

Json::Value ToolManager::getToolsJson(bool includeAdmin) const {
  (void)includeAdmin;  // no auth — all tools visible
  std::lock_guard<std::mutex> lock(mutex_);
  Json::Value toolsArray(Json::arrayValue);
  for (const auto& pair : defs_) {
    Json::Value tool;
    tool["type"] = "function";
    tool["function"]["name"] = pair.second.name;
    tool["function"]["description"] = pair.second.description;
    tool["function"]["parameters"] = pair.second.parameters;
    toolsArray.append(tool);
  }
  return toolsArray;
}

const ToolDefinition* ToolManager::getTool(const std::string& name) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = defs_.find(name);
  if (it != defs_.end()) return &it->second;
  return nullptr;
}

NativeTool* ToolManager::getToolInstance(const std::string& name) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& t : tools_) {
    if (t->name() == name) return t.get();
  }
  return nullptr;
}

}  // namespace nexus
