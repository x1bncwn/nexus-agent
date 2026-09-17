#ifndef AGENT_INBOX_H
#define AGENT_INBOX_H

// DEPRECATED 2026-09-16: superseded by nexus::PromptRequest (kind + text in
// core/prompt_request.h) now that the worker loop IS the curl-multi dispatch
// loop. Kept for tests/QA archeology only; do not use in new code.

// The one message type the Agent's worker mailbox carries. Mailbox
// message types are identity-tagged by std::any/type_index, so ALL kinds
// flow through this single struct (a `kind` enum) to keep the queue ordered
// and the sender side trivial (concurrency::send(inferenceTid_, msg)).
//
// Two distinctions we'll want soon:
//   - Prompt: user text to run through the agent loop.
//   - FetchModels: kick off a GET {base}/models and, when the response
//     arrives, emit ModelsFetched + Info events.
//   - (future) Shutdown: explicit stop marker so stop() can signal a clean
//     drain of pending prompts before the worker joins.
//
// Anything carrying user-visible text should strip markdown fences and/or
// envelope braces before landing here (agent.cpp handles that at the
// receive() site).

#include <string>

namespace agent {

struct AgentInboxMsg {
  enum class Kind {
    Prompt,       // user chat prompt (text = user's prompt)
    FetchModels,  // fetch the provider's model catalog and emit ModelsFetched
    InitProject,  // run prompts/init.md as an agent turn → writes AGENTS.md
    CompactNow,   // force one summarization pass over the current history
    ShutdownHint, // owner is done; drains any pending prompts first
  };
  Kind kind;
  std::string text;  // valid for Prompt
};

}  // namespace agent

#endif  // AGENT_INBOX_H
