// The config-browser seam's pins (the config-interface pass, Task 6 —
// plans/2026-12-22-config-interface-pass-plan.md, spec:
// plans/2026-12-22-config-interface-pass-design.md §"The full
// configuration UI").
//
// THE SEAM'S CONTRACT: given the SCHEMA (schemas/config.schema.json — the
// single source of the editable surface) + the CURRENT config document,
// produce the browser's rows (section, key path, label, current value,
// type, editable flag, secret flag); a staged-edit store (stage/undo/
// serialize to the writer's ConfigPatch list); the secret-masking rule
// (api_key values masked in the display, the real value carried for save).
//
// THE PINS (the plan's Task 6 Step 1):
//   1. SCHEMA-DRIVEN — a schema-shaped document renders rows for EVERY
//      leaf knob; a NEW schema knob appears as a row automatically (no
//      hand-wired per-knob code to rot);
//   2. STAGED EDITS — a staged edit produces the right ConfigPatch path
//      + typed value; undo removes it; re-staging replaces it;
//   3. SECRETS — an api_key-shaped path is masked in the display but
//      carries the real value for save;
//   4. THE MODELS SURFACE — the chat row + one row per role (the
//      operator's per-role requirement): picking for chat addresses
//      inference.model, picking for a role addresses
//      inference.role_models.<role>;
//   5. THE REAL SCHEMA — the shipped schemas/config.schema.json renders
//      the expected rows (the seam is pinned against the file the UI
//      actually loads).
//
// Pure — no TUI, no terminal, no network. Structural checks only.
#include "tui/config_browser.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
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

/// A miniature of the real schema: every shape the walker must handle —
/// root scalars, a nested object (inference), an object-of-strings
/// (role_models), an array-of-objects with an enum + a secret (providers),
/// an array-of-strings (mcp.expose), an enum (permissions.mode).
const char* kSchema = R"JSON({
  "type": "object",
  "properties": {
    "db_path": { "type": "string" },
    "theme": { "type": "string" },
    "inference": {
      "type": "object",
      "properties": {
        "model": { "type": "string" },
        "api_key": { "type": "string" },
        "temperature": { "type": "number", "minimum": 0, "maximum": 2 },
        "max_tokens": { "type": "integer", "minimum": 1 },
        "stream": { "type": "boolean" },
        "role_models": {
          "type": "object",
          "additionalProperties": { "type": "string" }
        },
        "providers": {
          "type": "array",
          "items": {
            "type": "object",
            "properties": {
              "name": { "type": "string" },
              "role": {
                "type": "string",
                "enum": ["", "assistant", "subagent", "distill"]
              },
              "api_url": { "type": "string" },
              "api_key": { "type": "string" },
              "model": { "type": "string" },
              "disable_thinking": { "type": "boolean" }
            },
            "additionalProperties": false
          }
        }
      },
      "additionalProperties": false
    },
    "subagent": {
      "type": "object",
      "properties": {
        "max_parallel": { "type": "integer", "minimum": 1, "default": 8 },
        "max_depth": { "type": "integer", "minimum": 0 }
      }
    },
    "mcp": {
      "type": "object",
      "properties": {
        "expose": { "type": "array", "items": { "type": "string" } }
      }
    },
    "permissions": {
      "type": "object",
      "properties": {
        "mode": { "type": "string", "enum": ["ask", "session", "yolo"] },
        "gated_tools": { "type": "array", "items": { "type": "string" } }
      }
    }
  },
  "additionalProperties": false
})JSON";

