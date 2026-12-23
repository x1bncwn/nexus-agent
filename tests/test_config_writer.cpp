// The config writer's pins (the config-interface pass, Task 1 —
// plans/2026-12-22-config-interface-pass-plan.md, spec:
// plans/2026-12-22-config-interface-pass-design.md).
//
// THE WRITER'S CONTRACT (the plan's Interface block): every UI-driven
// config.json write goes through ONE module — read the current file, write
// it verbatim to the transient backup (`<path>.bak`), parse the original,
// apply the owned-key patches, serialize (PrettyWriter, 2-space), write
// `<path>.new`, fsync, rename over the target (POSIX rename = the one
// commit point), delete the backup. ANY failure restores the original
// bytes and returns false with a non-empty err. A MISSING file is an
// error, never a create. UI-thread-only (the single writer).
//
// THE PINS (the plan's Review Focus #1/#2/#6 + Task 1 Step 1 — the
// failure modes no happy-path test would otherwise catch):
//   1. KEY PRESERVATION — the file carries LIVE API KEYS (gitignored for
//      exactly that reason): a patch loses NOTHING (every member, every
//      value, every member ORDER survives a UI write).
//   2. ATOMICITY — a failed write leaves the ORIGINAL bytes intact and NO
//      .bak/.new litter (a torn config.json on a crash mid-write is the
//      anti-goal A3).
//   3. THE COMMIT POINT — a successful write leaves the patched content
//      and no temp files.
//   4. REMOVE PATCHES — an existing key is deleted; a missing key is a
//      no-op SUCCESS (the persistence-shadow fix clears keys through this).
//   5. A MISSING FILE IS AN ERROR — never a silent create.
//
// Structural checks only — the pins walk the DOM (names, order, values),
// never string-match serialized text.
#include "core/config_writer.h"
#include "core/json_util.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int failures = 0;

#define CHECK(cond)                                               \
  do {                                                            \
    if (!(cond)) {                                                \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                 \
    }                                                             \
  } while (0)

/// The scratch root (mkdtemp — per-run unique, removed at exit).
std::string g_dir;

/// A config-shaped fixture carrying live-shaped API keys, nested objects,
/// arrays and unknown operator keys — representative of the operator's
/// real config.json (the design's constraint C1: the writer must preserve
/// every member).
const char* kFixture = R"CFG({
  "inference": {
    "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
    "model": "minimaxai/minimax-m3.1-flash",
    "temperature": 0.2,
    "role_models": { "distill": "nvidia/nemotron-3.5-lightning-30b-a3b" },
    "my_operator_note": "hand-tuned"
  },
  "providers": [
    {
      "name": "nim",
      "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
      "api_key": "nvapi-LIVE_SHAPED_KEY_XXXXXXXX",
      "model": "minimaxai/minimax-m3.1-flash"
    },
    {
      "name": "nim-distill",
      "role": "distill",
      "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
      "api_key": "nvapi-LIVE_SHAPED_KEY_YYYYYYYY",
      "model": "nvidia/nemotron-3.5-lightning-30b-a3b",
      "disable_thinking": true
    }
  ],
  "subagent": { "max_parallel": 8, "max_depth": 1 },
  "mcp_servers": [],
  "an_unknown_operator_key": { "nested": [1, 2, 3, "tail"] }
}
)CFG";

bool writeFile(const std::string& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(bytes.data(), (std::streamsize)bytes.size());
  return out.good();
}

std::string readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

bool fileExists(const std::string& path) {
  struct stat st;
  return ::stat(path.c_str(), &st) == 0;
}

/// Parse `text` as a JSON object (the typed-parse contract) or CHECK-fail.
rapidjson::Document parseDoc(const std::string& text) {
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJsonObject(text, doc, &err));
  return doc;
}

/// DEEP EQUAL, MEMBER-ORDER-SENSITIVE (the writer must preserve order, not
/// just presence). Returns false on the first difference.
bool sameTree(const rapidjson::Value& a, const rapidjson::Value& b) {
  if (a.GetType() != b.GetType()) return false;
  switch (a.GetType()) {
    case rapidjson::kObjectType: {
      if (a.MemberCount() != b.MemberCount()) return false;
      auto ia = a.MemberBegin();
      auto ib = b.MemberBegin();
      for (; ia != a.MemberEnd(); ++ia, ++ib) {
        if (std::strcmp(ia->name.GetString(), ib->name.GetString()) != 0)
          return false;
        if (!sameTree(ia->value, ib->value)) return false;
      }
      return true;
    }
    case rapidjson::kArrayType: {
      if (a.Size() != b.Size()) return false;
      for (rapidjson::SizeType i = 0; i < a.Size(); ++i)
        if (!sameTree(a[i], b[i])) return false;
      return true;
    }
    default:
      return a == b;
  }
}

