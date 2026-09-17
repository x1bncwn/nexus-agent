#ifndef NEXUS_PROVIDER_H
#define NEXUS_PROVIDER_H

#include <string>

namespace nexus {

// One OpenAI-compatible LLM inference endpoint + its key + the
// provider-specific knobs that affect how the request body is shaped.
//
// Different OpenAI-compatible providers accept different request fields:
//   - `top_k` is llama-family-only; OpenAI rejects it.
//   - `max_completion_tokens` is OpenAI's newer name; most everyone else
//     uses `max_tokens`. Anthropic-style shims may use `max_output_tokens`.
//     We let the config choose the field name via maxTokensParam.
//   - `repetition_penalty` is llama-family-only.
//   - `frequency_penalty` is OpenAI-standard; GLM-5.2 accepts it.
//   - `seed` is OpenAI-standard and GLM-5.2 supports it; some OpenAI-compatible
//     shims reject it, so it's gated by `sendSeed` (default false to keep
//     legacy request bodies byte-identical). `seed = -1` is the conventional
//     "let the server pick" sentinel and only ships when sendSeed=true.
//   - `response_format` JSON-schema support varies wildly; gated by a flag.
//
// All fields have defaults so a minimal config block
//   `{"api_url": "...", "api_key": "...", "model": "..."}`
// inherits sensible behavior. Unset fields in a provider block fall back
// to the top-level LlamaConfig defaults (handled by collectProviders in
// bot_supervisor.cpp).
struct Provider {
  std::string name;            // optional, for display/log only
  std::string role;            // purpose tag: "assistant" (default/any), "subagent", etc.
                               // Empty string = participates in ALL roles (backward-compat default).
  std::string apiUrl;
  std::string apiKey;
  std::string model;

  // Knobs are double (NOT float): these values are serialized verbatim into
  // the request body by jsoncpp. A 32-bit float can't represent e.g. 0.95,
  // and the float→double widening makes jsoncpp emit "0.949999988079071" —
  // which at least one upstream (OpenRouter's Stealth provider, diagnosed
  // 2026-08-22) rejects with HTTP 400 "Provider returned error". Doubles
  // round-trip decimal config values cleanly.
  double temperature = 0.2;
  double topP = 0.7;
  int    topK = 20;
  int    maxTokens = 8192;
  double presencePenalty = 0.0;
  double frequencyPenalty = 0.0;
  double repetitionPenalty = 1.0;
  int    seed = -1;            // -1 = let server pick (only sent when sendSeed=true)

  // Name of the JSON field used to convey max output tokens. Defaults to
  // "max_tokens" (most providers). Use "max_completion_tokens" for newer
  // OpenAI; "max_output_tokens" for some Anthropic-style shims.
  std::string maxTokensParam = "max_tokens";

  // Per-provider context budget. 0 = inherit from top-level inference config.
  // Different models/providers have different context windows — this lets each
  // endpoint in the providers pool advertise its own size (deepseek: 128k,
  // glm: 200k, etc.) instead of one global.
  long long maxContextTokens = 0;
  long long reservedContextTokens = 0;  // 0 = inherit; < 0 = ?

  // Thinking-mode control (NVIDIA NIM): when true, the request carries
  // "chat_template_kwargs": {"enable_thinking": false} so think-capable
  // models (nemotron etc.) can't leak chain-of-thought into `content`.
  bool sendTopK = true;
  bool sendRepetitionPenalty = true;
  bool sendPresencePenalty = true;
  bool sendFrequencyPenalty = true;
  bool sendSeed = false;        // default off: keeps legacy request bodies byte-identical
  bool sendResponseFormat = true;

  // Streaming (SSE) support. true (default) = the provider accepts
  // stream:true; the transport streams ONLY when the caller also asks for it
  // (final control is per-call: buildRequestBody's `stream` param), so
  // non-streaming calls (nudges, compaction summaries) stay single-shot even
  // when this is true. Verified-live on NIM (pkimi probes): stream:true +
  // response_format keeps the model schema-bound per-delta.
  bool sendStream = true;

  // Native OpenAI function-calling. false (default) = manual envelope mode —
  // the model emits tool calls INSIDE the strict response_format envelope and
  // `tools`/`tool_choice` are never shipped. true = ship the native `tools`
  // array + `tool_choice` alongside the envelope; the model may then answer
  // with native message.tool_calls (handled by llama_client's fallback
  // branch and by the SSE adapter's tool_call_delta events).
  bool sendNativeTools = false;

  // SSE adapter name (see sse_adapter.h). "openai" (default), "nim"
  // (forwards to openai today — drift isolation), "anthropic" (stub).
  std::string sseAdapter = "openai";

  // DANGER ZONE: skip TLS certificate verification for this provider
  // (`insecure_skip_tls_verify: true` in config). Default false = curl's
  // normal verification. Exists for self-signed dev endpoints ONLY; every
  // request to this provider — including ones carrying the API key — becomes
  // MITM-able. The loader logs a loud WARN when this flips on.
  bool insecureSkipTlsVerify = false;

  // Thinking-mode control (NVIDIA NIM). DeepSeek reasoning models stream
  // nothing into `reasoning_content` unless the request carries
  // `chat_template_kwargs: {"enable_thinking": true}` — VERIFIED live (curl,
  // 2026-09-08): without the kwarg the stream yields only delta.content, no
  // reasoning deltas at all. So the knob is now a tri-state DEFAULT-ON:
  //   - enableThinking (default true)  -> ship {"enable_thinking": true}
  //   - disableThinking                -> ship {"enable_thinking": false}
  // When both are false no kwarg is sent (matches a non-reasoning provider).
  bool enableThinking = true;
  bool disableThinking = false;

  // Optional reasoning budget ("low"/"medium"/"high") forwarded as the
  // provider-side `reasoning_effort` field when non-empty. Models that don't
  // support it ignore it; models that do (NIM DeepSeek etc.) take it as a
  // request-level hint that tunes how much thinking is emitted.
  std::string reasoningEffort = "";  // "" = don't send

  // Reasoning budget cap, in tokens. 0 = unset (server default). Forwarded
  // as `reasoning_budget` — NIM's official field name (verified against the
  // NIM catalog curl example: "reasoning_budget":16384, flat top-level key).
  // Anthropic uses thinking.budget_tokens; don't use that shape — NIM is flat.
  long long reasoningBudgetTokens = 0;  // 0 = don't send
};

} // namespace nexus

#endif // NEXUS_PROVIDER_H