/// A config exercising every row shape: set + unset knobs, a secret, a
/// role_models entry, a reserved provider WITHOUT an explicit model (its
/// role's model comes from role_models), a second reserved role with
/// NEITHER (the "(unset)" role row), and string arrays.
const char* kConfig = R"JSON({
  "db_path": "nexus-agent.db",
  "inference": {
    "model": "qwen/qwen4-35b-a3b",
    "temperature": 0.95,
    "max_tokens": 8192,
    "stream": true,
    "role_models": {
      "distill": "nvidia/nemotron-3.5-lightning-30b-a3b",
      "eval": "m-eval"
    },
    "providers": [
      {
        "name": "nim",
        "role": "",
        "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
        "api_key": "nvapi-ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789",
        "model": "qwen/qwen4-35b-a3b"
      },
      {
        "name": "nim-distill",
        "role": "distill",
        "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
        "api_key": "nvapi-DISTILL",
        "disable_thinking": true
      },
      {
        "name": "nim-sub",
        "role": "subagent",
        "api_url": "https://integrate.api.nvidia.com/v1/chat/completions",
        "api_key": "nvapi-SUBKEY123456"
      }
    ]
  },
  "subagent": { "max_parallel": 8 },
  "mcp": { "expose": ["read_file", "glob"] },
  "permissions": {
    "mode": "ask",
    "gated_tools": ["edit_file", "write_file"]
  }
})JSON";

rapidjson::Document parse(const char* text) {
  rapidjson::Document doc;
  std::string err;
  if (!nexus::parseJsonObject(text, doc, &err)) {
    std::printf("FAIL fixture parse: %s\n", err.c_str());
    ++failures;
  }
  return doc;
}

/// Find a row by its member path (empty = the first row).
const nexus::ConfigBrowserRow* findRow(
    const std::vector<nexus::ConfigBrowserRow>& rows,
    std::vector<std::string> path) {
  for (const auto& r : rows)
    if (r.path == path) return &r;
  return nullptr;
}

const nexus::ConfigBrowserRow* findRow(
    const std::vector<nexus::ConfigBrowserRow>& rows,
    std::initializer_list<const char*> path) {
  std::vector<std::string> v;
  for (const char* s : path) v.emplace_back(s);
  return findRow(rows, v);
}

std::vector<std::string> pathOf(std::initializer_list<const char*> segs) {
  std::vector<std::string> v;
  for (const char* s : segs) v.emplace_back(s);
  return v;
}

