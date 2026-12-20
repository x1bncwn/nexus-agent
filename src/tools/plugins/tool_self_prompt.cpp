// self_prompt tool plugin — the agentic self-improvement loop. Queues a
// follow-up prompt TO THE CALLING AGENT that runs as the next turn after
// the current one completes (the host — Agent::selfPromptTrampoline —
// enqueues it onto the worker mailbox; FIFO ordering makes it the next
// turn). Bounded: the host rejects with nonzero once the consecutive
// self-prompt chain cap is hit; the next operator prompt resets it.
//
// Schema and description live in tools/tools.json; this file carries
// execution only (tool_abi.h contract).
#include "tool_abi.h"

#include <string>

#include "core/json_util.h"

namespace {

NexusToolSelfPromptFn g_selfPromptFn = nullptr;
void* g_selfPromptUserData = nullptr;

}  // namespace

extern "C" void tool_set_self_prompt_handler(NexusToolSelfPromptFn fn,
                                             void* userData) {
  g_selfPromptFn = fn;
  g_selfPromptUserData = userData;
}

extern "C" std::string tool_execute(const rapidjson::Value& args) {
  if (!args.IsObject() || !args.HasMember("prompt") ||
      !args["prompt"].IsString())
    return "Error: self_prompt needs {\"prompt\": string}";
  const std::string prompt = nexus::getString(args, "prompt");
  if (prompt.empty() ||
      prompt.find_first_not_of(" \t\r\n") == std::string::npos)
    return "Error: self_prompt prompt must be non-empty";
  if (!g_selfPromptFn)
    return "Error: no self-prompt channel wired (host not running?)";
  if (g_selfPromptFn(prompt.c_str(), g_selfPromptUserData) != 0)
    return "Error: self-prompt rejected — the consecutive self-prompt chain "
           "cap was reached; an operator prompt must intervene. Finish this "
           "turn with your best answer instead.";
  return "Self-prompt queued — it runs as your next turn after this one "
         "completes. Finish your current reply normally; do not re-send the "
         "same self_prompt this turn.";
}
