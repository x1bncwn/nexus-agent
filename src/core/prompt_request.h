#ifndef NEXUS_PROMPT_REQUEST_H
#define NEXUS_PROMPT_REQUEST_H

#include <string>

namespace nexus {

// The single message type on the inference worker's mailbox. Everything the
// UI asks the engine to do flows through here ordered FIFO:
//
//   Kind::Prompt  — a real user prompt: becomes one InflightRequest turn in
//                   processAsyncBatch (curl-multi state machine).
//   Kind::Control — an engine-adjacent command verb ("fetchModels",
//                   "compact", ...). Routed to the caller's ControlSink
//                   synchronously inline — it never becomes an InflightRequest
//                   (no HTTP flight, no state machine entry).
//
// nexus-agent delivers replies through in-process sinks, so a PromptRequest
// carries only the prompt text — no routing metadata.
struct PromptRequest {
  enum class Kind { Prompt, Control };
  Kind kind = Kind::Prompt;
  std::string prompt;  // prompt text, OR the control verb for Control kind
};

}  // namespace nexus

#endif  // NEXUS_PROMPT_REQUEST_H
