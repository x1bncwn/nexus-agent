#ifndef NEXUS_BUILD_REQUEST_BODY_H
#define NEXUS_BUILD_REQUEST_BODY_H

#include <string>

#include "core/json_util.h"
#include "provider.h"

namespace nexus {

// Pure, side-effect-free helper that shapes an OpenAI-compatible
// chat-completion request body for a single provider. This is the
// unit-testable seam between the rotator (which picks a Provider) and
// curl_easy_perform (which sends the body): no curl, no mutex, no i/o.
//
//   `messages`        — pre-built message array (system + user + tool history).
//                        Must be an ARRAY value; it is deep-copied into the
//                        returned document (the caller keeps ownership).
//   `tools`           — OpenAI native tools array. Emitted whenever
//                        p.sendTools is true AND the array is non-empty —
//                        in BOTH tool_call_modes (the schema carrier needs
//                        the same catalog the native carrier sends).
//   `responseFormat`  — the native assistant-message schema's
//                        response_format (assistant_reply.h), or null.
//                        Shipped ONLY in ToolCallMode::schema, when
//                        p.sendResponseFormat holds and it is non-null:
//                        that one field IS the difference between the
//                        carriers. The native carrier never ships it.
//   `sendToolChoice`  — selects tool_choice "auto" (true) vs "none"
//                        (false) whenever the catalog ships.
//   `suppressTools`   — the TOOL-FREE request (2026-12-12, the max-steps
//                        final step): the catalog AND the tool_choice are
//                        omitted, so the model cannot name a tool at all
//                        (opencode's `toolChoice: "none"` + no catalog).
//                        A tool_choice without a catalog is rejected by
//                        some providers — both members go together.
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
//   - p.sendTools          : if false, tools/tool_choice never ship (the
//                         escape hatch for a provider that 400s on them).
//   - p.toolCallMode       : native (default) = the server writes the call;
//                         schema = the model writes the SAME native message
//                         inside response_format. One shape, two carriers.
rapidjson::Document buildRequestBody(const Provider& p,
                                     const rapidjson::Value& messages,
                                     const rapidjson::Value& tools,
                                     const rapidjson::Value& responseFormat,
                                     bool sendToolChoice,
                                     bool stream = false,
                                     bool suppressTools = false);

// Serialize a request body to its exact wire form. Single source of truth
// for how LLM request JSON becomes bytes — callers (llama_client's attempt
// arming) MUST use this instead of a local writer.
//
// Why precision matters here: a double written with 17 significant digits
// turns 0.95 into "0.94999999999999996" — numerically faithful but at least
// one upstream (OpenRouter's Stealth provider, HTTP 400 "Provider returned
// error", diagnosed 2026-08-22) rejects such values. RapidJSON's Writer
// emits the SHORTEST round-trip form ("0.95"), which is both faithful and
// accepted; the pin lives in tests/test_build_request_body.cpp.
std::string serializeRequestBody(const rapidjson::Value& req);

/// Clamp the OUTPUT token budget so the request fits the model's context
/// window. max_tokens is the OUTPUT budget and the prompt tokens ride ON
/// TOP of it: a config that sets max_tokens equal to the context window
/// makes every request exceed it, and NIM rejects the whole turn with
///   HTTP 400 {"details":{"type":"context_length","limit":262144,
///                         "actual":262324}}
/// (verified live 2026-10-30 on NIM minimaxai/minimax-m3.1-flash).
///
/// `promptTokens` is the estimated prompt occupancy (chars/4 heuristic);
/// `margin` is the headroom kept for the estimate's error. Returns
/// `maxTokens` unchanged when it already fits, or the largest budget that
/// does. An unknown window (contextWindow <= 0) means "unresolved" and
/// leaves the budget untouched — the caller warns instead of guessing.
inline int clampOutputBudget(int maxTokens,
                             int contextWindow,
                             int promptTokens,
                             int margin = 2048) {
  if (contextWindow <= 0 || maxTokens <= 0) return maxTokens;
  const long long room =
      static_cast<long long>(contextWindow) - promptTokens - margin;
  if (room <= 0) return maxTokens;  // the prompt alone already overflows
  return room < maxTokens ? static_cast<int>(room) : maxTokens;
}

/// The prompt occupancy of a request, estimated from the EXACT bytes that
/// go on the wire.
///
/// Why the wire bytes and not the message contents (2026-12-11): the
/// content-only estimate missed every assistant message's `tool_calls`
/// arguments — the measured gap was 13% of the whole prompt (estimate
/// 113,105 vs the provider's 127,756 for the same request), SIX TIMES the
/// clamp's 2048-token margin. The clamp then granted an output budget
/// ~12,500 tokens larger than the window allowed, and NIM rejects that with
/// HTTP 400 {"details":{"type":"context_length"}}.
///
/// The heuristic is the same chars/4 as estimateTokens() (context_compaction.h)
/// — applied to the whole request instead of to a content string. The
/// provider's own count for an OpenAI-shaped request matches the wire bytes
/// to within ~1% (measured: body 507,749 B → 126,937 estimated vs
/// usage.prompt_tokens 127,756), so the clamp's margin covers the rest.
inline int estimateWirePromptTokens(const std::string& wireBody) {
  return static_cast<int>(wireBody.size() / 4);
}

} // namespace nexus

#endif // NEXUS_BUILD_REQUEST_BODY_H