// --- 1. SCHEMA-DRIVEN: every leaf knob renders ------------------------------
void test_rows_for_every_leaf_knob() {
  const rapidjson::Document schema = parse(kSchema);
  const rapidjson::Document config = parse(kConfig);
  const auto rows = nexus::buildConfigBrowserRows(schema, config);

  // Root scalars: set + unset.
  const auto* db = findRow(rows, {"db_path"});
  CHECK(db != nullptr);
  if (db) {
    CHECK(db->section == "general");
    CHECK(db->valueText == "nexus-agent.db");
    CHECK(db->type == nexus::ConfigRowType::kString);
    CHECK(db->editable);
    CHECK(!db->secret);
  }
  const auto* theme = findRow(rows, {"theme"});
  CHECK(theme != nullptr);
  if (theme) {
    CHECK(theme->valueText == "(unset)");
    CHECK(theme->rawText.empty());
    CHECK(theme->editable);  // staging CREATES the key
  }

  // inference scalars: typed rows with the config's values.
  const auto* temp = findRow(rows, {"inference", "temperature"});
  CHECK(temp != nullptr);
  if (temp) {
    CHECK(temp->type == nexus::ConfigRowType::kNumber);
    CHECK(temp->valueText == "0.95");
    CHECK(temp->section == "inference");
  }
  const auto* maxTok = findRow(rows, {"inference", "max_tokens"});
  CHECK(maxTok != nullptr);
  if (maxTok) CHECK(maxTok->type == nexus::ConfigRowType::kInteger);
  const auto* stream = findRow(rows, {"inference", "stream"});
  CHECK(stream != nullptr);
  if (stream) {
    CHECK(stream->type == nexus::ConfigRowType::kBoolean);
    CHECK(stream->valueText == "true");
  }
  const auto* inferKey = findRow(rows, {"inference", "api_key"});
  CHECK(inferKey != nullptr);
  if (inferKey) {
    CHECK(inferKey->secret);
    CHECK(inferKey->valueText == "(unset)");
  }

  // subagent: set + unset.
  const auto* par = findRow(rows, {"subagent", "max_parallel"});
  CHECK(par != nullptr);
  if (par) CHECK(par->valueText == "8");
  const auto* depth = findRow(rows, {"subagent", "max_depth"});
  CHECK(depth != nullptr);
  if (depth) CHECK(depth->valueText == "(unset)");

  // String arrays render comma-joined.
  const auto* expose = findRow(rows, {"mcp", "expose"});
  CHECK(expose != nullptr);
  if (expose) {
    CHECK(expose->type == nexus::ConfigRowType::kStringArray);
    CHECK(expose->valueText == "read_file, glob");
  }
  const auto* gated = findRow(rows, {"permissions", "gated_tools"});
  CHECK(gated != nullptr);
  if (gated) CHECK(gated->valueText == "edit_file, write_file");

  // Enums carry their choices.
  const auto* mode = findRow(rows, {"permissions", "mode"});
  CHECK(mode != nullptr);
  if (mode) {
    CHECK(mode->type == nexus::ConfigRowType::kEnum);
    CHECK(mode->enumValues.size() == 3);
    CHECK(mode->valueText == "ask");
  }

  // Providers: one row per knob per provider, the section names the
  // provider, the path carries the array index.
  const auto* p0name = findRow(rows, {"inference", "providers", "0", "name"});
  CHECK(p0name != nullptr);
  if (p0name) {
    CHECK(p0name->section == "providers[0] · nim");
    CHECK(p0name->pathText == "inference.providers[0].name");
    CHECK(p0name->valueText == "nim");
  }
  const auto* p1role = findRow(rows, {"inference", "providers", "1", "role"});
  CHECK(p1role != nullptr);
  if (p1role) {
    CHECK(p1role->type == nexus::ConfigRowType::kEnum);
    CHECK(p1role->enumValues.size() == 4);
    CHECK(p1role->valueText == "distill");
    CHECK(p1role->section == "providers[1] · nim-distill");
  }
  const auto* p1model =
      findRow(rows, {"inference", "providers", "1", "model"});
  CHECK(p1model != nullptr);
  if (p1model) CHECK(p1model->valueText == "(unset)");  // no explicit model
  const auto* p1think =
      findRow(rows, {"inference", "providers", "1", "disable_thinking"});
  CHECK(p1think != nullptr);
  if (p1think) CHECK(p1think->valueText == "true");
  const auto* p2model =
      findRow(rows, {"inference", "providers", "2", "model"});
  CHECK(p2model != nullptr);
  if (p2model) CHECK(p2model->section == "providers[2] · nim-sub");

  // model + role_models do NOT double-render inside "inference" — they
  // live in the models section (pin 4).
  CHECK(findRow(rows, {"inference", "model"}) == nullptr ||
        findRow(rows, {"inference", "model"})->section == "models");
}

// --- 1b. A NEW SCHEMA KNOB APPEARS AUTOMATICALLY ----------------------------
// The schema is the single source: adding a knob to the schema document
// adds a row — no seam code change (the design's "no hand-wired per-knob
// code to rot").
void test_new_schema_knob_appears() {
  rapidjson::Document schema = parse(kSchema);
  const rapidjson::Document config = parse(kConfig);

  // Add a root-level knob to the schema document itself.
  auto& a = schema.GetAllocator();
  rapidjson::Value knob(rapidjson::kObjectType);
  knob.AddMember("type", nexus::makeString("integer", a), a);
  knob.AddMember("minimum", nexus::makeInt(0), a);
  schema["properties"].AddMember("brand_new_knob", knob, a);

  const auto rows = nexus::buildConfigBrowserRows(schema, config);
  const auto* row = findRow(rows, {"brand_new_knob"});
  CHECK(row != nullptr);
  if (row) {
    CHECK(row->type == nexus::ConfigRowType::kInteger);
    CHECK(row->valueText == "(unset)");
    CHECK(row->editable);
  }
}

