#ifndef NEXUS_REPLY_PARSE_H
#define NEXUS_REPLY_PARSE_H

/** @file reply_parse.h
 * The ONE reply-classification decision (2026-12-04 one-transport-shape
 * plan, Task 4): given the carrier mode and the raw reply, produce the
 * typed AssistantReply and say whether the turn ends in prose, runs tool
 * calls, or is malformed.
 *
 * PURE: no nudge, no salvage, no client state — those stay in
 * llama_client.cpp. Both carriers land in the same AssistantReply
 * (assistant_reply.h); nothing downstream may branch on the carrier again.
 */

#include "core/assistant_reply.h"
#include "core/provider.h"

#include <string>

namespace nexus {

/// What the engine should do with a parsed reply.
enum class ReplyOutcome {
  finalReply,  ///< Prose terminal reply (toolCalls empty).
  toolCalls,   ///< At least one call to execute (content may still carry prose).
  malformed    ///< Parse/validation failure — the caller nudges or salvages.
};

/// Classify one reply. `message` is the chat-completion message object — the
/// NATIVE carrier's reply AND, on the SCHEMA carrier, the source of the
/// model's separate THINKING channel (its `reasoning_content`; the envelope
/// the model writes as text is `content`). `content` is the SCHEMA carrier's
/// JSON text (ignored on the native carrier). On success `out` owns the typed
/// reply; on malformed `err` says why (entry index included).
inline ReplyOutcome classifyReply(ToolCallMode mode,
                                  const rapidjson::Value& message,
                                  const std::string& content,
                                  AssistantReply& out, std::string& err) {
  const bool ok = (mode == ToolCallMode::schema)
                      ? parseSchemaMessage(content, out, err)
                      : parseNativeMessage(message, out, err);
  if (!ok) return ReplyOutcome::malformed;
  // THE SCHEMA CARRIER'S REASONING LIFT (2026-12-26 reasoning mirror, Task 6
  // extension): in schema mode the model writes the native message as TEXT
  // (the envelope `content`) and its THINKING channel is SEPARATE — the
  // synthesized `message`'s reasoning_content, which parseSchemaMessage does
  // not read (it parses the envelope). Lift it onto the reply as the leading
  // Reasoning part so the mirror works on BOTH carriers (the 2026-12-04
  // one-shape ruling: NO DIFFERENCE). The native carrier already reads it
  // (parseNativeMessage reads message.reasoning_content).
  if (mode == ToolCallMode::schema && message.IsObject() &&
      message.HasMember("reasoning_content") &&
      message["reasoning_content"].IsString()) {
    const std::string r(message["reasoning_content"].GetString(),
                        message["reasoning_content"].GetStringLength());
    if (!r.empty()) out.parts.insert(out.parts.begin(), makeReasoningPart(r));
  }
  return out.hasToolCalls() ? ReplyOutcome::toolCalls
                            : ReplyOutcome::finalReply;
}

}  // namespace nexus

#endif  // NEXUS_REPLY_PARSE_H
