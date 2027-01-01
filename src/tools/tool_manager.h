#ifndef NEXUS_TOOL_MANAGER_H
#define NEXUS_TOOL_MANAGER_H

// ToolManager — dynamic-loading-only (qt-irc-test bot::ToolManager port,
// 2026-09-27). tools/tools.json declares the tools; each handler .so is
// dlopen'd and must export tool_abi.h's `tool_execute`. There is NO
// compiled-in tool registry — the .so path is the ONLY path.
//
// reload(force): mtime short-circuit unless forced (an in-flight reload
// after a .so rebuild); a bad config leaves the previous set intact.
// executeTool validates args (valijson when built with it) and injects
// `session` into any tool whose schema declares it.
//
// Threading: executeTool + reload both run on the worker thread; mutex_
// keeps the loaded-set swap atomic against concurrent calls.

#include "core/json_util.h"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <filesystem>

#include "core/tool_validator.h"
#include "tools/tool_abi.h"

namespace nexus {

class ContextManager;
class JobRegistry;
class SkillManager;
class SubagentRunner;

struct ToolDefinition {
  std::string name;
  std::string description;
  bool adminOnly = false;  // vestigial: every tool is operator-visible
  /// JSON-Schema parameters as declared in tools.json. A Document (not a
  /// bare Value): it owns its tree, and Document is move-only so the map
  /// never shares a node between entries.
  rapidjson::Document parameters;
  std::string handler;  // .so filename, resolved via libDir_/tools/lib
};

// Result of an explicit reload (qt-irc parity).
struct ReloadReport {
  bool ok = false;
  int totalAttempted = 0;
  std::vector<std::string> loadedNames;
  std::vector<std::string> failedNames;
  int skippedUnchanged = 0;
};

class ToolManager {
 public:
  ToolManager();
  ~ToolManager();

  ToolManager(const ToolManager&) = delete;
  ToolManager& operator=(const ToolManager&) = delete;

  // Manager-held state, pushed into plugins at load + pushStateToPlugins.
  void setContextManager(std::shared_ptr<ContextManager> ctx);
  void setJobRegistry(std::shared_ptr<JobRegistry> jobs);
  void setSkillManager(std::shared_ptr<SkillManager> skills);
  void setSubagentRunner(std::shared_ptr<SubagentRunner> runner);
  void setAskHandler(NexusToolAskFn fn, void* userData);
  void setSelfPromptHandler(NexusToolSelfPromptFn fn, void* userData);
  void setSession(const std::string& s);
  void setPluginLibDir(const std::string& dir);
  void setWebSearchApiKey(const std::string& key);

  /// Permission gate (2026-10-13, the unauthorized-edit incident):
  /// tools named in gatedTools_ consult permissionFn_ BEFORE dispatch.
  /// Allowed = execute. Denied = the refusal envelope (the operator
  /// refused — the call never runs; the file/disk is untouched).
  /// Cancelled = the operator cancelled the TURN while the call awaited
  /// approval — NOT a refusal: the model may request the same call
  /// again next turn (operator ruling 2026-10-14: "we aren't necessarily
  /// denying"). nullptr = ungated (stock behavior). The handler may
  /// BLOCK (the host wires it to the operator's y/n ask channel, which
  /// parks the worker on a promise) — executeTool consults it BEFORE
  /// taking mutex_ so no lock is held during the ask.
  enum class Permission { Denied, Allowed, Cancelled };
  using PermissionFn = std::function<Permission(
      const std::string& toolName, const rapidjson::Value& args)>;
  void setPermissionHandler(PermissionFn fn) { permissionFn_ = std::move(fn); }
  void setGatedTools(std::vector<std::string> names) {
    gatedTools_ = std::move(names);
  }

  // Load the tool manifest. force=true re-resolves every symbol (the
  // reload-tools verb); force=false short-circuits on unchanged mtime.
  ReloadReport loadFromFile(const std::string& path, bool force = false);
  bool reload();
  ReloadReport reload(bool force);

  // Execute one tool call: validate (schemas from the manifest), inject
  // session when declared, call the plugin. Throws are contained here —
  // the model sees an error envelope, the worker survives.
  std::string executeTool(const std::string& toolName,
                          const rapidjson::Value& args);

  // OpenAI-style function array (composed into the system prompt by the
  // engine). Order: manifest order (std::map — alphabetical, stable).
  rapidjson::Document getToolsJson(bool isAdmin) const;

  const ToolDefinition* getTool(const std::string& name) const;
  // True only when the manifest entry ALSO dlopen'd successfully (tools_
  // is manifest-populated regardless of load; loaded_ is the callable set).
  bool isToolLoaded(const std::string& name) const;

  // --- Virtual tools (Stage-2 MCP externals) ---------------------------------
  // Host-side dispatch path for tools that are NOT compiled plugins — the
  // MCP bridge registers each external server tool here. Virtuals appear
  // in getToolsJson(), executeTool() (schema-validated before dispatch,
  // same "Error:" convention), and isToolLoaded(). Validation uses the
  // ad-hoc schema via ToolValidator::validateWithSchema.
  // REJECTS: duplicate names, names shadowing a manifest (tools_) or
  // loaded plugin (loaded_) — a virtual may never masquerade as a plugin.
  // Threading: same contract as executeTool (worker thread / owner).
  bool registerVirtualTool(const std::string& name,
                           const std::string& description,
                           const rapidjson::Value& parameters,
                           std::function<std::string(const rapidjson::Value&)>
                               dispatcher);
  bool isAdminOnly(const std::string& toolName) const;

  ToolValidator* getValidator() { return validator_.get(); }
  const ToolValidator* getValidator() const { return validator_.get(); }

  // Re-push the manager-held state (ctx/jobs/skills/ask/runner/session)
  // into every loaded plugin — called after session switches and reloads.
  void pushStateToPlugins();

 private:
  struct LoadedTool {
    void* handle = nullptr;
    std::string (*execute)(const rapidjson::Value&) = nullptr;
  };

  bool loadToolLibrary(const ToolDefinition& def);
  void unloadAllLibraries();
  std::string findLibraryPath(const std::string& libName);

  std::string configPath_;
  std::string libDir_;
  std::string session_;
  std::string webSearchApiKey_;   ///< config-first, env fallback for web_search
  std::map<std::string, ToolDefinition> tools_;
  std::map<std::string, LoadedTool> loaded_;
  struct VirtualTool {
    std::string description;
    /// JSON-Schema, model-facing — HOST-OWNED deep copy (the registering
    /// MCP client's document may die the moment registerVirtualTool
    /// returns).
    rapidjson::Document parameters;
    std::function<std::string(const rapidjson::Value&)> dispatcher;
  };
  std::map<std::string, VirtualTool> virtuals_;
  std::shared_ptr<ContextManager> ctxManager_;
  std::shared_ptr<JobRegistry> jobs_;
  std::shared_ptr<SkillManager> skills_;
  std::shared_ptr<SubagentRunner> subagents_;
  NexusToolAskFn askFn_ = nullptr;
  void* askUserData_ = nullptr;
  NexusToolSelfPromptFn selfPromptFn_ = nullptr;
  void* selfPromptUserData_ = nullptr;
  PermissionFn permissionFn_;          ///< null = ungated
  std::vector<std::string> gatedTools_;
  time_t lastModified_ = 0;
  mutable std::mutex mutex_;
  std::unique_ptr<ToolValidator> validator_;
};

}  // namespace nexus

#endif  // NEXUS_TOOL_MANAGER_H
