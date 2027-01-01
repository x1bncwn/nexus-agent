#ifndef NEXUS_RAW_GENERATE_H
#define NEXUS_RAW_GENERATE_H

/** @file raw_generate.h
 *  @brief The one-shot RAW-GENERATE reply contract — the chat-completion
 *         envelope unwrap as header-only pure logic (no curl, no client
 *         state) following the length_cut.h / envelope_text.h pattern, so
 *         tests/test_raw_generate.cpp pins it without linking LlamaClient.
 *
 *  THE CONTRACT:
 *   - the content member accepts BOTH wire shapes ✓ (the string form and
 *     the text-blocks array form ✓ — the codebase's dual-form content
 *     rule ✓); any other shape is NoContent ✓.
 *   - finish_reason RIDES the reply ✓ — "length" is a TRUNCATED reply ✓:
 *     the partial is never a complete answer ✓ (the one-shot has no
 *     continuation loop — the engine's auto-continuation belongs to the
 *     ASYNC path ✓ — so a cut degrades to the caller's failure handling ✓).
 *   - the reply channel is `content` ALONE ✓ — reasoning_content / refusal
 *     are NEVER borrowed ✓.
 *   - ambiguity emits NOTHING ✓ (the fail classes are exhaustive ✓).
 */

#include "core/json_util.h"

#include <string>

namespace nexus {

/// The raw generate's unwrap result ✓ — the fail class discriminates ✓
/// (a closed vocabulary ✓; `content` stays populated for the Truncated
/// class so the caller's log can name what was cut ✓).
struct RawGenerateResult {
  enum class Fail {
    None,       ///< the envelope carried the reply channel ✓
    ParseError, ///< the body is not a JSON object ✓
    NoChoices,  ///< choices missing/empty ✓
    NoMessage,  ///< choices[0].message missing/not an object ✓
    NoContent,  ///< the content member is absent or neither shape ✓
    Truncated,  ///< finish_reason=="length" ✓ (content carries the partial ✓)
  };

  std::string content;       ///< the reply channel's text ✓ ("" when none ✓)
  std::string finishReason;  ///< the choice's finish_reason ✓ ("" unknown ✓)
  Fail fail = Fail::None;    ///< the failure class ✓ (None = usable ✓)
};

/// Unwrap one chat-completion body ✓. Pure; callable from any thread ✓.
inline RawGenerateResult parseRawGenerateResult(const std::string& bodyJson) {
  RawGenerateResult out;
  rapidjson::Document root;
  if (!parseJsonObject(bodyJson, root)) {
    out.fail = RawGenerateResult::Fail::ParseError;
    return out;
  }
  if (!root.HasMember("choices") || !root["choices"].IsArray() ||
      root["choices"].Empty()) {
    out.fail = RawGenerateResult::Fail::NoChoices;
    return out;
  }
  const rapidjson::Value& choice = root["choices"][0];
  if (!choice.IsObject() || !choice.HasMember("message") ||
      !choice["message"].IsObject()) {
    out.fail = RawGenerateResult::Fail::NoMessage;
    return out;
  }
  out.finishReason = getString(choice, "finish_reason");

  const rapidjson::Value& message = choice["message"];
  if (!message.HasMember("content")) {
    out.fail = RawGenerateResult::Fail::NoContent;
    return out;
  }
  const rapidjson::Value& content = message["content"];
  if (content.IsString()) {
    out.content.assign(content.GetString(), content.GetStringLength());
  } else if (content.IsArray()) {
    // The text-blocks form ✓ — every block's `text` member concatenates ✓;
    // a block without one contributes nothing ✓ (no guessing ✓).
    for (const auto& block : content.GetArray()) {
      if (!block.IsObject() || !block.HasMember("text") ||
          !block["text"].IsString())
        continue;
      out.content.append(block["text"].GetString(),
                         block["text"].GetStringLength());
    }
  } else {
    out.fail = RawGenerateResult::Fail::NoContent;
    return out;
  }

  // The truncation contract ✓ — the structural classes above win ✓ (a
  // null content at "length" is NoContent ✓; the reason rides for the
  // diagnosis ✓).
  if (out.finishReason == "length")
    out.fail = RawGenerateResult::Fail::Truncated;
  return out;
}

}  // namespace nexus

#endif  // NEXUS_RAW_GENERATE_H