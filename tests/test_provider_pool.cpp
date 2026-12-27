// Unit tests for the ROLE-SPLIT provider pool (2026-11-18 — the live distiller
// fix). Pure logic, no network, no curl, no TUI.
//
// THE CONTRACT (the qt-irc-test port — the bot's clients.json provider
// blocks carry a `role` tag, and the MemorySeedWorker's generateDistill
// dispatches ONLY to the providers tagged for its role):
//
//   - a provider whose role is EMPTY or "assistant" belongs to the GENERAL
//     CHAT pool (the rotation the user's turns ride);
//   - a provider tagged with ANY OTHER role ("distill", ...) is RESERVED for
//     that role: it does NOT join the chat rotation (its endpoint, its key
//     and its model are the role's business), and it is only reachable by a
//     role-dispatched call;
//   - a role pool matches EXACTLY: the general-pool providers ("" /
//     "assistant") never answer a named role's call.
//
// WHY (the live evidence, 2026-11-18): the memory distiller's raw call rode
// the general pool, where the operator's rotation-wide `reasoning_effort:
// "max"` made the model reason for minutes — the 300s raw-call timeout fired
// before the first token, so no distilled record ever landed. The distill
// role lets the operator dedicate a provider (the bot's: nemotron-3.5-lightning
// with `disable_thinking: true` — 0.3s live vs 78s on the thinking model).
#include "../src/core/provider_pool.h"

#include <cstdio>
#include <string>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                                          \
  do {                                                                                       \
    if (!(cond)) {                                                                           \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
      ++g_failures;                                                                          \
    }                                                                                        \
  } while (0)

#define CHECK_EQ(a, b)                                                                       \
  do {                                                                                       \
    auto _a = (a);                                                                           \
    auto _b = (b);                                                                           \
    if (!(_a == _b)) {                                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b);           \
      ++g_failures;                                                                          \
    }                                                                                        \
  } while (0)

namespace {

nexus::Provider prov(const std::string& name, const std::string& role) {
  nexus::Provider p;
  p.name = name;
  p.role = role;
  p.apiUrl = "https://example.test/v1/chat/completions";
  p.apiKey = "key-" + name;
  p.model = "model-" + name;
  return p;
}

/// The operator's shape: three chat providers (role "assistant") + one
/// reserved for the distiller (role "distill").
std::vector<nexus::Provider> operatorPool() {
  return {prov("pool-1", "assistant"), prov("pool-2", "assistant"),
          prov("pool-3", "assistant"), prov("nim-distill", "distill")};
}

// 1. The role tags: "" and "assistant" are the general pool; "distill" is not.
static void test_general_role_predicate() {
  CHECK(nexus::isGeneralPoolRole(""));
  CHECK(nexus::isGeneralPoolRole("assistant"));
  CHECK(!nexus::isGeneralPoolRole("distill"));
  CHECK(!nexus::isGeneralPoolRole("subagent"));
}

// 2. The general pool KEEPS the chat providers and DROPS the reserved one.
static void test_general_pool_excludes_reserved_providers() {
  const auto pool = nexus::generalProviderPool(operatorPool());
  CHECK_EQ(pool.size(), 3u);
  for (const auto& p : pool) {
    CHECK(p.role != "distill");
    CHECK(p.name != "nim-distill");
  }
}

// 3. The role pool matches EXACTLY — the chat providers never answer the
//    distiller's call.
static void test_role_pool_matches_exactly() {
  const auto pool = nexus::roleProviderPool(operatorPool(), "distill");
  CHECK_EQ(pool.size(), 1u);
  CHECK_EQ(pool[0].name, std::string("nim-distill"));
  CHECK_EQ(pool[0].role, std::string("distill"));
  // An unmatched role yields an EMPTY pool (the caller reports the honest
  // error — it never silently borrows the chat rotation).
  CHECK_EQ(nexus::roleProviderPool(operatorPool(), "subagent").size(), 0u);
}

// 4. A provider with NO role tag (the bot's default) is general-pool ONLY —
//    it does NOT answer a named role's call.
static void test_untagged_provider_is_general_only() {
  std::vector<nexus::Provider> pool = {prov("plain", ""), prov("d", "distill")};
  CHECK_EQ(nexus::generalProviderPool(pool).size(), 1u);
  CHECK_EQ(nexus::roleProviderPool(pool, "distill").size(), 1u);
  CHECK_EQ(nexus::roleProviderPool(pool, "distill")[0].name, std::string("d"));
}

// 5. ORDER is preserved in both pools (the rotation's round-robin order is
//    the config's order — the split must not reshuffle it).
static void test_pool_order_is_preserved() {
  const auto pool = operatorPool();
  const auto general = nexus::generalProviderPool(pool);
  CHECK_EQ(general[0].name, std::string("pool-1"));
  CHECK_EQ(general[1].name, std::string("pool-2"));
  CHECK_EQ(general[2].name, std::string("pool-3"));
  const auto role = nexus::roleProviderPool(pool, nexus::kDistillRole);
  CHECK_EQ(role.size(), 1u);
  CHECK_EQ(role[0].name, std::string("nim-distill"));
}

// 6. The role tag the distiller uses.
static void test_distill_role_constant() {
  CHECK_EQ(std::string(nexus::kDistillRole), std::string("distill"));
  CHECK(nexus::isGeneralPoolRole(nexus::kGeneralRole));
}

// 7. The CHAT-POOL head (the D-class completion, 2026-12-26): the head is the
//    GENERAL pool's — a reserved provider first in config never seeds a
//    chat-side fact (the flat-model backfill, the model-list endpoint); the
//    degenerate ALL-RESERVED set falls back to the vector's head; ONLY an
//    empty vector yields nullptr.
static void test_chat_pool_head() {
  // Reserved FIRST — the head skips it.
  std::vector<nexus::Provider> all = {prov("nim-distill", "distill"),
                                      prov("pool-1", "assistant")};
  const nexus::Provider* head = nexus::chatPoolHead(all);
  CHECK(head != nullptr);
  if (head) CHECK_EQ(head->name, std::string("pool-1"));
  // An untagged provider is general too — same answer.
  all = {prov("plain", ""), prov("d", "distill")};
  head = nexus::chatPoolHead(all);
  CHECK(head != nullptr);
  if (head) CHECK_EQ(head->name, std::string("plain"));
  // Degenerate all-reserved — the fallback keeps the old shape.
  all = {prov("d1", "distill"), prov("s1", "subagent")};
  head = nexus::chatPoolHead(all);
  CHECK(head != nullptr);
  if (head) CHECK_EQ(head->name, std::string("d1"));
  // Empty — nullptr (the caller's honest path).
  CHECK(nexus::chatPoolHead(std::vector<nexus::Provider>{}) == nullptr);
}

}  // namespace

int main() {
  test_general_role_predicate();
  test_general_pool_excludes_reserved_providers();
  test_role_pool_matches_exactly();
  test_untagged_provider_is_general_only();
  test_pool_order_is_preserved();
  test_distill_role_constant();
  test_chat_pool_head();
  if (g_failures == 0) {
    std::printf("provider_pool: all passed\n");
    return 0;
  }
  std::fprintf(stderr, "provider_pool: %d failure(s)\n", g_failures);
  return 1;
}