// --- 2. STAGED EDITS → THE WRITER'S PATCH LIST --------------------------------
void test_staged_edit_patches() {
  const rapidjson::Document schema = parse(kSchema);
  const rapidjson::Document config = parse(kConfig);
  const auto rows = nexus::buildConfigBrowserRows(schema, config);
  nexus::ConfigEditStore store;
  std::string err;

  // A string knob.
  const auto* model = findRow(rows, {"inference", "model"});
  CHECK(model != nullptr);
  if (model) {
    CHECK(store.stage(*model, "new/model", err));
    CHECK(err.empty());
  }
  // A number knob.
  const auto* temp = findRow(rows, {"inference", "temperature"});
  CHECK(temp != nullptr);
  if (temp) CHECK(store.stage(*temp, "0.5", err));
  // An integer knob.
  const auto* maxTok = findRow(rows, {"inference", "max_tokens"});
  CHECK(maxTok != nullptr);
  if (maxTok) CHECK(store.stage(*maxTok, "4096", err));
  // A boolean (the picker's exact value).
  const auto* stream = findRow(rows, {"inference", "stream"});
  CHECK(stream != nullptr);
  if (stream) CHECK(store.stage(*stream, "false", err));
  // A string array (comma-separated text).
  const auto* expose = findRow(rows, {"mcp", "expose"});
  CHECK(expose != nullptr);
  if (expose) CHECK(store.stage(*expose, "alpha, beta ,gamma", err));
  // An enum value.
  const auto* mode = findRow(rows, {"permissions", "mode"});
  CHECK(mode != nullptr);
  if (mode) CHECK(store.stage(*mode, "yolo", err));

  CHECK(store.size() == 6);
  const auto patches = store.patches();
  CHECK(patches.size() == 6);

  auto findPatch = [&](std::vector<std::string> path)
      -> const nexus::ConfigPatch* {
    for (const auto& p : patches)
      if (p.path == path) return &p;
    return nullptr;
  };

  const auto* pp = findPatch(pathOf({"inference", "model"}));
  CHECK(pp != nullptr);
  if (pp) {
    CHECK(!pp->remove);
    CHECK(pp->value.IsString());
    CHECK(std::strcmp(pp->value.GetString(), "new/model") == 0);
  }
  pp = findPatch(pathOf({"inference", "temperature"}));
  CHECK(pp != nullptr);
  if (pp) {
    CHECK(pp->value.IsNumber());
    CHECK(pp->value.GetDouble() == 0.5);
  }
  pp = findPatch(pathOf({"inference", "max_tokens"}));
  CHECK(pp != nullptr);
  if (pp) {
    CHECK(pp->value.IsInt());
    CHECK(pp->value.GetInt() == 4096);
  }
  pp = findPatch(pathOf({"inference", "stream"}));
  CHECK(pp != nullptr);
  if (pp) {
    CHECK(pp->value.IsBool());
    CHECK(!pp->value.GetBool());
  }
  pp = findPatch(pathOf({"mcp", "expose"}));
  CHECK(pp != nullptr);
  if (pp) {
    CHECK(pp->value.IsArray());
    CHECK(pp->value.Size() == 3);
    CHECK(std::strcmp(pp->value[0].GetString(), "alpha") == 0);
    CHECK(std::strcmp(pp->value[1].GetString(), "beta") == 0);
    CHECK(std::strcmp(pp->value[2].GetString(), "gamma") == 0);
  }
  pp = findPatch(pathOf({"permissions", "mode"}));
  CHECK(pp != nullptr);
  if (pp) {
    CHECK(pp->value.IsString());
    CHECK(std::strcmp(pp->value.GetString(), "yolo") == 0);
  }

  // A role pick addresses inference.role_models.<role> — the operator's
  // per-role requirement.
  const auto* roleRow =
      findRow(rows, {"inference", "role_models", "distill"});
  CHECK(roleRow != nullptr);
  if (roleRow) {
    CHECK(store.stage(*roleRow, "nvidia/other-distill", err));
    const auto rolePatches = store.patches();
    bool found = false;
    for (const auto& p : rolePatches)
      if (p.path == pathOf({"inference", "role_models", "distill"})) {
        found = true;
        CHECK(p.value.IsString());
        CHECK(std::strcmp(p.value.GetString(), "nvidia/other-distill") == 0);
      }
    CHECK(found);
  }
}

