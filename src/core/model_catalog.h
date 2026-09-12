#ifndef NEXUS_MODEL_CATALOG_H
#define NEXUS_MODEL_CATALOG_H

// Model → context-window catalog. NIM's /v1/models returns ONLY {id, object,
// created, owned_by} — no context_length (unlike Moonshot/Kimi, which is where
// kimi-cli reads it). opencode solves the same gap with a bundled catalog
// (models.dev) keyed by model id. This is the nexus-agent equivalent: a small
// built-in table consulted on setModel so the operator never hand-edits a
// `max_context_tokens` knob.
//
// Unknown ids resolve to kDefaultContextTokens (the common NIM 128k). Add rows
// as new models ship; whisper the source in the comment so it stays auditable.

namespace nexus {

constexpr long long kDefaultContextTokens = 128000;

// Longest-match lookup over the model id. Returns 0 when the id is empty or
// wholly unknown (caller falls back to kDefaultContextTokens).
inline long long catalogContextLength(const std::string& modelId) {
  if (modelId.empty()) return 0;

  // (substring, context_tokens). Order matters only for overlapping families;
  // these are distinct enough that first-match is fine.
  struct Entry { const char* key; long long ctx; };
  static const Entry kCatalog[] = {
      // DeepSeek V4 Pro / Flash — 1M token window (verified via opencode on NIM).
      {"deepseek-v4", 1000000},
      {"deepseek-v3.1", 1000000},
      {"deepseek-v3.2", 1000000},
      // DeepSeek R1 / V3 — 128k.
      {"deepseek-r1", 128000},
      {"deepseek-v3", 128000},
      {"deepseek-coder", 128000},
      // Qwen family.
      {"qwen3", 200000},
      {"qwen2.5", 128000},
     {"qwen2", 128000},
      // GLM family.
      {"glm-4.6", 200000},
      {"glm-4.5", 200000},
      {"glm-4", 128000},
      {"glm-5", 200000},
      // Llama family (NIM serves long-context variants; 128k is the floor).
      {"llama-4", 200000},
      {"llama-3.3", 128000},
      {"llama-3.1", 128000},
      {"llama-3.2", 128000},
      {"llama-2", 4096},
      // Misc NIM reasoning models.
      {"nemotron-nano-omni", 256000},
      {"nemotron", 128000},
      {"gemma-3", 128000},
      {"gemma-2", 8192},
      {"mistral-large", 128000},
      {"mistral", 128000},
      {"phi-4", 16000},
      {"phi-3", 128000},
      {"granite-34b", 128000},
      {"granite", 128000},
  };

  // Prefer the longest matching key so "deepseek-v4-pro-0813" beats "deepseek-v3".
  long long best = 0;
  size_t bestLen = 0;
  for (const auto& e : kCatalog) {
    const std::string key(e.key);
    if (modelId.find(key) != std::string::npos && key.size() > bestLen) {
      bestLen = key.size();
      best = e.ctx;
    }
  }
  return best;
}

}  // namespace nexus

#endif  // NEXUS_MODEL_CATALOG_H