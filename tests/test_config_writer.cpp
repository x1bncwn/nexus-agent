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

// --- 7. ARRAY-INDEX PATHS (the /config browser's prerequisite) ---------------
// The browser addresses the providers ARRAY (the real config's
// inference.providers.<i>.<knob>): a NUMERIC path segment indexes the
// array. The element is replaced; the sibling element and every other
// member survive (the key-preservation contract extends to arrays).
void test_array_index_patch() {
  const std::string path = g_dir + "/cfg-array.json";
  CHECK(writeFile(path, kFixture));

  std::vector<nexus::ConfigPatch> patches;
  {
    nexus::ConfigPatch p;
    p.path = {"providers", "1", "model"};
    p.value.SetString(rapidjson::StringRef("nvidia/nemotron-3.5-lightning-30b-a3b"));
    patches.push_back(std::move(p));
  }
  std::string err;
  CHECK(nexus::saveConfigKeys(path, std::move(patches), err));

  const rapidjson::Document after = parseDoc(readFile(path));
  const rapidjson::Document before = parseDoc(kFixture);
  CHECK(nexus::getString(after["providers"][1], "model") ==
        "nvidia/nemotron-3.5-lightning-30b-a3b");
  // The sibling element is UNTOUCHED (the clobber class, in the writer).
  CHECK(sameTree(after["providers"][0], before["providers"][0]));
  CHECK(after["providers"].Size() == before["providers"].Size());
  // And the rest of the file with it.
  CHECK(sameTree(after["inference"], before["inference"]));
  CHECK(sameTree(after["an_unknown_operator_key"],
                 before["an_unknown_operator_key"]));
}

// --- 8. ARRAY PATH ERRORS: out of range, non-index, remove -------------------
// An array path that does not resolve is a FAILURE (the original bytes
// survive — the same atomicity contract as every other bad path), never a
// silent skip or a renumbering surprise.
void test_array_index_errors() {
  const std::string path = g_dir + "/cfg-arrayerr.json";
  CHECK(writeFile(path, kFixture));
  const std::string originalBytes = readFile(path);

  auto expectFail = [&](const std::vector<std::string> segs, bool remove) {
    std::vector<nexus::ConfigPatch> patches;
    nexus::ConfigPatch p;
    p.path = segs;
    p.remove = remove;
    p.value.SetString(rapidjson::StringRef("x"));
    patches.push_back(std::move(p));
    std::string err;
    CHECK(!nexus::saveConfigKeys(path, std::move(patches), err));
    CHECK(!err.empty());
    // The original file is byte-identical; no litter.
    CHECK(readFile(path) == originalBytes);
    CHECK(!fileExists(path + ".bak"));
    CHECK(!fileExists(path + ".new"));
  };

  expectFail({"providers", "9", "model"}, false);   // out of range
  expectFail({"providers", "name"}, false);         // non-numeric on an array
  expectFail({"providers", "0"}, true);             // remove renumbers — refused
}

// --- 9. THE PUBLIC APPLY (the /config validation gate's seam) ----------------
// applyConfigPatches applies the SAME list the writer will: it does NOT
// consume the patches (values are deep-copied), so the save path can
// validate a list and then write THAT list. Task 7 of the
// config-interface pass depends on this.
void test_apply_config_patches_public() {
  rapidjson::Document doc = parseDoc(kFixture);
  std::string err;
  std::vector<nexus::ConfigPatch> patches = setModelPatch("new-model");

  CHECK(nexus::applyConfigPatches(doc, patches, err));
  CHECK(err.empty());
  CHECK(nexus::getString(doc["inference"], "model") == "new-model");

  // The list is INTACT after the apply — applying it again yields the
  // same document (idempotent; the save path relies on it).
  CHECK(nexus::applyConfigPatches(doc, patches, err));
  CHECK(nexus::getString(doc["inference"], "model") == "new-model");

  // A remove patch through the public apply works too.
  std::vector<nexus::ConfigPatch> rm = removePatch({"inference", "model"});
  CHECK(nexus::applyConfigPatches(doc, rm, err));
  CHECK(!doc["inference"].HasMember("model"));

  // A bad path fails loudly (traversal THROUGH a scalar; the intermediate
  // CREATE makes a missing-member path a success by design).
  std::vector<nexus::ConfigPatch> bad2;
  nexus::ConfigPatch bp2;
  bp2.path = {"providers", "0", "name", "deep"};  // traverses a STRING
  bp2.value.SetString(rapidjson::StringRef("x"));
  bad2.push_back(std::move(bp2));
  CHECK(!nexus::applyConfigPatches(doc, bad2, err));
  CHECK(!err.empty());
}

// --- 10. WHOLE-ARRAY VALUES (the string-array knobs) --------------------------
// mcp.expose / gated_tools / args / allow are edited as ONE value (the
// comma-joined list): the patch's value is an ARRAY and replaces the leaf
// wholesale.
void test_whole_array_replace() {
  const std::string path = g_dir + "/cfg-arrayval.json";
  CHECK(writeFile(path, kFixture));

  // The array value borrows a Document-owned pool (a standalone Value's
  // default allocator is a MemoryPoolAllocator — kNeedFree=false — so
  // the pool must outlive every use of the patch value; saveConfigKeys
  // deep-copies while it is alive). Function scope: it outlives the write.
  rapidjson::Document arrDoc;
  arrDoc.SetArray();
  {
    rapidjson::Value e1, e2;
    e1.SetString(rapidjson::StringRef("x"));
    e2.SetString(rapidjson::StringRef("y"));
    arrDoc.PushBack(e1, arrDoc.GetAllocator());
    arrDoc.PushBack(e2, arrDoc.GetAllocator());
  }

  std::vector<nexus::ConfigPatch> patches;
  {
    nexus::ConfigPatch p;
    p.path = {"an_unknown_operator_key", "nested"};
    p.value.CopyFrom(arrDoc, arrDoc.GetAllocator());
    patches.push_back(std::move(p));
  }
  std::string err;
  CHECK(nexus::saveConfigKeys(path, std::move(patches), err));

  const rapidjson::Document after = parseDoc(readFile(path));
  CHECK(after["an_unknown_operator_key"]["nested"].IsArray());
  CHECK(after["an_unknown_operator_key"]["nested"].Size() == 2);
  CHECK(std::strcmp(after["an_unknown_operator_key"]["nested"][0].GetString(),
                    "x") == 0);
  CHECK(std::strcmp(after["an_unknown_operator_key"]["nested"][1].GetString(),
                    "y") == 0);
  // The rest of the file survives.
  const rapidjson::Document before = parseDoc(kFixture);
  CHECK(sameTree(after["providers"], before["providers"]));
  CHECK(sameTree(after["inference"], before["inference"]));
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
  test_array_index_patch();
  test_array_index_errors();
  test_apply_config_patches_public();
  test_whole_array_replace();

  // Cleanup: the scratch files never outlive the run (the data-integrity
  // rule — no state left behind).
  for (const char* base : {"/cfg-preserve.json", "/cfg-order.json",
                           "/cfg-atomic.json", "/cfg-commit.json",
                           "/cfg-remove.json", "/does-not-exist.json",
                           "/cfg-array.json", "/cfg-arrayerr.json",
                           "/cfg-arrayval.json"}) {
    ::unlink((g_dir + base).c_str());
    // Any litter a buggy writer might leave behind.
    ::unlink((g_dir + base + ".bak").c_str());
    ::unlink((g_dir + base + ".new").c_str());
  }
  ::rmdir(g_dir.c_str());

  if (failures > 0) {
    std::printf("config_writer: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("config_writer: all passed\n");
  return 0;
}