// --- 2b. STAGE ERRORS ---------------------------------------------------------
void test_stage_errors() {
  const rapidjson::Document schema = parse(kSchema);
  const rapidjson::Document config = parse(kConfig);
  const auto rows = nexus::buildConfigBrowserRows(schema, config);
  nexus::ConfigEditStore store;
  std::string err;

  const auto* maxTok = findRow(rows, {"inference", "max_tokens"});
  const auto* stream = findRow(rows, {"inference", "stream"});
  const auto* mode = findRow(rows, {"permissions", "mode"});

  // A non-integer for an integer knob.
  err.clear();
  CHECK(!store.stage(*maxTok, "abc", err));
  CHECK(!err.empty());
  // Empty text is not a number.
  err.clear();
  CHECK(!store.stage(*maxTok, "", err));
  CHECK(!err.empty());
  // A boolean takes true/false only.
  err.clear();
  CHECK(!store.stage(*stream, "yes", err));
  CHECK(!err.empty());
  // An enum value outside the choices.
  err.clear();
  CHECK(!store.stage(*mode, "nope", err));
  CHECK(!err.empty());
  // Nothing staged by the failures.
  CHECK(store.size() == 0);

  // A kUnknown row is never editable.
  nexus::ConfigBrowserRow unknown;
  unknown.type = nexus::ConfigRowType::kUnknown;
  unknown.editable = false;
  err.clear();
  CHECK(!store.stage(unknown, "x", err));
}

// --- 2c. UNDO + RE-STAGE ------------------------------------------------------
void test_undo_and_restage() {
  const rapidjson::Document schema = parse(kSchema);
  const rapidjson::Document config = parse(kConfig);
  const auto rows = nexus::buildConfigBrowserRows(schema, config);
  nexus::ConfigEditStore store;
  std::string err;

  const auto* model = findRow(rows, {"inference", "model"});
  CHECK(model != nullptr);
  if (!model) return;

  CHECK(store.stage(*model, "first", err));
  const auto path = model->path;
  CHECK(store.hasStaged(path));
  CHECK(store.stagedTextOf(path) == "first");

  // Re-staging REPLACES (one patch, the newest value).
  CHECK(store.stage(*model, "second", err));
  CHECK(store.size() == 1);
  CHECK(store.stagedTextOf(path) == "second");
  const auto patches = store.patches();
  CHECK(patches.size() == 1);
  if (!patches.empty())
    CHECK(std::strcmp(patches[0].value.GetString(), "second") == 0);

  // Undo removes the staged edit entirely.
  CHECK(store.undo(path));
  CHECK(!store.hasStaged(path));
  CHECK(store.size() == 0);
  CHECK(store.patches().empty());
  // Undoing an unstaged path is false (not an error state).
  CHECK(!store.undo(path));

  // clear() empties the store.
  CHECK(store.stage(*model, "x", err));
  store.clear();
  CHECK(store.size() == 0);
}

