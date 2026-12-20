// Pins the tool_call_mode / send_tools provider knobs (2026-12-04
// one-transport-shape plan, Task 2). The mode is a CAPABILITY selector —
// who writes the call (server vs model), never what shape the call is:
// both modes ship the tools catalog and produce the native message.
//
// Compiles ../src/config.cpp itself (test_provider_pool does not link the
// loader; the MCP rigs that do are heavyweight). Pure logic: temp config
// files, no network, no DB.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

#include "config.h"

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

namespace {

std::string writeConfig(const std::string& tag, const std::string& body) {
  const std::string path =
      (std::filesystem::temp_directory_path() /
       ("knobs_" + tag + "_" + std::to_string(::getpid()) + ".json"))
          .string();
  { std::ofstream o(path); o << body; }
  return path;
}

agent::Config load(const std::string& tag, const std::string& body,
                   bool* okOut = nullptr) {
  agent::Config cfg;
  const std::string path = writeConfig(tag, body);
  const bool ok = agent::loadConfig(path, "", cfg);
  if (okOut) *okOut = ok;
  std::filesystem::remove(path);
  return cfg;
}

std::string providerBlock(const std::string& extra) {
  return R"({"inference":{"model":"m","providers":[)"
         R"({"name":"p","api_url":"http://127.0.0.1:1/v1/chat/completions",)"
         R"("api_key":"k","model":"m")" + extra + "}]}}";
}

void test_provider_schema_mode() {
  const agent::Config cfg =
      load("schema", providerBlock(R"(,"tool_call_mode":"schema")"));
  CHECK(cfg.llama.providers.size() == 1);
  if (cfg.llama.providers.empty()) return;
  CHECK(cfg.llama.providers[0].toolCallMode == nexus::ToolCallMode::schema);
}

void test_provider_native_mode() {
  const agent::Config cfg =
      load("native", providerBlock(R"(,"tool_call_mode":"native")"));
  CHECK(cfg.llama.providers.size() == 1);
  if (cfg.llama.providers.empty()) return;
  CHECK(cfg.llama.providers[0].toolCallMode == nexus::ToolCallMode::native);
}

void test_provider_inherits_rotation_mode() {
  const std::string body =
      R"({"inference":{"model":"m","tool_call_mode":"schema","providers":[)"
      R"({"name":"p","api_url":"http://127.0.0.1:1/v1/chat/completions",)"
      R"("api_key":"k","model":"m"}]}})";
  const agent::Config cfg = load("inherit", body);
  CHECK(cfg.llama.toolCallMode == nexus::ToolCallMode::schema);
  CHECK(cfg.llama.providers.size() == 1);
  if (cfg.llama.providers.empty()) return;
  CHECK(cfg.llama.providers[0].toolCallMode == nexus::ToolCallMode::schema);
}

void test_send_tools_false() {
  const agent::Config cfg =
      load("sendtools", providerBlock(R"(,"send_tools":false)"));
  CHECK(cfg.llama.providers.size() == 1);
  if (cfg.llama.providers.empty()) return;
  CHECK(cfg.llama.providers[0].sendTools == false);
}

void test_unknown_mode_falls_back() {
  bool ok = false;
  const agent::Config cfg =
      load("unknown", providerBlock(R"(,"tool_call_mode":"telepathy")"), &ok);
  CHECK(ok);  // an unknown value is a WARN, never a load failure
  CHECK(cfg.llama.providers.size() == 1);
  if (cfg.llama.providers.empty()) return;
  CHECK(cfg.llama.providers[0].toolCallMode == nexus::ToolCallMode::native);
}

void test_legacy_key_maps() {
  // The old send_native_tools key still loads (a stale local config.json
  // must keep working): true → native, false → schema.
  const agent::Config on =
      load("legacyon", providerBlock(R"(,"send_native_tools":true)"));
  CHECK(on.llama.providers.size() == 1);
  if (!on.llama.providers.empty())
    CHECK(on.llama.providers[0].toolCallMode == nexus::ToolCallMode::native);
  const agent::Config off =
      load("legacyoff", providerBlock(R"(,"send_native_tools":false)"));
  CHECK(off.llama.providers.size() == 1);
  if (!off.llama.providers.empty())
    CHECK(off.llama.providers[0].toolCallMode == nexus::ToolCallMode::schema);
}

void test_defaults() {
  const agent::Config cfg = load("defaults", providerBlock(""));
  CHECK(cfg.llama.toolCallMode == nexus::ToolCallMode::native);
  CHECK(cfg.llama.providers.size() == 1);
  if (cfg.llama.providers.empty()) return;
  CHECK(cfg.llama.providers[0].toolCallMode == nexus::ToolCallMode::native);
  CHECK(cfg.llama.providers[0].sendTools == true);
}

/// The USER-AGENT knob (2026-12-08): the chat client must identify ITSELF
/// instead of riding libcurl's default "curl/<version>". The rotation-wide
/// `inference.user_agent` is inherited by every provider; a per-provider
/// `user_agent` overrides it; an unset knob means "use the built-in
/// default".
void test_user_agent_inherits_and_overrides() {
  const std::string body =
      R"({"inference":{"model":"m","user_agent":"ua/rotation","providers":[)"
      R"({"name":"p","api_url":"http://127.0.0.1:1/v1/chat/completions",)"
      R"("api_key":"k","model":"m"},)"
      R"({"name":"q","api_url":"http://127.0.0.1:1/v1/chat/completions",)"
      R"("api_key":"k2","model":"m","user_agent":"ua/provider"}]}})";
  const agent::Config cfg = load("ua", body);
  CHECK(cfg.llama.userAgent == "ua/rotation");
  CHECK(cfg.llama.providers.size() == 2);
  if (cfg.llama.providers.size() != 2) return;
  CHECK(cfg.llama.providers[0].userAgent == "ua/rotation");
  CHECK(cfg.llama.providers[1].userAgent == "ua/provider");
}

void test_user_agent_default_is_the_builtin() {
  const agent::Config cfg = load("uadefault", providerBlock(""));
  CHECK(cfg.llama.userAgent.empty());
  CHECK(cfg.llama.providers.size() == 1);
  if (cfg.llama.providers.empty()) return;
  CHECK(cfg.llama.providers[0].userAgent.empty());
  // The BUILT-IN default is what the client sends when the knob is unset —
  // an identifiable agent name, never libcurl's "curl/<version>".
  CHECK(std::string(nexus::kDefaultUserAgent) ==
        "nexus-agent/0.1 (+coding agent)");
}

/// THE TOOL-LOOP CAP KNOB (2026-12-12): the number of tool ROUNDS one turn
/// may run before the engine takes the final (tool-free) step. 0 = unbounded
/// (opencode's "unset" shape). The default is 128 — a long legitimate task
/// (the live agent's 2026-12-11 turn) must fit, and the runaway defense
/// must stay.
void test_max_tool_iterations() {
  // The knob is read.
  {
    const agent::Config cfg = load(
        "cap_set", R"({"inference":{"model":"m","max_tool_iterations":200}})");
    CHECK(cfg.llama.maxToolIterations == 200);
  }
  // The key absent -> the built-in default (128).
  {
    const agent::Config cfg =
        load("cap_default", R"({"inference":{"model":"m"}})");
    CHECK(cfg.llama.maxToolIterations == 128);
  }
  // 0 = UNBOUNDED (the operator opts out of the runaway defense).
  {
    const agent::Config cfg = load(
        "cap_unbounded",
        R"({"inference":{"model":"m","max_tool_iterations":0}})");
    CHECK(cfg.llama.maxToolIterations == 0);
  }
}

}  // namespace

int main() {
  const auto preCwd = std::filesystem::current_path();
  std::filesystem::current_path(NEXUS_SOURCE_DIR);  // schema-active
  test_provider_schema_mode();
  test_provider_native_mode();
  test_provider_inherits_rotation_mode();
  test_send_tools_false();
  test_unknown_mode_falls_back();
  test_legacy_key_maps();
  test_defaults();
  test_user_agent_inherits_and_overrides();
  test_user_agent_default_is_the_builtin();
  test_max_tool_iterations();
  std::filesystem::current_path(preCwd);
  if (failures) {
    std::printf("provider_knobs: %d failure(s)\n", failures);
    return 1;
  }
  return 0;
}
