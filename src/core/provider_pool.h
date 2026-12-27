#ifndef NEXUS_PROVIDER_POOL_H
#define NEXUS_PROVIDER_POOL_H

/// The ROLE-SPLIT provider pool (2026-11-18 — the live distiller fix).
///
/// THE SHAPE (the qt-irc-test port — the bot's clients.json provider blocks
/// carry a `role` tag, and the MemorySeedWorker's generateDistill dispatches
/// ONLY to the providers tagged for its role):
///
///   - a provider whose role is EMPTY or "assistant" belongs to the GENERAL
///     CHAT pool — the rotation the operator's turns ride;
///   - a provider tagged with ANY OTHER role ("distill", ...) is RESERVED for
///     that role: it does NOT join the chat rotation (its endpoint, its key
///     and its model are that role's business) and it is reachable only by a
///     role-dispatched call;
///   - a reserved role matches EXACTLY: the general-pool providers never
///     answer a named role's call.
///
/// WHY IT EXISTS (the live evidence, 2026-11-18): the memory distiller's
/// one-shot call rode the general pool, where the operator's rotation-wide
/// `reasoning_effort: "max"` made the model reason for MINUTES — the 300s
/// raw-call budget expired before the first token, so no distilled record
/// ever landed. Measured live against NIM with the same key:
///   - minimax-m3.1-flash, thinking ON   → ~3m20s to the first token;
///   - minimax-m3.1-flash, thinking OFF  → ~78s (still too slow for a
///     background distiller);
///   - nemotron-3.5-lightning-30b-a3b (the BOT's distill model), thinking
///     OFF → 0.3s, and it answered the JSON-array contract in 1.5s.
/// So the distiller needs its OWN endpoint — and its own role tag is how the
/// operator says so, without touching the chat rotation.
///
/// The rule is header-only and pure: the split is unit-tested without a
/// network, a provider or a TUI (tests/test_provider_pool.cpp).

#include <string>
#include <vector>

#include "provider.h"

namespace nexus {

/// The role tag of the GENERAL chat pool. An EMPTY role means the same
/// thing (the bot's default — "no tag" = the general pool).
inline constexpr const char* kGeneralRole = "assistant";

/// The role tag of the MEMORY DISTILLER's pool. A provider block tagged
/// `"role": "distill"` is reserved for the distiller's one-shot calls: it
/// leaves the chat rotation and answers the distiller instead.
inline constexpr const char* kDistillRole = "distill";

/// TRUE when `role` names the general chat pool ("" or "assistant").
inline bool isGeneralPoolRole(const std::string& role) {
  return role.empty() || role == kGeneralRole;
}

/// The GENERAL chat pool: every provider whose role is "" or "assistant".
/// Providers reserved for another role are EXCLUDED — they are not part of
/// the rotation a user's turn rides (and their declared context window must
/// not shrink the chat window either).
inline std::vector<Provider> generalProviderPool(
    const std::vector<Provider>& all) {
  std::vector<Provider> out;
  out.reserve(all.size());
  for (const auto& p : all) {
    if (isGeneralPoolRole(p.role)) out.push_back(p);
  }
  return out;
}

/// The pool RESERVED for `role` (exact tag match, config order preserved).
/// The general pool is NOT reachable through this function — it has its own
/// accessor (generalProviderPool) because "" and "assistant" both mean
/// "general", while a reserved role means exactly one tag.
inline std::vector<Provider> roleProviderPool(
    const std::vector<Provider>& all, const std::string& role) {
  std::vector<Provider> out;
  if (role.empty() || role == kGeneralRole) return out;
  for (const auto& p : all) {
    if (p.role == role) out.push_back(p);
  }
  return out;
}

/// The CHAT-facing head of the provider set: the GENERAL pool's first
/// provider — the rotation a chat call starts from — with the degenerate
/// ALL-RESERVED set falling back to the full vector's head (no worse than
/// the old providers.front()/providers[0] pick). nullptr ONLY when the set
/// is EMPTY.
///
/// WHY (the 2026-12-22 D-class, completed 2026-12-26): every chat-side
/// resolution that picked by ARRAY POSITION — the catalog scope, the
/// context-window floor, the model list, the flat-model backfill — was
/// hijacked by a role-RESERVED provider sitting first in config (the
/// distiller's endpoint/model/window scoped the CHAT). Position must never
/// decide chat semantics; the pool does. The pure seam is pinned in
/// tests/test_provider_pool.cpp; the consumers: catalogProviderFor, both
/// resolveContextWindow call sites, listModels, and the two flat-model
/// backfills (config.cpp's load + LlamaClient::init).
inline const Provider* chatPoolHead(const std::vector<Provider>& all) {
  for (const auto& p : all)
    if (isGeneralPoolRole(p.role)) return &p;
  return all.empty() ? nullptr : &all.front();
}

}  // namespace nexus

#endif  // NEXUS_PROVIDER_POOL_H