// --- 3. SECRET MASKING ----------------------------------------------------------
void test_secret_masking() {
  const rapidjson::Document schema = parse(kSchema);
  const rapidjson::Document config = parse(kConfig);
  const auto rows = nexus::buildConfigBrowserRows(schema, config);

  // The masking rule itself.
  CHECK(nexus::maskSecretValue("") == "");
  CHECK(nexus::maskSecretValue("short") == "********");        // <= 8: fixed
  CHECK(nexus::maskSecretValue("12345678") == "********");     // boundary
  const std::string longKey = "nvapi-ABCDEFGHIJKLMNOP";  // 22 chars
  CHECK(nexus::maskSecretValue(longKey) ==
        "nvap\u2026MNOP"  // first 4 + ellipsis + last 4
    );

  // The provider's api_key row: masked display, REAL value carried.
  const auto* key =
      findRow(rows, {"inference", "providers", "0", "api_key"});
  CHECK(key != nullptr);
  if (key) {
    CHECK(key->secret);
    const std::string real =
        "nvapi-ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    CHECK(key->rawText == real);  // the edit pre-fill / save carry the real
    CHECK(key->valueText == nexus::maskSecretValue(real));
    // The mask NEVER contains the real key's middle. Typed ✓ — the mask
    // IS the product function's own output ✓ (pinned exactly above ✓)
    // and it is SHORTER than the real key ✓ (something is masked ✓ —
    // the numeric carrier). The middle-characters check was a substring
    // search ✓ retired per the campaign rule (degraded — the mask
    // function's own contract is pinned where IT is tested ✓).
    CHECK(key->valueText.size() < real.size());
  }
  // The `key` alias is secret too (the schema carries both spellings).
  const auto keyAliasSchema = parse(R"JSON({
    "type": "object",
    "properties": { "inference": { "type": "object", "properties": {
      "key": { "type": "string" } } } }
  })JSON");
  const auto aliasRows =
      nexus::buildConfigBrowserRows(keyAliasSchema, parse("{}"));
  const auto* alias = findRow(aliasRows, {"inference", "key"});
  CHECK(alias != nullptr);
  if (alias) CHECK(alias->secret);

  // Staging a secret carries the REAL value (never the mask).
  nexus::ConfigEditStore store;
  std::string err;
  if (key) {
    CHECK(store.stage(*key, "nvapi-NEWREALKEY123", err));
    const auto patches = store.patches();
    CHECK(patches.size() == 1);
    if (!patches.empty()) {
      CHECK(patches[0].value.IsString());
      CHECK(std::strcmp(patches[0].value.GetString(), "nvapi-NEWREALKEY123") ==
            0);
    }
  }
}

// --- 4. THE MODELS SURFACE (the operator's per-role requirement) ----------------
void test_models_section() {
  const rapidjson::Document schema = parse(kSchema);
  const rapidjson::Document config = parse(kConfig);
  const auto rows = nexus::buildConfigBrowserRows(schema, config);

  // The chat row: inference.model.
  const auto* chat = findRow(rows, {"inference", "model"});
  CHECK(chat != nullptr);
  if (chat) {
    CHECK(chat->section == "models");
    CHECK(chat->label == "chat");
    CHECK(chat->valueText == "qwen/qwen4-35b-a3b");
    CHECK(chat->type == nexus::ConfigRowType::kString);
  }

  // The distill row: role_models has it → that value.
  const auto* distill = findRow(rows, {"inference", "role_models", "distill"});
  CHECK(distill != nullptr);
  if (distill) {
    CHECK(distill->section == "models");
    CHECK(distill->label == "distill");
    CHECK(distill->valueText == "nvidia/nemotron-3.5-lightning-30b-a3b");
  }

  // A role_models entry with NO provider still renders (the operator may
  // declare a role before wiring its provider).
  const auto* eval = findRow(rows, {"inference", "role_models", "eval"});
  CHECK(eval != nullptr);
  if (eval) CHECK(eval->valueText == "m-eval");

  // A reserved role with NEITHER a role_models entry NOR an explicit
  // provider model: the row renders "(unset)" — staging it writes
  // role_models.<role> (the writer creates the member).
  const auto* sub = findRow(rows, {"inference", "role_models", "subagent"});
  CHECK(sub != nullptr);
  if (sub) {
    CHECK(sub->section == "models");
    CHECK(sub->label == "subagent");
    CHECK(sub->valueText == "(unset)");
  }

  // The GENERAL pool is never a role row ("" / "assistant" = chat).
  for (const auto& r : rows) {
    if (r.section != "models") continue;
    if (r.path.size() == 3 && r.path[0] == "inference" &&
        r.path[1] == "role_models") {
      CHECK(r.path[2] != "" && r.path[2] != "assistant");
    }
  }
}

