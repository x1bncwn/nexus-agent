#ifndef NEXUS_SUBAGENT_H
#define NEXUS_SUBAGENT_H

// One-shot subagent spawn/fork — C++17 port of deepseek-harness
// packages/subagent (docs/subsystems/subagent.md as the contract source),
// landing 6 of plans/2026-09-22-deepseek-ports.md. Scoped per the plan to
// the ONE-SHOT fork: child = LlamaClient with its own session_id, parent
// history copied (INSERT ... SELECT) up to the last complete turn, a
// FILTERED child tool set, maxDepth (default 1) carried in the session's
// KV, ToolEvents forwarded to the parent UI lane.
//
// NOT ported (explicitly out of scope, per the plan's one-shot wording):
// continuable children/Activations, sendMessage between agents, interrupt,
// output schemas, personas, provider/model route selection beyond a simple
// model override, background (run_in_background) delegation.
//
// THREADING (actor rule): run() executes SYNCHRONOUSLY ON THE WORKER
// THREAD, inside the parent's subagent tool call — the same blocking budget
// as the shell tool (the UI's busy state covers the whole run; the parent
// mailbox parks in the event loop while the tool executes). The child
// LlamaClient drives its own bounded tool loop via the synchronous
// generate() path; no new threads anywhere.
//
// Child composition (dsh startInProcessRun parity, adapted):
//   * session: "<parent>-sub-<seq>" — seq durable in the parent's KV so
//     restarts don't collide; touchSession registers it.
//   * depth: parent depth (KV subagent.depth, absent = 0) + 1; refused
//     above maxDepth (default 1). The child ALSO lacks the subagent tool
//     structurally — belt and suspenders.
//   * history seed: rows strictly below the parent's CURRENT turn opener
//     (ContextManager::lastUserPromptRowId) — the in-flight turn is
//     unbalanced and cannot be replayed (fork provider's rule).
//   * system prompt: the parent's CURRENT composed prompt (catalog +
//     memories) — a fork inherits context.
//   * tools: registerSubagentChildTools — every builtin EXCEPT ask_user
//     (the parent UI is parked on this tool call; a nested ask would
//     deadlock), subagent (depth), remember (parent-session KV is not the
//     child's to write), and the job tools (the registry is parent-owned).
//   * sinks: ToolEvents forward to the parent UI lane; stream/reply sinks
//     are suppressed (the parent sees one final result, not the child's
//     streaming chatter).

#include <atomic>
#include <functional>
#include <vector>
#include <memory>
#include <string>

#include "core/llama_client.h"

namespace nexus {

class ContextManager;
class SkillManager;
class ToolManager;

class SubagentRunner {
 public:
  // Absolute delegation-depth cap (dsh depthLimit; default 1 — children
  // may not spawn children).
  static constexpr int kMaxSubagentDepth = 1;

  SubagentRunner(std::shared_ptr<ContextManager> ctx,
                 std::shared_ptr<SkillManager> skills,
                 LlamaConfig parentConfig,
                 std::string pluginLibDir = "tools/lib");
  ~SubagentRunner() = default;

  // Parent's composed system prompt provider (Agent wires
  // llama_->currentSystemPrompt()).
  void setSystemPromptProvider(std::function<std::string()> fn) {
    systemPromptProvider_ = std::move(fn);
  }
  // Child ToolEvent forwarding to the parent UI lane (Agent wires its
  // existing tool-event path).
  void setToolEventForwarder(
      std::function<void(const LlamaClient::ToolEvent&)> fn) {
    toolEventForwarder_ = std::move(fn);
  }
  // Active session (the parent the child forks from) — updated by the
  // Agent on setSession, like the jobs/remember scopes.
  void setSession(const std::string& s) { session_ = s; }
  const std::string& session() const { return session_; }

  // Run one child to completion. Returns the model-facing tool result on
  // success; `error` set on refusal/infrastructure failure. Runs the child
  // synchronously (see the threading contract above).
  std::string run(const std::string& description, const std::string& prompt,
                  const std::string& modelOverride, std::string& error);

  // === P3 parallel children =================================================
  // One delegated request/result pair. callId maps results back to the
  // caller's envelope tool-call id. testApiUrl overrides the child's
  // provider endpoint (TEST-ONLY — production leaves it empty).
  struct ChildRequest {
    std::string callId;
    std::string description;
    std::string prompt;
    std::string testApiUrl;
  };
  /// Per-child outcome. `body` is the child's final envelope text (the
  /// takeTurnResult contract) or the refusal/error text when !ok.
  /// tokensIn/Out come from the child instance's usage counters.
  /// `order` = the child's request index: runParallel returns results in
  /// REQUEST order (M2), not callId lexicographic order.
  struct ChildResult {
    std::string callId;
    std::string body;
    bool ok = false;
    long long tokensIn = 0;
    long long tokensOut = 0;
    std::size_t order = 0;
  };

  /// Bounds (config subagent.max_parallel / max_depth via Agent).
  void setMaxParallel(int n) { maxParallel_ = n > 0 ? n : 1; }
  void setMaxDepth(int d) { maxDepth_ = d; }

  /// Run N children concurrently on the CALLER'S thread (the worker, inside
  /// the parent's subagent tool round): waves of maxParallel_, one union
  /// poll over all live children's fds/deadlines, one pump per wake. No
  /// new threads; no mailbox admission (children are externally driven).
  /// `cancel` is checked every pump cycle: aborts with !ok results for
  /// every unfinished child. Depth refusal produces !ok bodies per child
  /// without any dispatch.
  std::vector<ChildResult> runParallel(std::vector<ChildRequest> children,
                                       const std::atomic<bool>& cancel);

 private:
  /// Shared child-session prep (run() + runParallel): durable seq-named
  /// session, depth KV, boundary history copy. Empty string + `error`
  /// set on failure; `seeded` reports copied rows for logging.
  std::string prepChildSession(int childDepth, long long& seeded,
                               const std::string& tag, std::string& error);
  int parentDepth() const;         // KV subagent.depth; 0 when absent
  std::string nextChildSession(std::string& error);

  std::shared_ptr<ContextManager> ctx_;
  std::shared_ptr<SkillManager> skills_;
  LlamaConfig parentConfig_;
  std::string pluginLibDir_;
  std::function<std::string()> systemPromptProvider_;
  std::function<void(const LlamaClient::ToolEvent&)> toolEventForwarder_;
  std::string session_;
  int maxParallel_ = 3;   // config subagent.max_parallel
  int maxDepth_ = 1;      // config subagent.max_depth (replaces the
                          // hardcoded cap for parallel; run() keeps the
                          // static constant for its own gate parity)
};

}  // namespace nexus

#endif  // NEXUS_SUBAGENT_H
