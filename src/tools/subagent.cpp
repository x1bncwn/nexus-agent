// subagent.cpp — see subagent.h for the port contract. Worker-thread-only.

#include "tools/subagent.h"

#include "core/context_manager.h"
#include "core/logger.hpp"
#include "tools/skill_manager.h"
#include "tools/tool_manager.h"

namespace nexus {

SubagentRunner::SubagentRunner(std::shared_ptr<ContextManager> ctx,
                               std::shared_ptr<SkillManager> skills,
                               LlamaConfig parentConfig,
                               std::string pluginLibDir)
    : ctx_(std::move(ctx)),
      skills_(std::move(skills)),
      parentConfig_(std::move(parentConfig)),
      pluginLibDir_(std::move(pluginLibDir)) {}

int SubagentRunner::parentDepth() const {
  ContextManager::MemoryEntry e;
  if (ctx_ && ctx_->getMemory(session_, "subagent.depth", &e)) {
    try {
      return std::stoi(e.value);
    } catch (const std::exception&) {
      return 0;
    }
  }
  return 0;
}

std::string SubagentRunner::nextChildSession(std::string& error) {
  // Durable sequence per parent session (KV) so child session names are
  // stable across restarts; "main-sub-1" beats "sub-<uuid>" for an operator
  // reading the /session list.
  ContextManager::MemoryEntry e;
  long long seq = 1;
  if (ctx_->getMemory(session_, "subagent.seq", &e)) {
    try {
      seq = std::stoll(e.value) + 1;
    } catch (const std::exception&) {
      seq = 1;
    }
  }
  ctx_->setMemory(session_, "subagent.seq", std::to_string(seq));
  (void)error;
  return session_ + "-sub-" + std::to_string(seq);
}

std::string SubagentRunner::run(const std::string& description,
                                const std::string& prompt,
                                const std::string& modelOverride,
                                std::string& error) {
  if (!ctx_) {
    error = "no context store";
    return {};
  }
  if (session_.empty()) {
    error = "no active session";
    return {};
  }
  if (prompt.empty()) {
    error = "empty prompt";
    return {};
  }

  // --- depth gate (dsh assertSubagentMaxDepth / resolveChildDepth) ------
  const int childDepth = parentDepth() + 1;
  if (childDepth > kMaxSubagentDepth) {
    error = "subagent delegation depth exceeded (max " +
            std::to_string(kMaxSubagentDepth) + ")";
    return {};
  }

  // --- child session + history seed (fork provider parity) --------------
  const std::string child = nextChildSession(error);
  ctx_->touchSession(child);
  ctx_->setMemory(child, "subagent.depth", std::to_string(childDepth));
  const long long boundary = ctx_->lastUserPromptRowId(session_);
  long long seeded = 0;
  if (boundary > 0) {
    seeded = ctx_->copyHistoryToSession(session_, child, boundary);
    if (seeded < 0) {
      error = "history seed copy failed";
      return {};
    }
  }
  Logger::log("[subagent] child session " + child + " (depth " +
              std::to_string(childDepth) + ", seeded " +
              std::to_string(seeded) + " rows, model '" +
              (modelOverride.empty() ? parentConfig_.model : modelOverride) +
              "')", Logger::INFO, "subagent");

  // --- child tool set: builtins minus the tools that would entangle the
  //     child with the parent's actor state (see subagent.h).
  // Child registry loads the CHILD manifest (tools/child-tools.json — the
  // single-path rule holds for children): the built-in set minus the
  // parent-entangling tools (see subagent.h).
  auto childTools = std::make_shared<ToolManager>();
  childTools->setContextManager(ctx_);
  childTools->setSkillManager(skills_);
  childTools->setJobRegistry(nullptr);
  childTools->setPluginLibDir(pluginLibDir_);
  {
    const std::string childManifest = pluginLibDir_ + "/../child-tools.json";
    auto rep = childTools->loadFromFile(childManifest, /*force=*/true);
    Logger::log("[subagent] child tools: " +
                    std::to_string(rep.loadedNames.size()) +
                    "/" + std::to_string(rep.totalAttempted) +
                    " from " + childManifest,
                Logger::INFO, "subagent");
  }

  // --- child engine: synchronous generate() drives the bounded tool loop
  //     (MAX_TOOL_ITERATIONS inside generate()); no mailbox, no threads.
  LlamaClient childClient;
  LlamaConfig cfg = parentConfig_;
  if (!modelOverride.empty()) cfg.model = modelOverride;
  childClient.init(cfg);
  childClient.loadSchema("schemas/default.json");
  childClient.applySchema("default");
  childClient.setContextManager(ctx_);
  childClient.setToolManager(childTools);
  childClient.setSessionId(child);
  if (systemPromptProvider_)
    childClient.setSystemPrompt(systemPromptProvider_());
  if (toolEventForwarder_)
    childClient.setToolEventSink(toolEventForwarder_);
  // stream/reply sinks stay unset: the child streams nowhere (the parent
  // sees one final result).

  std::string result = childClient.generate(prompt);
  if (result.empty()) {
    error = "child produced no output";
    return {};
  }
  if (result.rfind("Error: ", 0) == 0) {
    error = "child engine failed: " + result.substr(7);
    return {};
  }
  Logger::log("[subagent] child " + child + " finished (" +
              std::to_string(result.size()) + " chars)",
              Logger::INFO, "subagent");

  // Tool result (dsh tool-subagent render parity, compacted): label the
  // output with the delegation's description so the parent can attribute it.
  return "Subagent '" + description + "' completed.\n\n" + result;
}

}  // namespace nexus
