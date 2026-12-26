#ifndef NEXUS_PROVIDER_H
#define NEXUS_PROVIDER_H

#include <string>

namespace nexus {

/// The BUILT-IN User-Agent for outgoing chat requests. The client must
/// identify ITSELF — libcurl's default ("curl/<version>") is an anonymous
/// client, and an operator asked for an identifiable agent name (2026-12-08).
/// Overridable per provider (`user_agent`) and rotation-wide
/// (`inference.user_agent`).
inline constexpr const char* kDefaultUserAgent = "nexus-agent/0.1 (+coding agent)";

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
/// Who WRITES the tool call on the wire (the shape is identical either way —
/// see assistant_reply.h). `native`: the server structures message.tool_calls.
/// `schema`: the model writes the same message as JSON text, framed by
/// response_format.
enum class ToolCallMode { native, schema };

struct Provider {
  std::string name;            // optional, for display/log only
  std::string role;            // purpose tag: "assistant" (default/any), "subagent", etc.
                               // Empty string = participates in ALL roles (backward-compat default).
  std::string apiUrl;
  std::string apiKey;
  std::string model;

  /// models.dev provider id this endpoint serves (e.g. "nvidia"). Links the
  /// provider to its catalog entry; empty = fall back to `name`, then to the
  /// ambiguity-safe global lookup. Used ONLY for context-window resolution —
  /// never for request routing and never matched against apiUrl.
  std::string catalogProvider;

  // Knobs are double (NOT float): these values are serialized verbatim into
  // the request body. A 32-bit float can't represent e.g. 0.95, and the
  // float→double widening made the writer emit "0.949999988079071" —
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

  // Thinking-mode control (NVIDIA NIM): when true, the request carries
  // "chat_template_kwargs": {"enable_thinking": false} so think-capable
  // models (nemotron etc.) can't leak chain-of-thought into `content`.
  bool sendTopK = false;               // llama-family only; OpenAI-style endpoints reject or ignore it
  bool sendRepetitionPenalty = false;  // llama-family only
  bool sendPresencePenalty = false;    // OpenAI-standard but opencode doesn't ship it; reduces request noise
  bool sendFrequencyPenalty = false;   // OpenAI-standard but opencode doesn't ship it; reduces request noise
  bool sendSeed = false;        // default off: keeps legacy request bodies byte-identical
  bool sendResponseFormat = true;

  // Streaming (SSE) support. true (default) = the provider accepts
  // stream:true; the transport streams ONLY when the caller also asks for it
  // (final control is per-call: buildRequestBody's `stream` param), so
  // non-streaming calls (nudges, compaction summaries) stay single-shot even
  // when this is true. Verified-live on NIM (pkimi probes): stream:true +
  // response_format keeps the model schema-bound per-delta.
  // Streaming capability/intent, one knob. In config-loaded pools this is
  // INHERITED from the top-level `inference.stream` (rotation-wide default,
  // config.cpp applyProviderBlock) with a per-provider send_stream override
  // for non-SSE stragglers. The struct default stays true ONLY for
  // hand-constructed Providers (rebuildKeyPool's legacy path, tests).
  bool sendStream = true;

  /// Carry `reasoning_content` on the assistant's HISTORY messages (2026-12-26
  /// reasoning mirror, Task 4). Default OFF — NIM/qwen4's acceptance of the
  /// field in history is UNVERIFIED; data-driven compat (AGENTS.md): the
  /// operator flips it per-provider after a live check. The writers always
  /// emit the member on the internal message shape; buildRequestBody STRIPS
  /// it per-attempt when this is false — the rotator may move to a provider
  /// with a different capability, so carriage is a per-attempt decision.
  bool sendReasoningHistory = false;

  /// Tool-call CARRIER selector (2026-12-04: a capability knob, NOT a shape
  /// switch). native = the server writes the call; schema = the model writes
  /// the SAME native assistant message inside `response_format`. Both modes
  /// ship the tools catalog, parse into the same AssistantReply, and append
  /// the same native history with role:"tool" results. The only wire
  /// difference is the response_format field. Default native (the industry
  /// shape); per-provider override of the rotation-wide inference default.
  ToolCallMode toolCallMode = ToolCallMode::native;

