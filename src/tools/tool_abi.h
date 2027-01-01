#ifndef NEXUS_TOOL_ABI_H
#define NEXUS_TOOL_ABI_H

// Tool plugin ABI — the ONLY tool path (qt-irc-test tool_manager port,
// 2026-09-24). Every tool is a dlopen'd MODULE exporting these symbols;
// there is no compiled-in tool registry. tools.json declares name/
// description/parameters/handler; the ToolManager resolves `tool_execute`
// and the optional setters below at load time and re-resolves them on a
// forced reload (mtime short-circuit otherwise).
//
// Linkage: extern "C" so dlsym can find the names. C++ TYPES cross the
// boundary (std::string, rapidjson::Value, shared_ptr) — plugins and the
// host compile against the SAME header-only rapidjson (third_party/
// rapidjson) with the same flags, so the layouts match. This is the
// qt-irc-test contract verbatim, minus IRC-only pieces (host_ auto-
// inject) plus the couplings this codebase needs (jobs, skills, ask).
//
// REQUIRED symbol:
//   std::string tool_execute(const rapidjson::Value& args)
//     One call. Returns the tool result as the model sees it (plain text
//     or JSON envelope). Args were already schema-validated.
//
// OPTIONAL symbols (resolved with dlsym; absence is fine):
//   void tool_set_context_manager(std::shared_ptr<nexus::ContextManager>)
//     Called right after dlopen when the manager holds a context store.
//   void tool_set_job_registry(std::shared_ptr<nexus::JobRegistry>)
//     Background-jobs runtime (worker-thread-only; see core/job_registry.h).
//   void tool_set_skill_manager(std::shared_ptr<nexus::SkillManager>)
//     Skill registry (catalog lives in the system prompt; body loads via
//     the skill tool).
//   void tool_set_ask_handler(AskFn fn, void* userData)
//     ask_user's blocking channel: fn parks the worker until the UI
//     answers. Returns 0 on success; nonzero = cancelled/unanswered.
//   void tool_set_self_prompt_handler(NexusToolSelfPromptFn fn, void* userData)
//     self_prompt's channel: fn queues a follow-up turn for the calling
//     agent itself (the agentic self-improvement loop). Returns 0 on
//     success; nonzero = rejected (chain cap reached / shutting down).
//   void tool_set_session(const char* session)
//     Session scope push (the manager also injects `session` into args for
//     any tool whose schema declares it — the qt-irc host_ pattern).

#include "core/json_util.h"

#include <atomic>
#include <memory>
#include <string>
#include <utility>

namespace nexus {
class ContextManager;
class JobRegistry;
class SkillManager;
}  // namespace nexus

// Ask channel: `question` in, answer copied to `out` (cap `outCap`).
// Returns 0 on success.
using NexusToolAskFn = int (*)(const char* question, char* out, int outCap,
                              void* userData);

// Self-prompt channel: `prompt` in. Returns 0 on success; nonzero =
// rejected (consecutive-chain cap reached, or the agent is stopping).
using NexusToolSelfPromptFn = int (*)(const char* prompt, void* userData);

namespace nexus {
class SubagentRunner;
}  // namespace nexus

// === The plugin-global shared owner (2026-12-08) =========================
//
// A plugin's injected collaborator lives in a file-local GLOBAL. The host
// re-publishes it whenever the session changes
// (ToolManager::pushStateToPlugins), which runs on the UI THREAD, while
// the worker thread may be inside tool_execute reading it.
//
// THE TRAP: for a NON-CONST lvalue std::shared_ptr, operator-> returns
// the RAW pointer and makes NO temporary copy — so `g_ctx->method()` holds
// NO reference for the duration of the call. A concurrent publish can drop
// the last reference and FREE the object while the call is running: a
// use-after-free (the `history` tool's segfault).
//
// THE FIX: the injected collaborator lives in a `PluginOwner<T>` ✓ —
// publish and consume through its atomic store/load ✓. The atomic LOAD
// returns a COPY that holds a reference, so the pointee cannot be
// destroyed while the caller holds it. (std::atomic<shared_ptr> is
// C++20; the atomic free functions are C++11 and work here.)
//
// THE COMPILE-TIME GUARD: `PluginOwner` has NO `operator->` ✓ — so the
// trap cannot be written ✓ — a method call straight through the injected
// owner does not COMPILE ✓ (the compiler is the oracle ✓). This is what
// caught the four plugins the audit found still on the raw global ✓
// (2026-12-11) ✓ — a source-grep guard ✓ can be defeated by a COMMENT ✓;
// this cannot ✓.
//
// Full analysis: plans/reference-notes/plugin-abi-shared-ptr-race.md

namespace nexus {

/// A plugin's injected collaborator — published and consumed ATOMICALLY.
///
/// THREADING: the host publishes (the UI thread ✓) while the worker
/// thread acquires (the tool call ✓). The store and the load are atomic
/// ✓, so the slot never exposes a torn pointer ✓.
///
/// THE TRAP IS A COMPILE ERROR ✓: this type has NO `operator->` ✓ — a
/// method call straight through the owner ✓ (`g_jobs.listJobs(...)` ✓)
/// does not compile ✓. The trap was invisible for months ✓ because the
/// global was a plain `std::shared_ptr` ✓ — and the defect reached four
/// plugins ✓ (the 2026-12-11 audit's D2 finding ✓) — with only a
/// source-grep to catch it ✓ (and a grep a COMMENT can defeat ✓).
///
/// The compiler is the oracle ✓: `acquire()` returns a COPY ✓ that
/// holds a reference ✓ for the call's duration ✓ — so the object cannot
/// be freed under the running call ✓ (the use-after-free ✓).
template <typename T>
class PluginOwner {
 public:
  PluginOwner() = default;
  PluginOwner(const PluginOwner&) = delete;
  PluginOwner& operator=(const PluginOwner&) = delete;

  /// Publish (the host's setter side) — atomic ✓.
  void publish(std::shared_ptr<T> value) {
    std::atomic_store(&slot_, std::move(value));
  }

  /// Acquire (the plugin's read side) — atomic ✓. Returns a COPY that
  /// holds a reference ✓: the pointee cannot be freed while the caller
  /// holds the copy ✓. Call the methods through the RETURNED copy ✓ —
  /// there is no other way to reach the object ✓.
  std::shared_ptr<T> acquire() const {
    return std::atomic_load(&slot_);
  }

 private:
  std::shared_ptr<T> slot_;
};

}  // namespace nexus

// The extern "C" linkage below is a SYMBOL-BOUNDARY contract only: the
// plugin and the host both compile the SAME rapidjson headers, so passing
// C++ types across is deliberate (see the file banner). Clang's
// -Wreturn-type-c-linkage flags the shape; it is silenced HERE so every
// consumer (plugins, host tool_manager, tests) compiles warning-free —
// the CMake side carries the same flag scoped to the plugin targets.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"
#endif

extern "C" {
std::string tool_execute(const rapidjson::Value& args);
void tool_set_context_manager(std::shared_ptr<nexus::ContextManager> ctx);
void tool_set_job_registry(std::shared_ptr<nexus::JobRegistry> jobs);
void tool_set_skill_manager(std::shared_ptr<nexus::SkillManager> skills);
void tool_set_ask_handler(NexusToolAskFn fn, void* userData);
void tool_set_self_prompt_handler(NexusToolSelfPromptFn fn, void* userData);
void tool_set_subagent_runner(std::shared_ptr<nexus::SubagentRunner> runner);
void tool_set_session(const char* session);
void tool_set_web_search_api_key(const char* key);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif  // NEXUS_TOOL_ABI_H
