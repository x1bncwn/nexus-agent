#ifndef NEXUS_PROMPT_REQUEST_H
#define NEXUS_PROMPT_REQUEST_H

#include <string>

namespace nexus {

// A single prompt queued for async inference. nexus-agent delivers replies
// through an in-process reply sink, so a PromptRequest carries only the user
// prompt — no routing metadata.
struct PromptRequest {
  std::string prompt;
};

}  // namespace nexus

#endif  // NEXUS_PROMPT_REQUEST_H