  /// Ship the `tools` catalog AND `tool_choice` in BOTH modes (default true).
  /// Escape hatch for a provider that 400s on the field — the model then
  /// still answers in the same shape, it just never saw the catalog.
  bool sendTools = true;

  // SSE adapter name (see sse_adapter.h). "openai" (default), "nim"
  // (forwards to openai today — drift isolation), "anthropic" (stub).
  std::string sseAdapter = "openai";

  /// The User-Agent this endpoint's requests carry. Empty = the built-in
  /// default (kDefaultUserAgent) — never libcurl's anonymous
  /// "curl/<version>". Inherited from the rotation-wide `user_agent` knob.
  std::string userAgent;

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

  // GLM-5.x chat-template flag (model card): "In the chat template
  // clear_thinking defaults to false; chat scenarios should pass
  // clear_thinking=true explicitly." Ships as
  // chat_template_kwargs.clear_thinking alongside enable_thinking; other
  // templates (DeepSeek etc.) ignore the extra kwarg.
  bool clearThinking = false;

  // Capability gate for clearThinking, the send_* idiom. Default FALSE
  // (operator ruling 2026-10-30): clear_thinking is a GLM-5.x chat-template
  // flag, so it must be OPT-IN per provider — a rotation-wide default of
  // true shipped it to every model (MiniMax on NIM included) on the
  // strength of "templates ignore unknown kwargs". Set
  // "send_clear_thinking": true on the GLM provider block to restore it.
  bool sendClearThinking = false;

  // Optional reasoning budget ("low"/"medium"/"high") forwarded as the
  // provider-side `reasoning_effort` field when non-empty. Models that don't
  // support it ignore it; models that do (NIM DeepSeek etc.) take it as a
  // request-level hint that tunes how much thinking is emitted.
  std::string reasoningEffort = "";  // "" = don't send

  // Reasoning budget cap, in tokens. 0 = unset (server default). Emitted
  // ONLY when sendReasoningBudget is true AND a wire path resolves (see
  // below) — models without budget support must not see the field at all
  // (glm-5.3 400s: "Unsupported parameter(s): reasoning_budget", verified
  // live 2026-09-26; its model card: budget is controlled by
  // reasoning_effort, no separate field).
  long long reasoningBudgetTokens = 0;  // 0 = don't send

  // Capability gate (the send_stream / send_native_tools idiom): opt-in
  // per provider. Off (or no resolvable wire path) ⇒ the budget never
  // ships, so non-supporting models in the rotation are safe by default.
  bool sendReasoningBudget = false;

  // Wire path for the budget VALUE above — bare name ("reasoning_budget")
  // ships flat at top level; dotted path ("chat_template_kwargs.xxx")
  // nests (vLLM passes chat_template_kwargs through to the model's Jinja
  // chat template, so the leaf must match what the TEMPLATE reads).
  // Per-model: NVIDIA nemotron-3.5 takes flat reasoning_budget (their
  // published prototype ships exactly that); other backends differ
  // (Anthropic: thinking.budget_tokens). Mirrors maxTokensParam.
  std::string reasoningBudgetParam = "";  // "" = don't send the budget at all

  // Silent-stream stall budget, SECONDS — how long a streaming attempt
  // may sit with no wire bytes (curl LOW_SPEED guard) / no visible deltas
  // (the appdata clock) before the zombie guards rotate it away. Both
  // guards read THIS value; they are deliberate mirrors. Default 60s (the
  // 2026-09-28 zombie-watch contract). Reasoning endpoints whose TTFB is
  // minutes of true wire silence raise it per provider: NIM glm-5.3
  // measured 55-70s+ to first byte (2026-10-15 live profile + curl probe)
  // — at 60 the guards rotate away a legitimately-thinking generation
  // and the turn dies with "all providers exhausted". A true zombie
  // (half-open socket) still rotates, just after the longer budget.
  int stallTimeoutS = 60;
};

} // namespace nexus

#endif // NEXUS_PROVIDER_H
