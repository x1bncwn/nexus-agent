#include "build_request_body.h"

#include <sstream>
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

  // Native function-calling: the industry-standard tool path (operator
  // ruling 2026-10-16 — no model-specific envelope machinery). When the
  // provider opts in AND a tools array was actually built, ship it with
  // tool_choice and DROP the strict-envelope response_format: the SERVER
  // structures tool_calls (the model never hand-writes a JSON envelope),
  // and the reply is prose. Providers without native support keep the
  // manual-envelope contract unchanged.
  const bool nativeTools = p.sendNativeTools && tools.isArray() && !tools.empty();
  if (nativeTools) {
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
  // GLM-5.x model card: chat scenarios should pass clear_thinking=true
  // explicitly (the template defaults it to false). Merged into the same
  // chat_template_kwargs object — creating it if enable_thinking didn't —
  // so templates that don't know the kwarg just ignore it.
  if (p.sendClearThinking && p.clearThinking) {
    req["chat_template_kwargs"]["clear_thinking"] = true;
  }
  // Reasoning effort (free-form string pass-through; values differ per model:
  // "low"/"medium"/"high"/"xhigh"/"very high"/"max" — do NOT enum-validate,
  // some providers accept longer lists). Sent whenever non-empty.
  //
  // THINKING OFF ⇒ NO REASONING KNOBS (2026-11-18 — the live distiller):
  // "reason as hard as you can" and "do not think" contradict each other,
  // and the distiller's provider block inherits the rotation-wide
  // `reasoning_effort` unless the body drops it. LIVE EVIDENCE (NIM,
  // 2026-11-18): the thinking model needs ~78s to answer "OK" even with
  // enable_thinking=false — the distiller's 300s budget is barely enough,
  // so the reason knobs must not survive a thinking-off provider. The bot's
  // distill provider ships neither (qt-irc-test's body builder has no
  // reasoning_effort at all).
  const bool thinkingOff = p.disableThinking;
  if (!thinkingOff && !p.reasoningEffort.empty()) {
    req["reasoning_effort"] = p.reasoningEffort;
  }
  // Reasoning budget: capability-gated (sendReasoningBudget — the
  // send_stream idiom). Models without budget support must not see the
  // field AT ALL, so the gate is opt-in and the wire path must resolve:
  // value>0 AND gate on AND non-empty path. Path shape is per-model
  // (reasoningBudgetParam): bare name = flat top-level field; dotted =
  // nested (vLLM chat_template_kwargs pass-through). A wrong guess is an
  // instant HTTP 400 "Unsupported parameter" — verified live, NIM glm-5.3.
  // A thinking-off provider never ships it (see above).
  if (!thinkingOff && p.sendReasoningBudget && p.reasoningBudgetTokens > 0 &&
      !p.reasoningBudgetParam.empty()) {
    Json::Int64 budget = static_cast<Json::Int64>(p.reasoningBudgetTokens);
    Json::Value* dst = &req;
    // Walk/create the path: "chat_template_kwargs.thinking_budget" →
    // req["chat_template_kwargs"]["thinking_budget"]. Note enable_thinking
    // (above) may already have created the parent — reuse it, don't clobber.
    std::string seg;
    std::istringstream path(p.reasoningBudgetParam);
    while (std::getline(path, seg, '.')) {
      if (!dst->isObject()) *dst = Json::Value(Json::objectValue);
      dst = &(*dst)[seg];
    }
    *dst = Json::Value(budget);
  }
  req["stream"] = (stream && p.sendStream);
  if (req["stream"].asBool()) {
    // Ask for a final usage chunk so per-turn token counts still show up in
    // the status bar — without this, OpenAI-compatible SSE streams omit
    // `usage` entirely and the counters stay at 0.
    req["stream_options"]["include_usage"] = true;
  }

  // response_format (the manual-envelope contract) ships ONLY on
  // manual-mode attempts. Under native tools it is suppressed — the
  // envelope schema would force the model's prose reply through the
  // JSON shape the native path just freed it from.
  if (p.sendResponseFormat && !nativeTools && !responseFormat.isNull()) {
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
