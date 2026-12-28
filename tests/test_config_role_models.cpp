// The role_models pins (the config-interface pass, Task 2 —
// plans/2026-12-22-config-interface-pass-plan.md).
//
// G3: per-role models are DECLARABLE — `inference.role_models` maps a role
// tag to the model its reserved providers run. Applied at LOAD time: a
// role-reserved provider that declares NO explicit `model` takes its
// role's model; an explicit `providers[].model` still wins (the operator's
// explicit choice outranks the role default). A general-pool provider is
// NEVER touched by role_models (its models are the chat surface's
// business — the D1 clobber class, in reverse).
//
// The two loader warns ride along (the design's "other issues"):
//   - L3 (the audit's finding): a provider block that resolves to NO
//     api_url (no block url AND no top-level default) WARNs at load —
//     today it silently vanishes from the rotation.
//   - The OVERLAY SHADOW warn: the .local.json merge is SHALLOW per
//     top-level member, so an overlay carrying an `inference` block
//     replaces the ENTIRE subtree — hiding UI-written inference.model /
//     role_models. The overlay still wins (the operator's overlay is
//     theirs); the shadow is WARNED, never silent.
//
// Structural checks only (the operator's rule): the tests assert on the
// loaded Config's fields, never on serialized text.
#include "config.h"

#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "core/json_util.h"
#include "core/logger.hpp"

