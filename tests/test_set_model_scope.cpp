// THE setModel POOL-SCOPE (the operator, 2026-12-24).
//
// THE DEFECT: the model picker (setModel) did `for (auto& p :
// config_.providers) p.model = model;` — it clobbered EVERY provider's model,
// including role-RESERVED ones. The operator's distiller deliberately carries
// a small fast model; one /model change silently re-pointed the distiller at
// the chat model (and children inheriting parentConfig_ rode the clobber).
//
// THE FIX: setModel updates ONLY the GENERAL-pool providers ("" /
// "assistant"); role-reserved providers keep their own model / `role_models`
// default. Plus the context gauge PERSISTS across the switch (the operator:
// "picking a new model should not reset context occupancy … it should just be
// there") — zeroing it misreports the context and disarms the compaction
// trigger against the new window.
//
// Deterministic: a fake catalog resolver (no network), the same seam
// test_set_model_lock uses. The providers' (role, model) pairs are read via
// LlamaClient::providerRoleModel().

#include <cstdio>
#include <string>
#include <vector>

#include "core/llama_client.h"

namespace {

int failures = 0;

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

/// A config with a CHAT provider (assistant) + a RESERVED distill provider
/// carrying its OWN model — the clobber's victim.
nexus::LlamaConfig poolConfig() {
  nexus::LlamaConfig cfg;
  cfg.apiUrl = "http://127.0.0.1:9/v1/chat/completions";  // never dialed
  cfg.apiKey = "test";
  cfg.model = "chat-old";
  cfg.memoryCapture = false;
  nexus::Provider chat;
  chat.name = "chat-1";
  chat.role = "assistant";
  chat.apiUrl = cfg.apiUrl;
  chat.apiKey = "k";
  chat.model = "chat-old";
  nexus::Provider distill;
  distill.name = "distill-1";
  distill.role = "distill";
  distill.apiUrl = cfg.apiUrl;
  distill.apiKey = "k";
  distill.model = "distill-model";
  cfg.providers = {chat, distill};
  return cfg;
}

void test_picker_does_not_clobber_reserved_roles() {
  nexus::LlamaClient client;
  client.init(poolConfig());
  // A fake resolver: setModel's catalog resolve must not touch the network.
  client.setCatalogResolver(
      [](const std::string&, const std::string&) { return 128000LL; });

  client.setModel("chat-new");

  // The flat chat model follows the picker.
  CHECK(client.getModel() == "chat-new");
  const auto pm = client.providerRoleModel();
  bool chatFollowed = false;
  bool distillKept = false;
  for (const auto& roleModel : pm) {
    if (roleModel.first == "assistant")
      chatFollowed = (roleModel.second == "chat-new");
    if (roleModel.first == "distill")
      distillKept = (roleModel.second == "distill-model");
  }
  CHECK(chatFollowed && "the general-pool provider follows the picker");
  CHECK(distillKept &&
        "the reserved distill provider KEEPS its own model (no clobber)");
}

}  // namespace

int main() {
  test_picker_does_not_clobber_reserved_roles();
  if (failures == 0) {
    std::printf("PASS: test_set_model_scope\n");
    return 0;
  }
  std::printf("test_set_model_scope: %d failure(s)\n", failures);
  return 1;
}