/// One owned-key set: inference.model = "new-chat-model".
std::vector<nexus::ConfigPatch> setModelPatch(const char* model) {
  std::vector<nexus::ConfigPatch> patches;
  nexus::ConfigPatch p;
  p.path = {"inference", "model"};
  p.value.SetString(rapidjson::StringRef(model));
  patches.push_back(std::move(p));
  return patches;
}

/// One owned-key remove: `path`.
std::vector<nexus::ConfigPatch> removePatch(
    std::initializer_list<const char*> path) {
  std::vector<nexus::ConfigPatch> patches;
  nexus::ConfigPatch p;
  for (const char* seg : path) p.path.push_back(seg);
  p.remove = true;
  p.value.SetNull();
  patches.push_back(std::move(p));
  return patches;
}

// --- 1. KEY PRESERVATION ------------------------------------------------
// The live-shaped keys, the unknown operator keys, the nested arrays —
// everything except the patched key survives byte-for-value, in ORDER.
void test_preserves_every_member() {
  const std::string path = g_dir + "/cfg-preserve.json";
  CHECK(writeFile(path, kFixture));

  std::string err;
  CHECK(nexus::saveConfigKeys(path, setModelPatch("new-chat-model"), err));

  const rapidjson::Document after = parseDoc(readFile(path));
  const rapidjson::Document before = parseDoc(kFixture);

  // The top-level member ORDER survives.
  CHECK(after.MemberCount() == before.MemberCount());
  {
    auto ia = after.MemberBegin();
    auto ib = before.MemberBegin();
    for (; ia != after.MemberEnd(); ++ia, ++ib)
      CHECK(std::strcmp(ia->name.GetString(), ib->name.GetString()) == 0);
  }

  // The patched key took the new value.
  CHECK(nexus::getString(after["inference"], "model") == "new-chat-model");

  // The unknown nested key + the sibling values survive.
  CHECK(nexus::getString(after["inference"], "my_operator_note") ==
        "hand-tuned");
  CHECK(nexus::getDouble(after["inference"], "temperature") == 0.2);

  // The providers array is UNTOUCHED (the live-shaped keys included) —
  // the clobber class this pass exists to prevent starts with a writer
  // that loses keys.
  CHECK(sameTree(after["providers"], before["providers"]));

  // The role_models object survives the chat-model patch (a role pick and
  // a chat pick must not erase each other's owned keys).
  CHECK(sameTree(after["inference"]["role_models"],
                 before["inference"]["role_models"]));

  // Everything else at the top level is deep-equal.
  CHECK(sameTree(after["subagent"], before["subagent"]));
  CHECK(sameTree(after["mcp_servers"], before["mcp_servers"]));
  CHECK(sameTree(after["an_unknown_operator_key"],
                 before["an_unknown_operator_key"]));
}

// --- 2. MEMBER ORDER PRESERVED -------------------------------------------
// The re-serialize must not reorder members (the operator's hand-tuned
// file keeps its shape through a UI write).
void test_key_order_preserved() {
  const std::string path = g_dir + "/cfg-order.json";
  CHECK(writeFile(path, kFixture));

  std::string err;
  CHECK(nexus::saveConfigKeys(
      path, setModelPatch("minimaxai/minimax-m3.1-flash"), err));

  const rapidjson::Document after = parseDoc(readFile(path));
  const rapidjson::Document before = parseDoc(kFixture);
  auto ia = after.MemberBegin();
  auto ib = before.MemberBegin();
  for (; ia != after.MemberEnd(); ++ia, ++ib) {
    CHECK(std::strcmp(ia->name.GetString(), ib->name.GetString()) == 0);
  }
  // And nested: the inference object's own member order.
  {
    const rapidjson::Value& ain = after["inference"];
    const rapidjson::Value& bin = before["inference"];
    CHECK(ain.MemberCount() == bin.MemberCount());
    auto ja = ain.MemberBegin();
    auto jb = bin.MemberBegin();
    for (; ja != ain.MemberEnd(); ++ja, ++jb)
      CHECK(std::strcmp(ja->name.GetString(), jb->name.GetString()) == 0);
  }
}

// --- 3. ATOMICITY: a failed write restores, leaves no litter --------------
// The deterministic failure: a patch whose path traverses THROUGH a string
// value (inference.model is a string; "deep" cannot be a member of it).
// The apply must fail, the ORIGINAL bytes must survive, and the transient
// backup must be gone (the restore path is the anti-torn guarantee, A3).
void test_atomicity_failed_write_restores() {
  const std::string path = g_dir + "/cfg-atomic.json";
  CHECK(writeFile(path, kFixture));
  const std::string originalBytes = readFile(path);

  std::vector<nexus::ConfigPatch> patches;
  {
    nexus::ConfigPatch p;
    p.path = {"inference", "model", "deep"};  // traverses through a STRING
    p.value.SetString(rapidjson::StringRef("x"));
    patches.push_back(std::move(p));
  }
  std::string err;
  CHECK(!nexus::saveConfigKeys(path, std::move(patches), err));
  CHECK(!err.empty());

  // The original file is BYTE-IDENTICAL.
  CHECK(readFile(path) == originalBytes);
  // No litter: the backup is consumed by the restore, the .new is gone.
  CHECK(!fileExists(path + ".bak"));
  CHECK(!fileExists(path + ".new"));
}

