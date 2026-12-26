#include "build_request_body.h"

#include <sstream>
#include <string>

#include "core/json_util.h"

namespace nexus {

rapidjson::Document buildRequestBody(const Provider& p,
                                     const rapidjson::Value& messages,
                                     const rapidjson::Value& tools,
                                     const rapidjson::Value& responseFormat,
                                     bool sendToolChoice,
                                     bool stream,
                                     bool suppressTools) {
  rapidjson::Document req;
  req.SetObject();
  auto& alloc = req.GetAllocator();
  req.AddMember("model", makeString(p.model, alloc), alloc);
  {
    rapidjson::Value msgs;
    msgs.CopyFrom(messages, alloc);
    // STRIP THE REASONING (2026-12-26 reasoning mirror, Task 4): when the
    // provider does not accept `reasoning_content` in history, it is removed
    // from the request's COPY — the caller's messages keep the member for a
    // rotated attempt whose provider may have the capability. The
    // wire-occupancy estimator runs on THIS serialized body, so the clamp
    // counts what actually ships (the 2026-12-11 contract).
    if (!p.sendReasoningHistory) {
      for (auto& m : msgs.GetArray()) {
        if (!m.IsObject()) continue;
        const auto role = m.FindMember("role");
        if (role == m.MemberEnd() || !role->value.IsString()) continue;
        if (std::string(role->value.GetString(),
                        role->value.GetStringLength()) != "assistant")
          continue;
        m.EraseMember("reasoning_content");
      }
    }
    req.AddMember("messages", msgs, alloc);
  }

  // ONE request, TWO carriers (2026-12-04): the tools catalog + tool_choice
  // ship in BOTH modes whenever sendTools allows and the array is non-empty.
  // The schema carrier needs the same catalog the native carrier sends —
  // the model writes the same call the server would have structured.
  // The modes differ by response_format ONLY (see the bottom of this fn).
  //
  // THE TOOL-FREE REQUEST (2026-12-12, the max-steps final step): the
  // engine's LAST request of a turn that hit the tool-iteration cap ships
  // NO catalog and NO tool_choice — the model physically cannot name a
  // tool (opencode's `toolChoice: "none"` + no catalog). A tool_choice
  // without a catalog is rejected by some providers, so BOTH members are
  // omitted together.
  const bool shipTools =
      !suppressTools && p.sendTools && tools.IsArray() && !tools.Empty();
  if (shipTools) {
    rapidjson::Value t;
    t.CopyFrom(tools, alloc);
    req.AddMember("tools", t, alloc);
    req.AddMember("tool_choice",
                  makeString(sendToolChoice ? "auto" : "none", alloc), alloc);
  } else {
    (void)tools;
    (void)sendToolChoice;
  }
  req.AddMember("temperature", makeDouble(p.temperature), alloc);
  req.AddMember("top_p", makeDouble(p.topP), alloc);
  if (p.sendTopK) {
    req.AddMember("top_k", makeInt(p.topK), alloc);
  }
  // max tokens field name is per-provider (max_tokens | max_completion_tokens
  // | max_output_tokens). We only emit one; if the provider's chosen name
  // is empty we fall back to "max_tokens".
  const std::string maxName = p.maxTokensParam.empty() ? std::string("max_tokens")
                                                      : p.maxTokensParam;
  req.AddMember(rapidjson::Value(maxName, alloc), makeInt(p.maxTokens), alloc);
  if (p.sendPresencePenalty) {
    req.AddMember("presence_penalty", makeDouble(p.presencePenalty), alloc);
  }
  if (p.sendFrequencyPenalty) {
    req.AddMember("frequency_penalty", makeDouble(p.frequencyPenalty), alloc);
  }
  if (p.sendRepetitionPenalty) {
    req.AddMember("repetition_penalty", makeDouble(p.repetitionPenalty), alloc);
  }
  // seed is sent only when explicitly enabled: some OpenAI-compatible shims
  // reject it. seed = -1 is the conventional "let the server pick" sentinel.
  if (p.sendSeed && p.seed >= 0) {
    req.AddMember("seed", makeInt(p.seed), alloc);
  }
  // Thinking-mode control (NVIDIA NIM). VERIFIED live: DeepSeek streams
  // reasoning_content ONLY when chat_template_kwargs.enable_thinking=true is
  // shipped — omit it and you get content-only deltas (no reasoning at all).
  //   enableThinking  (default) -> {"enable_thinking": true}
  //   disableThinking            -> {"enable_thinking": false}
  if (p.disableThinking || p.enableThinking) {
    rapidjson::Value kwargs(rapidjson::kObjectType);
    kwargs.AddMember("enable_thinking", makeBool(!p.disableThinking), alloc);
    req.AddMember("chat_template_kwargs", kwargs, alloc);
  }
  // GLM-5.x model card: chat scenarios should pass clear_thinking=true
  // explicitly (the template defaults it to false). Merged into the same
  // chat_template_kwargs object — creating it if enable_thinking didn't —
  // so templates that don't know the kwarg just ignore it.
  if (p.sendClearThinking && p.clearThinking) {
    if (!req.HasMember("chat_template_kwargs") ||
        !req["chat_template_kwargs"].IsObject()) {
      req.AddMember("chat_template_kwargs",
                    rapidjson::Value(rapidjson::kObjectType), alloc);
    }
    req["chat_template_kwargs"].AddMember("clear_thinking", makeBool(true),
                                          alloc);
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
    req.AddMember("reasoning_effort", makeString(p.reasoningEffort, alloc),
                  alloc);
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
    rapidjson::Value* dst = &req;
    // Walk/create the path: "chat_template_kwargs.thinking_budget" →
    // req["chat_template_kwargs"]["thinking_budget"]. Note enable_thinking
    // (above) may already have created the parent — reuse it, don't clobber.
    std::string seg;
    std::istringstream path(p.reasoningBudgetParam);
    while (std::getline(path, seg, '.')) {
      if (!dst->IsObject()) dst->SetObject();
      auto it = dst->FindMember(seg.c_str());
      if (it == dst->MemberEnd()) {
        dst->AddMember(rapidjson::Value(seg, alloc),
                       rapidjson::Value(rapidjson::kObjectType), alloc);
        it = dst->FindMember(seg.c_str());
      }
      dst = &it->value;
    }
    *dst = makeInt64(p.reasoningBudgetTokens);
  }
  const bool doStream = stream && p.sendStream;
  req.AddMember("stream", makeBool(doStream), alloc);
  if (doStream) {
    // Ask for a final usage chunk so per-turn token counts still show up in
    // the status bar — without this, OpenAI-compatible SSE streams omit
    // `usage` entirely and the counters stay at 0.
    rapidjson::Value streamOptions(rapidjson::kObjectType);
    streamOptions.AddMember("include_usage", makeBool(true), alloc);
    req.AddMember("stream_options", streamOptions, alloc);
  }

  // response_format is the SCHEMA carrier's one extra field: the model
  // writes the SAME native assistant message (assistant_reply.h) that the
  // server would have structured. The native carrier never ships it.
  if (p.toolCallMode == ToolCallMode::schema && p.sendResponseFormat &&
      !responseFormat.IsNull()) {
    rapidjson::Value rf;
    rf.CopyFrom(responseFormat, alloc);
    req.AddMember("response_format", rf, alloc);
  }
  return req;
}

std::string serializeRequestBody(const rapidjson::Value& req) {
  // RapidJSON's Writer emits the SHORTEST round-trip form of a double:
  // 0.95 is "0.95", never a 17-significant-digit
  // "0.94999999999999996" (which at least one upstream rejected with
  // HTTP 400). The pin lives in tests/test_build_request_body.cpp.
  return serializeJson(req);
}

} // namespace nexus