namespace {

int failures = 0;

/// THE WARN CAPTURE (the Logger test seam — Task 2): every WARN line the
/// loader emits lands here; the warn pins assert on the LOUDNESS ✓ (the
/// row COUNT ✓). The warn WORDING is the product's ✓ never pinned ✓
/// (degraded per the campaign rule — a typed warning channel would
/// restore per-warn coverage, flagged in the audit plan ✓).
std::vector<std::string> g_warns;

/// GUARD (a clean RED, not a crash): the provider count is short — record
/// the failure so the caller skips its indexing. Until the schema declares
/// `role_models`, validation rejects the key and loadConfig fails (the
/// schema + the loader land together in this task); indexing a short vector
/// is the crash this guard prevents.
bool providersReady(const agent::Config& cfg, std::size_t need) {
  if (cfg.llama.providers.size() >= need) return true;
  std::printf("FAIL: providers=%zu < %zu (loadConfig likely rejected "
              "role_models before the schema declares it)\n",
              cfg.llama.providers.size(), need);
  ++failures;
  return false;
}

#define CHECK(cond)                                               \
  do {                                                            \
    if (!(cond)) {                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                 \
    }                                                             \
  } while (0)

/// The scratch root (mkdtemp — per-run unique, removed at exit).
std::string g_dir;

bool writeFile(const std::string& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(bytes.data(), (std::streamsize)bytes.size());
  return out.good();
}

// --- G3: role_models applies to a reserved provider with NO model ----------
void test_role_models_load() {
  const std::string path = g_dir + "/role-models.json";
  CHECK(writeFile(path, R"CFG({
  "inference": {
    "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
    "model": "minimaxai/minimax-m3.1-flash",
    "role_models": { "distill": "nvidia/nemotron-3.5-lightning-30b-a3b" },
    "providers": [
      { "name": "nim", "api_key": "nvapi-A" },
      { "name": "nim-distill", "role": "distill", "api_key": "nvapi-B" }
    ]
  }
}
)CFG"));
  agent::Config cfg;
  CHECK(agent::loadConfig(path, "", cfg));
  if (!providersReady(cfg, 2)) return;
  CHECK(cfg.llama.providers.size() == 2);
  // The reserved provider with NO explicit model takes its role's model.
  const nexus::Provider& distill = cfg.llama.providers[1];
  CHECK(distill.role == "distill");
  CHECK(distill.model == "nvidia/nemotron-3.5-lightning-30b-a3b");
  // The general-pool provider inherits the CHAT model, never a role's.
  const nexus::Provider& chat = cfg.llama.providers[0];
  CHECK(chat.model == "minimaxai/minimax-m3.1-flash");
}

// --- an explicit providers[].model wins over the role default ---------------
void test_explicit_model_wins() {
  const std::string path = g_dir + "/explicit-wins.json";
  CHECK(writeFile(path, R"CFG({
  "inference": {
    "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
    "model": "chat-model",
    "role_models": { "distill": "role-default-model" },
    "providers": [
      { "name": "nim", "api_key": "nvapi-A" },
      { "name": "nim-distill", "role": "distill", "api_key": "nvapi-B",
        "model": "explicit-distill-model" }
    ]
  }
}
)CFG"));
  agent::Config cfg;
  CHECK(agent::loadConfig(path, "", cfg));
  if (!providersReady(cfg, 2)) return;
  const nexus::Provider& distill = cfg.llama.providers[1];
  CHECK(distill.model == "explicit-distill-model");
}

// --- role_models must NEVER touch a general-pool provider --------------------
void test_role_models_skip_general_pool() {
  const std::string path = g_dir + "/general-untouched.json";
  CHECK(writeFile(path, R"CFG({
  "inference": {
    "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
    "providers": [
      { "name": "nim", "api_key": "nvapi-A" }
    ],
    "role_models": { "distill": "distill-model" }
  }
}
)CFG"));
  agent::Config cfg;
  CHECK(agent::loadConfig(path, "", cfg));
  if (!providersReady(cfg, 1)) return;
  const nexus::Provider& chat = cfg.llama.providers[0];
  // No inference.model declared: the chat provider falls back to the
  // pool head's model (the existing backfill) — a role's model never
  // leaks into the chat pool through role_models.
  CHECK(chat.role.empty());
  CHECK(chat.model.empty());  // no explicit model anywhere for it
}

// --- L3: a provider block with NO resolvable api_url warns at load -----------
void test_missing_api_url_warns() {
  const std::string path = g_dir + "/missing-url.json";
  // NO top-level api_url, and the second block carries none either.
  CHECK(writeFile(path, R"CFG({
  "inference": {
    "model": "m",
    "providers": [
      { "name": "ok", "api_url": "https://x/v1/chat/completions", "api_key": "k" },
      { "name": "no-url", "api_key": "k2" }
    ]
  }
}
)CFG"));
  agent::Config cfg;
  g_warns.clear();
  // The load SUCCEEDS (the block is dropped by the rotator later — the
  // warn is the honesty fix, not a new failure).
  CHECK(agent::loadConfig(path, "", cfg));
  // THE PIN: the loader is LOUD about the url-less provider ✓ — the warn
  // row fired ✓ (the COUNT carries it ✓; the wording + the provider name
  // inside it are the product's ✓ never pinned ✓ (degraded ✓)).
  CHECK(!g_warns.empty());
}

// --- The overlay shadow warn: the shallow merge hides owned keys -------------
// The .local.json overlay REPLACES the whole `inference` subtree when it
// carries one. If that overlay's inference block LACKS a key the baseline
// had (model / role_models — the UI's owned surface), the load WARNS:
// persistence through the writer would silently no-op behind the overlay.
void test_overlay_shadow_warns() {
  const std::string path = g_dir + "/base.json";
  CHECK(writeFile(path, R"CFG({
  "inference": {
    "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
    "model": "ui-written-model",
    "role_models": { "distill": "d" },
    "providers": [ { "name": "nim", "api_key": "nvapi-A" } ]
  }
}
)CFG"));
  const std::string overlay = g_dir + "/overlay.local.json";
  CHECK(writeFile(overlay, R"CFG({
  "inference": {
    "api_key": "nvapi-LIVE"
  }
}
)CFG"));
  agent::Config cfg;
  g_warns.clear();
  // The load succeeds — the overlay is the operator's and still wins —
  // but the shadow must be WARNED (asserted via the captured log seam):
  // the overlay's inference block lacks model/role_models the baseline
  // carried, so UI writes to those keys would silently no-op.
  CHECK(agent::loadConfig(path, overlay, cfg));
  CHECK(cfg.llama.model.empty());  // the overlay's inference replaced it
  // The shadow warn fired ✓ (the COUNT carries it ✓; the wording is the
  // product's ✓ never pinned ✓ (degraded ✓)).
  CHECK(!g_warns.empty());
}

// --- the comment_* documentation keys validate (the patternProperties) -------
// The config format carries inline documentation via `comment_*` keys (the
// example config's convention — "be better to be able to document in
// config"). The schema declares them via `patternProperties:
// {"^comment_": {}}` on the inference AND provider blocks, so the REAL
// valijson validation ACCEPTS them. This pins the capability end-to-end
// through the production validator (main's chdir makes validation run —
// it is skipped from build/tests/, where the schema is not found).
void test_comment_keys_validate() {
  const std::string path = g_dir + "/comment-keys.json";
  CHECK(writeFile(path, R"CFG({
  "inference": {
    "comment_model": "the chat model — inline documentation",
    "model": "chat-model",
    "comment_role_models": "per-role defaults — inline documentation",
    "role_models": { "distill": "distill-model" },
    "providers": [
      {
        "comment_name": "the chat provider — inline documentation",
        "name": "nim",
        "api_url": "https://x/v1/chat/completions",
        "api_key": "k"
      }
    ]
  }
}
)CFG"));
  agent::Config cfg;
  g_warns.clear();
  // THE GUARD: validation must actually be RUNNING for this pin to mean
  // anything. If the schema is not found from the cwd, loadConfig skips
  // validation and this test would pass trivially — so assert the schema
  // is reachable first (main chdir'd to the repo root for exactly this).
  if (::access("schemas/config.schema.json", R_OK) != 0) {
    std::printf("FAIL: schemas/config.schema.json not found from the cwd — "
                "valijson validation is SKIPPED, the comment pin would be "
                "meaningless (main's chdir failed?)\n");
    ++failures;
    return;
  }
  // The load SUCCEEDS — valijson's patternProperties accepts the comment_*
  // keys (a schema that rejected them would make loadConfig fail — the
  // exact class of bug this pins).
  CHECK(agent::loadConfig(path, "", cfg));
  if (!providersReady(cfg, 1)) return;
  CHECK(cfg.llama.providers[0].name == "nim");
}

// --- the flat-model backfill reads the GENERAL pool's head (the D-class) -----
void test_backfill_reads_general_pool_head() {
  const std::string path = g_dir + "/backfill-general.json";
  CHECK(writeFile(path, R"CFG({
  "inference": {
    "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
    "providers": [
      { "name": "nim-distill", "role": "distill", "api_key": "nvapi-B",
        "model": "distill-model" },
      { "name": "nim", "api_key": "nvapi-A", "model": "chat-model" }
    ]
  }
}
)CFG"));
  agent::Config cfg;
  CHECK(agent::loadConfig(path, "", cfg));
  if (!providersReady(cfg, 2)) return;
  // No inference.model: the flat field backfills from the GENERAL pool's
  // head (nim / chat-model) — the reserved head (nim-distill) must NOT seed
  // the chat model (the 2026-12-22 D-class at the load-time backfill).
  CHECK(cfg.llama.model == "chat-model");
}

// --- the memory-capture knobs (G5 Task 7): parse + defaults -----------------
void test_memory_capture_knobs() {
  const std::string path = g_dir + "/memory-knobs.json";
  CHECK(writeFile(path, R"CFG({
  "inference": {
    "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
    "model": "chat-model",
    "memory_capture": true,
    "memory_capture_min_tokens": 8000,
    "memory_capture_min_tool_calls": 5,
    "memory_condense": false,
    "memory_condense_min_new_records": 32,
    "memory_capture_role_fallback": true,
    "providers": [
      { "name": "nim", "api_key": "nvapi-A" }
    ]
  }
}
)CFG"));
  agent::Config cfg;
  CHECK(agent::loadConfig(path, "", cfg));
  CHECK(cfg.llama.memoryCapture);
  CHECK(cfg.llama.memoryCaptureMinTokens == 8000);
  CHECK(cfg.llama.memoryCaptureMinToolCalls == 5);
  CHECK(!cfg.llama.memoryCondense);
  CHECK(cfg.llama.memoryCondenseMinNewRecords == 32);
  CHECK(cfg.llama.memoryCaptureRoleFallback);
  // The DEFAULTS when absent ✓ (the audit's measured values ✓).
  const std::string path2 = g_dir + "/memory-knobs-defaults.json";
  CHECK(writeFile(path2, R"CFG({
  "inference": {
    "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
    "model": "chat-model",
    "providers": [
      { "name": "nim", "api_key": "nvapi-A" }
    ]
  }
}
)CFG"));
  agent::Config cfg2;
  CHECK(agent::loadConfig(path2, "", cfg2));
  CHECK(cfg2.llama.memoryCapture);
  CHECK(cfg2.llama.memoryCaptureMinTokens == 5000);
  CHECK(cfg2.llama.memoryCaptureMinToolCalls == 3);
  CHECK(cfg2.llama.memoryCondense);
  CHECK(cfg2.llama.memoryCondenseMinNewRecords == 16);
  // The fallback default ✓ — OFF (the reservation is deliberate ✓).
  CHECK(!cfg2.llama.memoryCaptureRoleFallback);
}

}  // namespace