// --- 4. THE RENAME IS THE ONLY COMMIT POINT --------------------------------
// A successful write leaves the patched content and NO temp files.
void test_rename_is_the_commit_point() {
  const std::string path = g_dir + "/cfg-commit.json";
  CHECK(writeFile(path, kFixture));

  std::string err;
  CHECK(nexus::saveConfigKeys(path, setModelPatch("new-chat-model"), err));
  CHECK(err.empty());

  const rapidjson::Document after = parseDoc(readFile(path));
  CHECK(nexus::getString(after["inference"], "model") == "new-chat-model");
  CHECK(!fileExists(path + ".bak"));
  CHECK(!fileExists(path + ".new"));
}

// --- 5. REMOVE PATCHES ------------------------------------------------------
// An existing key is deleted (the persistence-shadow fix clears the
// general-pool explicit models through exactly this); a missing key is a
// NO-OP SUCCESS, not an error (removing what a previous pick cleared).
void test_remove_patch() {
  const std::string path = g_dir + "/cfg-remove.json";
  CHECK(writeFile(path, kFixture));

  std::string err;
  CHECK(nexus::saveConfigKeys(
      path, removePatch({"inference", "role_models", "distill"}), err));
  {
    const rapidjson::Document after = parseDoc(readFile(path));
    CHECK(after["inference"].HasMember("role_models"));
    CHECK(!after["inference"]["role_models"].HasMember("distill"));
  }

  // A missing key is a no-op success; the rest of the file is untouched.
  CHECK(nexus::saveConfigKeys(path, removePatch({"inference", "nonexistent"}),
                              err));
  {
    const rapidjson::Document after = parseDoc(readFile(path));
    const rapidjson::Document before = parseDoc(kFixture);
    CHECK(sameTree(after["providers"], before["providers"]));
    CHECK(sameTree(after["an_unknown_operator_key"],
                   before["an_unknown_operator_key"]));
    CHECK(nexus::getString(after["inference"], "model") ==
          "minimaxai/minimax-m3.1-flash");
  }
}

// --- 6. A MISSING FILE IS AN ERROR ------------------------------------------
// The writer NEVER creates config.json from nothing (the config-loader's
// contract owns creation; a wrong path must surface loudly, not
// materialize a fresh file that silently resets the operator's setup).
void test_missing_file_is_an_error() {
  const std::string path = g_dir + "/does-not-exist.json";
  CHECK(!fileExists(path));
  std::string err;
  CHECK(!nexus::saveConfigKeys(path, setModelPatch("m"), err));
  CHECK(!err.empty());
  CHECK(!fileExists(path));
  CHECK(!fileExists(path + ".bak"));
  CHECK(!fileExists(path + ".new"));
}

}  // namespace

int main() {
  char tmpl[] = "/tmp/nexus-cfgwriter-XXXXXX";
  if (!::mkdtemp(tmpl)) {
    std::printf("FAIL mkdtemp\n");
    return 1;
  }
  g_dir = tmpl;

  test_preserves_every_member();
  test_key_order_preserved();
  test_atomicity_failed_write_restores();
  test_rename_is_the_commit_point();
  test_remove_patch();
  test_missing_file_is_an_error();

  // Cleanup: the scratch files never outlive the run (the data-integrity
  // rule — no state left behind).
  ::unlink((g_dir + "/cfg-preserve.json").c_str());
  ::unlink((g_dir + "/cfg-order.json").c_str());
  ::unlink((g_dir + "/cfg-atomic.json").c_str());
  ::unlink((g_dir + "/cfg-commit.json").c_str());
  ::unlink((g_dir + "/cfg-remove.json").c_str());
  ::unlink((g_dir + "/does-not-exist.json").c_str());
  // Any litter a buggy writer might leave behind.
  for (const char* suffix : {".bak", ".new"}) {
    ::unlink((g_dir + "/cfg-preserve.json" + suffix).c_str());
    ::unlink((g_dir + "/cfg-order.json" + suffix).c_str());
    ::unlink((g_dir + "/cfg-atomic.json" + suffix).c_str());
    ::unlink((g_dir + "/cfg-commit.json" + suffix).c_str());
    ::unlink((g_dir + "/cfg-remove.json" + suffix).c_str());
    ::unlink((g_dir + "/does-not-exist.json" + suffix).c_str());
  }
  ::rmdir(g_dir.c_str());

  if (failures > 0) {
    std::printf("config_writer: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("config_writer: all passed\n");
  return 0;
}
