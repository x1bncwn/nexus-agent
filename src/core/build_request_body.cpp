#include "build_request_body.h"

#include <string>

namespace nexus {

Json::Value buildRequestBody(const Provider& p,
                             const Json::Value& messages,
                             const Json::Value& tools,
                             const Json::Value& responseFormat,
                             bool sendToolChoice,
                             bool stream) {
  Json::Value req;
  req["model"] = p.model;
  req["messages"] = messages;

  // Native function-calling: off by default (manual envelope contract). When
  // the provider opts in AND a tools array was actually built, ship it with
  // the OpenAI tool_choice knob alongside the (still-present) response_format
  // envelope — providers that support both get native calls, envelope replies.
  if (p.sendNativeTools && tools.isArray() && !tools.empty()) {
    req["tools"] = tools;
    req["tool_choice"] = sendToolChoice ? "auto" : "none";
  } else {
    (void)tools;
    (void)sendToolChoice;
  }
  req["temperature"] = p.temperature;
  req["top_p"] = p.topP;
  if (p.sendTopK) {
    req["top_k"] = p.topK;
  }
  // max tokens field name is per-provider (max_tokens | max_completion_tokens
  // | max_output_tokens). We only emit one; if the provider's chosen name
  // is empty we fall back to "max_tokens".
  const std::string maxName = p.maxTokensParam.empty() ? std::string("max_tokens")
                                                      : p.maxTokensParam;
  req[maxName] = p.maxTokens;
  if (p.sendPresencePenalty) {
    req["presence_penalty"] = p.presencePenalty;
  }
  if (p.sendFrequencyPenalty) {
    req["frequency_penalty"] = p.frequencyPenalty;
  }
  if (p.sendRepetitionPenalty) {
    req["repetition_penalty"] = p.repetitionPenalty;
  }
  // seed is sent only when explicitly enabled: some OpenAI-compatible shims
  // reject it. seed = -1 is the conventional "let the server pick" sentinel.
  if (p.sendSeed && p.seed >= 0) {
    req["seed"] = p.seed;
  }
  // Thinking-mode control (NVIDIA NIM). VERIFIED live: DeepSeek streams
  // reasoning_content ONLY when chat_template_kwargs.enable_thinking=true is
  // shipped — omit it and you get content-only deltas (no reasoning at all).
  //   enableThinking  (default) -> {"enable_thinking": true}
  //   disableThinking            -> {"enable_thinking": false}
  if (p.disableThinking || p.enableThinking) {
    req["chat_template_kwargs"] = Json::Value(Json::objectValue);
    req["chat_template_kwargs"]["enable_thinking"] = !p.disableThinking;
  }
  // Reasoning effort (free-form string pass-through; values differ per model:
  // "low"/"medium"/"high"/"xhigh"/"very high"/"max" — do NOT enum-validate,
  // some providers accept longer lists). Sent whenever non-empty.
  if (!p.reasoningEffort.empty()) {
    req["reasoning_effort"] = p.reasoningEffort;
  }
  if (p.reasoningBudgetTokens > 0) {
    req["reasoning_budget"] = Json::Value(static_cast<Json::Int64>(
        p.reasoningBudgetTokens));
  }
  req["stream"] = (stream && p.sendStream);
  if (req["stream"].asBool()) {
    // Ask for a final usage chunk so per-turn token counts still show up in
    // the status bar — without this, OpenAI-compatible SSE streams omit
    // `usage` entirely and the counters stay at 0.
    req["stream_options"]["include_usage"] = true;
  }

  // response_format is ALWAYS shipped when configured and non-null. Under the
  // manual tool-call design it is the source of truth for output shape on
  // every turn (initial, follow-up, nudge): its envelope {messages, tool_calls}
  // has room for both channels, so there is no need to suppress it.
  if (p.sendResponseFormat && !responseFormat.isNull()) {
    req["response_format"] = responseFormat;
  }
  return req;
}

std::string serializeRequestBody(const Json::Value& req) {
  Json::StreamWriterBuilder wb;
  wb["indentation"] = "";
  // See header comment: jsoncpp's 17-significant-digit default turns 0.95
  // into "0.94999999999999996", which at least one upstream rejects with
  // HTTP 400. 6 significant digits round-trips every knob cleanly.
  wb["precision"] = 6;
  wb["precisionType"] = "significant";
  return Json::writeString(wb, req);
}

} // namespace nexus
