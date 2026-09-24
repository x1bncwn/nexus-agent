#ifndef TOOL_MANAGER_H
#define TOOL_MANAGER_H

// nexus-agent tool registry: the class surface LlamaClient consumes
// (getToolsJson / getTool / executeTool / reload), backed by a native C++
// registry. No plugin hot-swapping for the coding agent.

#include <json/json.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../tools/native_tool.h"
#include "context_manager.h"
#include "tool_validator.h"

namespace nexus {

class NativeTool;

// Registers the compiled-in builtin tool set (shell, read_file, write_file,
// edit_file, glob, grep, web_search). Called once from main() after
// setContextManager.
class ToolManager;

struct ToolDefinition {
  std::string name;
  std::string description;
  bool adminOnly = false;  // vestigial: kept for LlamaClient parity, always false
  Json::Value parameters;
};

// Result of reload() — native tools never change at runtime, so this only
// reports the static registration state (kept for LlamaClient call parity).
struct ReloadReport {
  bool ok = true;
  int totalAttempted = 0;
  std::vector<std::string> loadedNames;
  std::vector<std::string> failedNames;
  int skippedUnchanged = 0;
};

// Forward declaration for builtin tools registration
void registerBuiltinTools(ToolManager& tm);

class SkillManager;

// Register the `skill` tool bound to a shared skill registry. Called by the
// Agent AFTER SkillManager discovery so the tool's SkillManager* references
// the same registry as the catalog block (shared_ptr keeps it alive for
// ToolManager's lifetime).
void registerSkillTool(ToolManager& tm, std::shared_ptr<SkillManager> skills);

class JobRegistry;

// Hand the already-registered `shell` tool its background-job registry
// (enables the background:true shape). Safe dynamic interface — see
// builtin_tools.cpp.
void setShellJobRegistry(ToolManager& tm, std::shared_ptr<JobRegistry> jobs);

// Register job_output / job_list / job_kill bound to the shared registry.
// The registry is worker-thread-owned (actor rule); tools run on the worker.
void registerJobTools(ToolManager& tm, std::shared_ptr<JobRegistry> jobs);

class ToolManager {
public:
  ToolManager() = default;
  ~ToolManager() = default;

  ToolManager(const ToolManager&) = delete;
  ToolManager& operator=(const ToolManager&) = delete;

  // Forwarded to every registered tool via NativeTool::setContext.
  void setContextManager(std::shared_ptr<ContextManager> ctx);

  // Register one native tool. Validates its parametersSchema with
  // ToolValidator conventions when valijson is available (HAVE_VALIJSON);
  // a malformed schema rejects the tool rather than shipping it to the
  // model unvalidated. Returns false if the name is empty/duplicate.
  bool registerTool(std::unique_ptr<NativeTool> tool);

  // No-op for native tools (kept for LlamaClient's reload call parity).
  ReloadReport reload();

  std::string executeTool(const std::string& toolName, const Json::Value& args);

  // OpenAI-style function array consumed by generate()'s system-prompt
  // renderer. `includeAdmin` is accepted for signature parity; every tool
  // is visible to the local operator, so it has no filtering effect.
  Json::Value getToolsJson(bool includeAdmin) const;

  const ToolDefinition* getTool(const std::string& name) const;

  // Raw access to the registered native instance (never outlives the
  // manager — it's just a lookup by name, no move semantics).
  NativeTool* getToolInstance(const std::string& name) const;

private:
  mutable std::mutex mutex_;
  std::vector<std::unique_ptr<NativeTool>> tools_;  // owns implementations
  std::map<std::string, ToolDefinition> defs_;      // name -> def (prompt/validation)
  std::shared_ptr<ContextManager> ctxManager_;
};

}  // namespace nexus

#endif  // TOOL_MANAGER_H