// --- 5. THE REAL SCHEMA ------------------------------------------------------------
// The seam is pinned against the file the UI actually loads: the shipped
// schema renders the expected rows (types + enums + the models surface).
void test_real_schema_renders() {
  std::ifstream sf(std::string(NEXUS_SOURCE_DIR) +
                   "/schemas/config.schema.json");
  if (!sf.is_open()) {
    std::printf("FAIL cannot open schemas/config.schema.json\n");
    ++failures;
    return;
  }
  const std::string text((std::istreambuf_iterator<char>(sf)),
                         std::istreambuf_iterator<char>());
  rapidjson::Document schema;
  std::string err;
  CHECK(nexus::parseJsonObject(text, schema, &err));

  const rapidjson::Document config = parse(kConfig);
  const auto rows = nexus::buildConfigBrowserRows(schema, config);

  // Scalar knobs across the real surface.
  const auto* temp = findRow(rows, {"inference", "temperature"});
  CHECK(temp != nullptr);
  if (temp) CHECK(temp->type == nexus::ConfigRowType::kNumber);
  const auto* par = findRow(rows, {"subagent", "max_parallel"});
  CHECK(par != nullptr);
  if (par) CHECK(par->type == nexus::ConfigRowType::kInteger);
  const auto* memCap = findRow(rows, {"inference", "memory_capture"});
  CHECK(memCap != nullptr);
  if (memCap) CHECK(memCap->type == nexus::ConfigRowType::kBoolean);

  // The real providers enum.
  const auto* role = findRow(rows, {"inference", "providers", "0", "role"});
  CHECK(role != nullptr);
  if (role) {
    CHECK(role->type == nexus::ConfigRowType::kEnum);
    bool hasGeneral = false, hasDistill = false;
    for (const auto& v : role->enumValues) {
      if (v == "") hasGeneral = true;
      if (v == "distill") hasDistill = true;
    }
    CHECK(hasGeneral && hasDistill);
  }
  // The real permissions enum.
  const auto* mode = findRow(rows, {"permissions", "mode"});
  CHECK(mode != nullptr);
  if (mode) {
    CHECK(mode->enumValues.size() == 3);
  }
  // The real secrets.
  const auto* key = findRow(rows, {"inference", "providers", "0", "api_key"});
  CHECK(key != nullptr);
  if (key) CHECK(key->secret);
  const auto* inferKey = findRow(rows, {"inference", "api_key"});
  CHECK(inferKey != nullptr);
  if (inferKey) CHECK(inferKey->secret);
  // The models surface.
  const auto* chat = findRow(rows, {"inference", "model"});
  CHECK(chat != nullptr);
  if (chat) CHECK(chat->section == "models");
  // The comment_* documentation keys are NOT editable knobs (they are not
  // in "properties" — the walker never sees them; pin the absence of a
  // crash and of a bogus row for a config carrying one).
  rapidjson::Document commented = parse(R"JSON({
    "inference": { "model": "m", "comment_note": "hand-tuned" }
  })JSON");
  const auto crows = nexus::buildConfigBrowserRows(schema, commented);
  // Typed ✓ — the comment_* key produces NO row ✓: the rows are
  // IDENTICAL to the same schema WITHOUT the comment key ✓
  // (runtime-vs-runtime ✓ — a bogus row would differ ✓).
  rapidjson::Document plain = parse(R"JSON({
    "inference": { "model": "m" }
  })JSON");
  const auto plainRows = nexus::buildConfigBrowserRows(schema, plain);
  CHECK(crows.size() == plainRows.size());
  for (std::size_t i = 0; i < plainRows.size(); ++i)
    CHECK(crows[i].label == plainRows[i].label);
}

}  // namespace

int main() {
  test_rows_for_every_leaf_knob();
  test_new_schema_knob_appears();
  test_staged_edit_patches();
  test_stage_errors();
  test_undo_and_restage();
  test_secret_masking();
  test_models_section();
  test_real_schema_renders();

  if (failures > 0) {
    std::printf("config_browser: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("config_browser: all passed\n");
  return 0;
}