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
// boundary (std::string, Json::Value, shared_ptr) — plugins and the host
// link the same system libstdc++/libjsoncpp, so the layouts match. This is
// the qt-irc-test contract verbatim, minus IRC-only pieces (host_ auto-
// inject) plus the couplings this codebase needs (jobs, skills, ask).
//
// REQUIRED symbol:
//   std::string tool_execute(const Json::Value& args)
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

#include <json/json.h>
#include <memory>
#include <string>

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

// The extern "C" linkage below is a SYMBOL-BOUNDARY contract only: the
// plugin and the host both link the SAME system libstdc++/libjsoncpp, so
// passing C++ types across is deliberate (see the file banner). Clang's
// -Wreturn-type-c-linkage flags the shape; it is silenced HERE so every
// consumer (plugins, host tool_manager, tests) compiles warning-free —
// the CMake side carries the same flag scoped to the plugin targets.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"
#endif

extern "C" {
std::string tool_execute(const Json::Value& args);
void tool_set_context_manager(std::shared_ptr<nexus::ContextManager> ctx);
void tool_set_job_registry(std::shared_ptr<nexus::JobRegistry> jobs);
void tool_set_skill_manager(std::shared_ptr<nexus::SkillManager> skills);
void tool_set_ask_handler(NexusToolAskFn fn, void* userData);
void tool_set_self_prompt_handler(NexusToolSelfPromptFn fn, void* userData);
void tool_set_subagent_runner(std::shared_ptr<nexus::SubagentRunner> runner);
void tool_set_session(const char* session);
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#endif  // NEXUS_TOOL_ABI_H