int main() {
  char tmpl[] = "/tmp/nexus-rolemodels-XXXXXX";
  if (!::mkdtemp(tmpl)) {
    std::printf("FAIL mkdtemp\n");
    return 1;
  }
  g_dir = tmpl;

  // RUN FROM THE REPO ROOT: config.cpp's schema path is relative
  // ("schemas/config.schema.json"), so from build/tests/ the valijson
  // validation is SKIPPED (the schema is not found) — the role_models and
  // comment_* pins would then prove nothing about the production
  // validator. Chdir to the repo root (the binary lives at
  // <root>/build/tests/<bin>, so two levels up) so validation RUNS.
  {
    char exe[4096];
    const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
      exe[n] = '\0';
      std::string dir(exe);
      const auto p1 = dir.find_last_of('/');
      if (p1 != std::string::npos) dir.erase(p1);  // the binary's directory
      // Walk UP until the schema is reachable (robust to the binary's depth
      // — build/tests/<bin> is two levels under the repo root).
      for (int up = 0; up < 6; ++up) {
        if (::access((dir + "/schemas/config.schema.json").c_str(), R_OK) == 0)
          break;
        const auto p = dir.find_last_of('/');
        if (p == std::string::npos || p == 0) break;
        dir.erase(p);
      }
      ::chdir(dir.c_str());
    }
  }

  // THE WARN CAPTURE: install the Logger test seam once (every WARN line
  // the loader emits lands in g_warns; the warn pins assert on it).
  Logger::setTestSink([](const std::string& msg, Logger::Level lvl,
                         const std::string& module) {
    if (lvl == Logger::WARN && module == "config") g_warns.push_back(msg);
  });

  test_role_models_load();
  test_explicit_model_wins();
  test_role_models_skip_general_pool();
  test_missing_api_url_warns();
  test_overlay_shadow_warns();
  test_comment_keys_validate();
  test_backfill_reads_general_pool_head();
  test_memory_capture_knobs();

  ::unlink((g_dir + "/role-models.json").c_str());
  ::unlink((g_dir + "/explicit-wins.json").c_str());
  ::unlink((g_dir + "/general-untouched.json").c_str());
  ::unlink((g_dir + "/missing-url.json").c_str());
  ::unlink((g_dir + "/base.json").c_str());
  ::unlink((g_dir + "/overlay.local.json").c_str());
  ::unlink((g_dir + "/comment-keys.json").c_str());
  ::unlink((g_dir + "/backfill-general.json").c_str());
  ::unlink((g_dir + "/memory-knobs.json").c_str());
  ::unlink((g_dir + "/memory-knobs-defaults.json").c_str());
  ::rmdir(g_dir.c_str());

  if (failures > 0) {
    std::printf("config_role_models: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("config_role_models: all passed\n");
  return 0;
}
