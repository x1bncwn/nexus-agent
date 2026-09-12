#ifndef NEXUS_BUILD_REQUEST_BODY_H
#define NEXUS_BUILD_REQUEST_BODY_H

#include <json/json.h>
#include "provider.h"

namespace nexus {

// Pure, side-effect-free helper that shapes an OpenAI-compatible
// chat-completion request body for a single provider. This is the
// unit-testable seam between the rotator (which picks a Provider) and
// curl_easy_perform (which sends the body): no curl, no mutex, no i/o.
//
//   `messages`        — pre-built message array (system + user + tool history)
//   `tools`           — OpenAI native tools array. Emitted ONLY when
//                        p.sendNativeTools is true AND the array is non-empty
//                        (see below). Ignored otherwise.
//   `responseFormat`  — loaded JSON-schema response_format, or null when
//                        no schema is active. Shipped on EVERY turn
//                        (initial, follow-up, nudge) when configured +
//                        non-null; the strict envelope {messages, tool_calls}
//                        has room for both channels.
//   `sendToolChoice`  — under p.sendNativeTools, selects tool_choice
//                        "auto" (true) vs "none" (false). Ignored otherwise.
//   `stream`          — this call wants SSE streaming. `stream:true` only
//                        ships when BOTH this is true AND p.sendStream (the
//                        per-provider capability gate) holds.
//
// Honors these per-provider toggles on `p`:
//   - p.maxTokensParam   : the JSON key used for the output token budget
//                          ("max_tokens" | "max_completion_tokens" |
//                           "max_output_tokens"). Empty -> "max_tokens".
//   - p.sendTopK         : if false, the top_k field is suppressed (NIM and
//                         OpenAI reject it).
//   - p.sendRepetitionPenalty : if false, suppresses repetition_penalty
//                         (it's llama-family-only).
//   - p.sendPresencePenalty    : if false, suppresses presence_penalty.
//   - p.sendResponseFormat     : if false, suppresses response_format even
//                         when one is provided (provider schema rejects it).
//   - p.sendStream             : if false, stream:true never ships.
//   - p.sendNativeTools        : if false (default), tools/tool_choice are
//                         never emitted (manual envelope contract).
Json::Value buildRequestBody(const Provider& p,
                             const Json::Value& messages,
                             const Json::Value& tools,
                             const Json::Value& responseFormat,
                             bool sendToolChoice,
                             bool stream = false);

// Serialize a request body to its exact wire form. Single source of truth
// for how LLM request JSON becomes bytes — callers (llama_client's attempt
// arming) MUST use this instead of a local StreamWriterBuilder.
//
// Why precision matters here: jsoncpp's default is 17 significant digits,
// which writes the double 0.95 as "0.94999999999999996". That's numerically
// faithful but at least one upstream (OpenRouter's Stealth provider, HTTP 400
// "Provider returned error", diagnosed 2026-08-22) rejects such values.
// 6 significant digits round-trips every knob this codebase uses cleanly
// ("0.95", "0.8", "1") while staying far inside any knob's meaningful range.
std::string serializeRequestBody(const Json::Value& req);

} // namespace nexus

#endif // NEXUS_BUILD_REQUEST_BODY_H
