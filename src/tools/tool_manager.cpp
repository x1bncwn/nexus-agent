// ToolManager — dynamic-loading-only port of qt-irc-test's bot::ToolManager
// (2026-09-27). THE ONE RULE: dynamically loaded .so tools are the ONLY
// path; there is no compiled-in registry, no NativeTool instances, no
// register* free functions. tools/tools.json declares every tool
// (name/description/parameters/handler); each handler is a MODULE built by
// CMake into tools/lib/ exporting the tool_abi.h contract:
//
//   REQUIRED   std::string tool_execute(const Json::Value& args)
//   OPTIONAL   tool_set_context_manager / _job_registry / _skill_manager /
//              _ask_handler / _subagent_runner / _set_session
//
// qt-irc-test semantics preserved verbatim:
//   * loadFromFile(path, force): mtime short-circuit on re-entry; force
//     re-resolves every symbol (the in-flight reload case: a tool .so was
//     rebuilt without touching tools.json).
//   * reload parses the config FIRST; a failed parse leaves the PREVIOUS
//     tool set intact (ok=false).
//   * dlopen uses bare RTLD_LAZY — NO RTLD_NODELETE — so dlclose actually
//     unmaps and a reload picks up fresh code (upstream's exact comment).
//   * executeTool validates args against the config's schemas
//     (valijson-backed when available; structural otherwise) BEFORE the
//     call, and injects `session` into args for any tool whose schema
//     declares it (the qt-irc host_ auto-inject pattern, our session
//     flavor).
//   * THE LOADED MAP SWAP IS ATOMIC under mutex_: a concurrent tool call
//     either runs the old set or the new set, never a mix.
//
// Manager-held state (context store, jobs registry, skills, ask channel,
// runner) is pushed into plugins at LOAD time via the optional setters, and
// re-pushed on every reload — same contract as qt-irc's
// tool_set_context_manager.
//
// THREADING: executeTool is called from the worker thread (the tool loop)
// and reload from the "reloadTools" control verb — also the worker. The
// mutex_ still serializes (cheap, and it keeps the reload-while-call
// contract atomic by construction).

#include "tools/tool_manager.h"

#include <algorithm>
#include <dlfcn.h>
#include <sys/stat.h>

#include <fstream>

#include "core/logger.hpp"
#include "tool_abi.h"

namespace nexus {

ToolManager::ToolManager() {
  validator_ = std::make_unique<ToolValidator>();
}

ToolManager::~ToolManager() { unloadAllLibraries(); }

std::string ToolManager::findLibraryPath(const std::string& libName) {
  std::vector<std::string> paths;
  if (!libDir_.empty()) paths.push_back(libDir_ + "/" + libName);
  paths.push_back("tools/lib/" + libName);
  paths.push_back("./tools/lib/" + libName);
  paths.push_back(std::filesystem::current_path().string() + "/tools/lib/" +
                  libName);
  for (const auto& path : paths)
    if (std::filesystem::exists(path)) return path;
  return "";
}

bool ToolManager::loadToolLibrary(const ToolDefinition& def) {
  if (def.handler.empty()) {
    Logger::log("Tool " + def.name + " has no handler specified",
                Logger::ERROR, "toolmanager");
    return false;
  }
  const std::string libPath = findLibraryPath(def.handler);
  if (libPath.empty()) {
    Logger::log("Library not found for " + def.name + ": " + def.handler,
                Logger::ERROR, "toolmanager");
    return false;
  }
  // Bare RTLD_LAZY — NODELETE would keep the old .so mapped after dlclose
  // and a rebuild+reload would silently serve stale code (upstream's exact
  // finding). Tools hold no global state the process relies on after
  // unload.
  void* handle = dlopen(libPath.c_str(), RTLD_LAZY);
  if (!handle) {
    Logger::log("Failed to load " + libPath + ": " + dlerror(),
                Logger::ERROR, "toolmanager");
    return false;
  }
  dlerror();
  using ExecuteFn = std::string (*)(const Json::Value&);
  auto func = (ExecuteFn)dlsym(handle, "tool_execute");
  const char* dlsymError = dlerror();
  if (dlsymError) {
    Logger::log("Failed to load 'tool_execute' from " + libPath + ": " +
                    dlsymError, Logger::ERROR, "toolmanager");
    dlclose(handle);
    return false;
  }

  LoadedTool lt;
  lt.handle = handle;
  lt.execute = func;
  // Optional ABI setters — resolved + invoked with the manager's current
  // state so every (re)load sees fresh wiring.
  auto trySet = [&](const char* sym, auto fnPtr) {
    using F = decltype(fnPtr);
    dlerror();
    F setter = (F)dlsym(handle, sym);
    if (setter && !dlerror()) fnPtr = setter, setter(fnPtr), (void)0;
  };
  // (trySet's generic shape is awkward; resolve each explicitly:)
  if (ctxManager_) {
    using SetCtx = void (*)(std::shared_ptr<ContextManager>);
    dlerror();
    if (auto s = (SetCtx)dlsym(handle, "tool_set_context_manager"))
      if (!dlerror()) s(ctxManager_);
  }
  if (jobs_) {
    using SetJobs = void (*)(std::shared_ptr<JobRegistry>);
    dlerror();
    if (auto s = (SetJobs)dlsym(handle, "tool_set_job_registry"))
      if (!dlerror()) s(jobs_);
  }
  if (skills_) {
    using SetSkills = void (*)(std::shared_ptr<SkillManager>);
    dlerror();
    if (auto s = (SetSkills)dlsym(handle, "tool_set_skill_manager"))
      if (!dlerror()) s(skills_);
  }
  if (askFn_) {
    using SetAsk = void (*)(NexusToolAskFn, void*);
    dlerror();
    if (auto s = (SetAsk)dlsym(handle, "tool_set_ask_handler"))
      if (!dlerror()) s(askFn_, askUserData_);
  }
  if (selfPromptFn_) {
    using SetSp = void (*)(NexusToolSelfPromptFn, void*);
    dlerror();
    if (auto s = (SetSp)dlsym(handle, "tool_set_self_prompt_handler"))
      if (!dlerror()) s(selfPromptFn_, selfPromptUserData_);
  }
  if (subagents_) {
    using SetSub = void (*)(std::shared_ptr<SubagentRunner>);
    dlerror();
    if (auto s = (SetSub)dlsym(handle, "tool_set_subagent_runner"))
      if (!dlerror()) s(subagents_);
  }
  if (!session_.empty()) {
    using SetSess = void (*)(const char*);
    dlerror();
    if (auto s = (SetSess)dlsym(handle, "tool_set_session"))
      if (!dlerror()) s(session_.c_str());
  }

  loaded_[def.name] = std::move(lt);
  Logger::log("Loaded tool: " + def.name + " from " + libPath, Logger::INFO,
              "toolmanager");
  return true;
}

void ToolManager::unloadAllLibraries() {
  for (auto& pair : loaded_) {
    pair.second.execute = nullptr;
    if (pair.second.handle) {
      dlclose(pair.second.handle);
      pair.second.handle = nullptr;
    }
  }
  loaded_.clear();
}

ReloadReport ToolManager::loadFromFile(const std::string& path, bool force) {
  configPath_ = path;
  return reload(force);
}

ReloadReport ToolManager::reload(bool force) {
  // Serialize against executeTool(): a reload swaps loaded_/tools_
  // wholesale; holding mutex_ makes the swap atomic from a concurrent
  // tool call's POV.
  std::lock_guard<std::mutex> lock(mutex_);

  ReloadReport report;

  struct stat st;
  if (stat(configPath_.c_str(), &st) != 0) {
    Logger::log("Cannot stat tool config: " + configPath_, Logger::ERROR,
                "toolmanager");
    return report;  // ok=false, prior tools_ intact
  }
  // mtime short-circuit ONLY when not forced: an in-flight reload passes
  // force=true precisely so cached tool_execute pointers get re-resolved
  // after a .so rebuild that left tools.json untouched.
  if (!force && lastModified_ == st.st_mtime) {
    report.ok = true;
    report.skippedUnchanged = 1;
    return report;
  }

  std::ifstream file(configPath_);
  if (!file.is_open()) {
    Logger::log("Cannot open tool config: " + configPath_, Logger::ERROR,
                "toolmanager");
    return report;
  }
  Json::Value root;
  Json::CharReaderBuilder reader;
  std::string errs;
  if (!Json::parseFromStream(reader, file, &root, &errs)) {
    Logger::log("Tool config JSON parse error: " + errs, Logger::ERROR,
                "toolmanager");
    return report;  // prior tool set intact
  }
  if (!root.isMember("tools") || !root["tools"].isArray()) {
    Logger::log("Invalid tool config: missing 'tools' array", Logger::ERROR,
                "toolmanager");
    return report;
  }

  std::map<std::string, ToolDefinition> newTools;
  for (const auto& item : root["tools"]) {
    ToolDefinition def;
    def.name = item.get("name", "").asString();
    def.description = item.get("description", "").asString();
    def.adminOnly = item.get("admin_only", false).asBool();
    def.parameters = item["parameters"];
    def.handler = item.get("handler", "").asString();
    if (def.name.empty() || def.handler.empty()) {
      Logger::log("Skipping tool with missing name/handler", Logger::WARN,
                  "toolmanager");
      continue;
    }
    newTools[def.name] = std::move(def);
  }

  if (validator_) validator_->loadSchemas(root);

  unloadAllLibraries();

  report.totalAttempted = (int)newTools.size();
  for (const auto& pair : newTools) {
    if (loadToolLibrary(pair.second)) {
      report.loadedNames.push_back(pair.first);
    } else {
      report.failedNames.push_back(pair.first);
    }
  }

  tools_ = std::move(newTools);
  lastModified_ = st.st_mtime;
  report.ok = true;
  Logger::log("Loaded " + std::to_string(report.loadedNames.size()) +
                  " tools from " + configPath_ + " (" +
                  std::to_string(report.failedNames.size()) + " failed)",
              Logger::INFO, "toolmanager");
  return report;
}

bool ToolManager::reload() { return reload(false).ok; }

std::string ToolManager::executeTool(const std::string& toolName,
                                     const Json::Value& args) {
  // Permission gate (2026-10-13): consults BEFORE mutex_ — the handler
  // may block for minutes (the operator's y/n ask parks the worker), and
  // no lock may be held across that. Denial: the call never runs, the
  // model sees the refusal envelope with the operator's instruction to
  // ask or reconfigure — never a silent drop.
  if (permissionFn_ &&
      std::find(gatedTools_.begin(), gatedTools_.end(), toolName) !=
          gatedTools_.end()) {
    Permission verdict = Permission::Denied;
    try {
      verdict = permissionFn_(toolName, args);
    } catch (const std::exception& e) {
      Logger::log("Permission handler threw for " + toolName + ": " +
                      e.what(),
                  Logger::ERROR, "toolmanager");
      verdict = Permission::Denied;
    } catch (...) {
      Logger::log("Permission handler threw (unknown) for " + toolName,
                  Logger::ERROR, "toolmanager");
      verdict = Permission::Denied;
    }
    if (verdict == Permission::Denied) {
      Logger::log("Permission DENIED for " + toolName,
                  Logger::WARN, "toolmanager");
      return "Error: permission denied by the operator — the tool call "
             "was not executed. Ask the operator to make this change, or "
             "have them adjust permissions.gated_tools if the gate is "
             "wrong.";
    }
    if (verdict == Permission::Cancelled) {
      // NOT a refusal (operator ruling 2026-10-14): the turn was
      // cancelled or the operator passed (empty answer — the UI's
      // "empty line passes"). The model may request the same call
      // again next turn.
      Logger::log("Permission unresolved (cancelled/passed) for " +
                      toolName,
                  Logger::INFO, "toolmanager");
      return "Error: the operator did not give a verdict on this call "
             "(the turn was cancelled, or the answer was a pass) — this "
             "is NOT a refusal; the call did not run; you may request "
             "it again.";
    }
    Logger::log("Permission granted for " + toolName, Logger::INFO,
                "toolmanager");
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = loaded_.find(toolName);
  auto vit = virtuals_.find(toolName);
  if (it == loaded_.end() && vit == virtuals_.end())
    return "Error: tool not loaded: " + toolName;
  if (it != loaded_.end() && !it->second.execute)
    return "Error: tool function pointer is null for: " + toolName;

  // Virtual dispatch path (Stage-2 MCP externals): ad-hoc schema
  // validation, then the host-side dispatcher in the same guard posture
  // as a plugin body. Virtuals have no session auto-inject (no plugin
  // ABI; externals never see our session).
  if (it == loaded_.end()) {
    if (validator_ && validator_->isAvailable()) {
      const std::string vErr = validator_->validateWithSchema(
          toolName, vit->second.parameters, args);
      if (!vErr.empty()) {
        Logger::log("Virtual tool arg validation failed for " + toolName +
                        ": " + vErr,
                    Logger::WARN, "toolmanager");
        return "Error: " + vErr;
      }
    }
    try {
      return vit->second.dispatcher(args);
    } catch (const std::exception& e) {
      Logger::log("Virtual tool '" + toolName +
                      "' threw: " + std::string(e.what()),
                  Logger::ERROR, "toolmanager");
      return "Error: tool '" + toolName + "' raised an exception: " +
             std::string(e.what());
    } catch (...) {
      Logger::log("Virtual tool '" + toolName + "' threw an unknown exception",
                  Logger::ERROR, "toolmanager");
      return "Error: tool '" + toolName + "' raised an unknown exception";
    }
  }

  // Session auto-inject: any tool whose schema declares a `session`
  // property gets the manager's current session when the caller didn't
  // send one (the qt-irc host_ pattern). Caller-provided session wins.
  Json::Value effectiveArgs = args;
  auto defIt = tools_.find(toolName);
  if (defIt != tools_.end() && !session_.empty()) {
    const Json::Value& params = defIt->second.parameters;
    if (params.isObject() && params.isMember("properties") &&
        params["properties"].isObject() &&
        params["properties"].isMember("session") &&
        (!effectiveArgs.isMember("session") ||
         effectiveArgs["session"].isNull())) {
      effectiveArgs["session"] = session_;
    }
  }

  if (validator_ && validator_->isAvailable()) {
    std::string validationError = validator_->validate(toolName, effectiveArgs);
    if (!validationError.empty()) {
      Logger::log("Tool arg validation failed for " + toolName + ": " +
                      validationError, Logger::WARN, "toolmanager");
      // "Error:" prefix — the model-facing failure convention every tool
      // body uses; validation failures must match it.
      return "Error: " + validationError;
    }
  }

  try {
    return it->second.execute(effectiveArgs);
  } catch (const std::exception& e) {
    // A plugin throwing must not kill the worker thread — the tool loop
    // continues and the model sees the failure (the live "raised an
    // exception" bug was an unguarded jsoncpp cast inside a plugin).
    Logger::log("Tool '" + toolName + "' threw: " + std::string(e.what()),
                Logger::ERROR, "toolmanager");
    return "Error: tool '" + toolName + "' raised an exception: " +
           std::string(e.what());
  } catch (...) {
    Logger::log("Tool '" + toolName + "' threw an unknown exception",
                Logger::ERROR, "toolmanager");
    return "Error: tool '" + toolName + "' raised an unknown exception";
  }
}

Json::Value ToolManager::getToolsJson(bool /*isAdmin*/) const {
  std::lock_guard<std::mutex> lock(mutex_);
  Json::Value toolsArray(Json::arrayValue);
  for (const auto& pair : tools_) {
    const auto& def = pair.second;
    Json::Value tool;
    tool["type"] = "function";
    tool["function"]["name"] = def.name;
    tool["function"]["description"] = def.description;
    tool["function"]["parameters"] = def.parameters;
    toolsArray.append(tool);
  }
  for (const auto& pair : virtuals_) {
    Json::Value tool;
    tool["type"] = "function";
    tool["function"]["name"] = pair.first;
    tool["function"]["description"] = pair.second.description;
    tool["function"]["parameters"] = pair.second.parameters;
    toolsArray.append(tool);
  }
  return toolsArray;
}

bool ToolManager::isAdminOnly(const std::string& toolName) const {
  auto it = tools_.find(toolName);
  return it == tools_.end() ? true : it->second.adminOnly;
}

const ToolDefinition* ToolManager::getTool(const std::string& name) const {
  auto it = tools_.find(name);
  return it == tools_.end() ? nullptr : &it->second;
}

bool ToolManager::isToolLoaded(const std::string& name) const {
  return loaded_.find(name) != loaded_.end() ||
         virtuals_.find(name) != virtuals_.end();
}

bool ToolManager::registerVirtualTool(
    const std::string& name, const std::string& description,
    const Json::Value& parameters,
    std::function<std::string(const Json::Value&)> dispatcher) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (name.empty() || !parameters.isObject() || !dispatcher) {
    Logger::log("registerVirtualTool rejected (empty name/schema/null "
                "dispatcher): '" + name + "'",
                Logger::WARN, "toolmanager");
    return false;
  }
  if (virtuals_.count(name) || tools_.count(name) ||
      loaded_.count(name)) {
    Logger::log("registerVirtualTool rejected — name '" + name +
                    "' already in use (virtual/plugin/manifest)",
                Logger::WARN, "toolmanager");
    return false;
  }
  VirtualTool v;
  v.description = description;
  v.parameters = parameters;
  v.dispatcher = std::move(dispatcher);
  virtuals_[name] = std::move(v);
  return true;
}

void ToolManager::setContextManager(std::shared_ptr<ContextManager> ctx) {
  ctxManager_ = std::move(ctx);
}
void ToolManager::setJobRegistry(std::shared_ptr<JobRegistry> jobs) {
  jobs_ = std::move(jobs);
}
void ToolManager::setSkillManager(std::shared_ptr<SkillManager> skills) {
  skills_ = std::move(skills);
}
void ToolManager::setSubagentRunner(std::shared_ptr<SubagentRunner> runner) {
  subagents_ = std::move(runner);
}
void ToolManager::setAskHandler(NexusToolAskFn fn, void* userData) {
  askFn_ = fn;
  askUserData_ = userData;
}
void ToolManager::setSelfPromptHandler(NexusToolSelfPromptFn fn,
                                       void* userData) {
  selfPromptFn_ = fn;
  selfPromptUserData_ = userData;
}
void ToolManager::setSession(const std::string& s) { session_ = s; }
void ToolManager::setPluginLibDir(const std::string& dir) { libDir_ = dir; }

void ToolManager::pushStateToPlugins() {
  // Re-run the optional setters against every loaded library (used after
  // setSession/registry swaps without a full reload).
  for (auto& pair : loaded_) {
    void* h = pair.second.handle;
    if (!h) continue;
    if (ctxManager_) {
      using SetCtx = void (*)(std::shared_ptr<ContextManager>);
      dlerror();
      if (auto s = (SetCtx)dlsym(h, "tool_set_context_manager"))
        if (!dlerror()) s(ctxManager_);
    }
    if (jobs_) {
      using SetJobs = void (*)(std::shared_ptr<JobRegistry>);
      dlerror();
      if (auto s = (SetJobs)dlsym(h, "tool_set_job_registry"))
        if (!dlerror()) s(jobs_);
    }
    if (skills_) {
      using SetSkills = void (*)(std::shared_ptr<SkillManager>);
      dlerror();
      if (auto s = (SetSkills)dlsym(h, "tool_set_skill_manager"))
        if (!dlerror()) s(skills_);
    }
    if (askFn_) {
      using SetAsk = void (*)(NexusToolAskFn, void*);
      dlerror();
      if (auto s = (SetAsk)dlsym(h, "tool_set_ask_handler"))
        if (!dlerror()) s(askFn_, askUserData_);
    }
    if (selfPromptFn_) {
      using SetSp = void (*)(NexusToolSelfPromptFn, void*);
      dlerror();
      if (auto s = (SetSp)dlsym(h, "tool_set_self_prompt_handler"))
        if (!dlerror()) s(selfPromptFn_, selfPromptUserData_);
    }
    if (subagents_) {
      using SetSub = void (*)(std::shared_ptr<SubagentRunner>);
      dlerror();
      if (auto s = (SetSub)dlsym(h, "tool_set_subagent_runner"))
        if (!dlerror()) s(subagents_);
    }
    if (!session_.empty()) {
      using SetSess = void (*)(const char*);
      dlerror();
      if (auto s = (SetSess)dlsym(h, "tool_set_session"))
        if (!dlerror()) s(session_.c_str());
    }
  }
}

}  // namespace nexus
