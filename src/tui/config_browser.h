#ifndef NEXUS_TUI_CONFIG_BROWSER_H
#define NEXUS_TUI_CONFIG_BROWSER_H

/** @file config_browser.h
 *  @brief The schema-driven config browser's PURE seam (the
 *  config-interface pass, Task 6 — plans/2026-12-22-config-interface-pass-
 *  design.md §"The full configuration UI").
 *
 *  THE CONTRACT: given the SCHEMA (schemas/config.schema.json — the single
 *  source of the editable surface: a new knob added to the schema appears
 *  as a row WITHOUT seam changes) + the CURRENT config document, produce
 *  the browser's rows: section, key path, label, current value (display),
 *  raw value (edit carry), type, enum choices, editable flag, secret flag.
 *  The staged-edit store parses editor text per the row's type and
 *  serializes to the writer's ConfigPatch list (core/config_writer.h);
 *  secret (api_key/key-shaped) values are MASKED in the display while the
 *  real value is carried for save.
 *
 *  THE ROW SURFACE (what the walker renders):
 *   - every scalar leaf of the schema's object tree (string / integer /
 *     number / boolean / enum) — one row, addressed by its member path;
 *   - arrays of strings (mcp.expose, gated_tools, args, allow) — ONE row
 *     for the whole list, edited comma-separated (the patch replaces the
 *     array wholesale);
 *   - arrays of objects (inference.providers) — one row per knob per
 *     element, the path carrying the numeric index (the writer's
 *     array-addressing), the section naming the element ("providers[1] ·
 *     nim-distill");
 *   - objects of dynamic string keys (…env) — one row per config key;
 *   - objects of dynamic object keys (mcp_servers) — one group per config
 *     key, walked through the additionalProperties schema;
 *   - THE MODELS SURFACE (the operator's per-role requirement) is a
 *     first-class section: the chat row (inference.model) + one row per
 *     role (a reserved provider's role tag, or a role_models key) — a
 *     role pick stages inference.role_models.<role> (MANUAL text entry:
 *     reserved models are specific known ids; no per-role catalog fetch).
 *     inference.model / inference.role_models do NOT double-render inside
 *     the inference section.
 *   - comment_* documentation keys are NOT properties and never render.
 *
 *  WHAT IT DOES NOT DO: range/enum validation of the FILE's existing
 *  values (the save gate's valijson pass owns that — the seam only parses
 *  EDITOR text per the row's type), overlay provenance, and anything TUI.
 *
 *  Pure — no terminal, no widget, no network (tests/test_config_browser.cpp
 *  pins it offline).
 */

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cerrno>
#include <string>
#include <vector>

#include "core/config_writer.h"  // ConfigPatch (the store's output)
#include "core/json_util.h"      // parse policy + typed reads/makers
#include "core/provider_pool.h"  // isGeneralPoolRole (the models section)

namespace nexus {

/// The value kind of a knob (the schema's "type" + "enum" + the array
/// shape). The editors key off it: kEnum/kBoolean → the picker; the rest
/// → the inline Input.
enum class ConfigRowType {
  kString,      ///< free text
  kInteger,     ///< whole number
  kNumber,      ///< decimal number
  kBoolean,     ///< true / false
  kEnum,        ///< one of enumValues
  kStringArray, ///< a list of strings, edited comma-separated
  kUnknown,     ///< a shape the browser does not edit (never staged)
};

/// One browser row: a leaf knob of the config surface.
struct ConfigBrowserRow {
  std::string section;            ///< display group ("inference", "models",
                                  ///< "providers[1] · nim-distill", …)
  std::vector<std::string> path;  ///< member path from the root; a NUMERIC
                                  ///< segment indexes an array element (the
                                  ///< writer addresses provider knobs this
                                  ///< way)
  std::string pathText;           ///< dotted display ("inference.providers[1].api_key")
  std::string label;              ///< the knob name within its section (the
                                  ///< role's tag in the models section)
  std::string valueText;          ///< the DISPLAY value (secrets masked;
                                  ///< "(unset)" when the key is absent;
                                  ///< "(empty)" for a present-but-empty
                                  ///< string / empty array)
  std::string rawText;            ///< the UNMASKED value text ("" when
                                  ///< absent) — the edit pre-fill and the
                                  ///< secret's real carry for save
  ConfigRowType type = ConfigRowType::kUnknown;
  std::vector<std::string> enumValues;  ///< kEnum only (the picker's choices)
  bool editable = true;                 ///< false = display-only (kUnknown)
  bool secret = false;                  ///< api_key/key-shaped: masked
                                        ///< display, confirmed edit
};

/// The display tokens (pinned by the test — the UI and the seam must agree
/// on them).
inline constexpr const char* kConfigUnsetValue = "(unset)";
inline constexpr const char* kConfigEmptyValue = "(empty)";

/// TRUE when the knob name carries a secret (the schema spells the key
/// "api_key" or "key" — both spellings mask).
inline bool isSecretKnobName(const std::string& name) {
  return name == "api_key" || name == "key";
}

/// THE SECRET-MASKING RULE: empty → empty; 8 chars or fewer → a FIXED
/// eight stars (no length leak); longer → the first four chars, an
/// ellipsis, and the last four (the opencode/1password "last four"
/// convention — enough to recognize WHICH key, not enough to reuse it).
inline std::string maskSecretValue(const std::string& value) {
  if (value.empty()) return std::string();
  if (value.size() <= 8) return std::string(8, '*');
  return value.substr(0, 4) + "\u2026" + value.substr(value.size() - 4);
}

/// Build the browser's rows: the schema is the single source of the
/// surface, the config supplies the current values and the dynamic keys
/// (providers, role_models, mcp_servers, env). Sections come back grouped
/// (first-appearance order); the MODELS section leads.
inline std::vector<ConfigBrowserRow> buildConfigBrowserRows(
    const rapidjson::Value& schema, const rapidjson::Value& config);

/** @brief The staged-edit store (the browser's memory between stages and
 *  the save).
 *
 *  stage() parses the editor's text PER THE ROW'S TYPE (a bad parse is a
 *  loud err, never a staged garbage value); undo() drops one staged edit;
 *  patches() serializes the store to the writer's ConfigPatch list. The
 *  patch values borrow the store's allocator pool — the store must OUTLIVE
 *  their last use (the save path: patches → applyConfigPatches (validate)
 *  → saveConfigKeys (write) → clear, all in one breath).
 *
 *  UI-thread-only (the browser owns it; no locks).
 */
class ConfigEditStore {
 public:
  /// Stage `text` for the row (parsed per the row's type; an enum text
  /// outside enumValues is refused). Replaces any prior staged edit at the
  /// same path. False + `err` on a type mismatch — nothing is staged.
  bool stage(const ConfigBrowserRow& row, const std::string& text,
             std::string& err);

  /// Drop the staged edit at `path`. True when one existed.
  bool undo(const std::vector<std::string>& path);

  /// Is there a staged edit at `path`?
  bool hasStaged(const std::vector<std::string>& path) const;

  /// The raw staged text at `path` ("" when unstaged) — the display carry;
  /// the CALLER masks it for a secret row (the store does not know the
  /// row's secret flag at read time).
  std::string stagedTextOf(const std::vector<std::string>& path) const;

  /// The number of staged edits.
  std::size_t size() const { return entries_.size(); }

  /// Drop every staged edit (the save's success path). Previously
  /// returned patch values stay valid (the pool is never freed before the
  /// store dies).
  void clear() { entries_.clear(); }

  /// Serialize to the writer's patch list (staging order). The values
  /// borrow the store's pool — see the class banner. NOT const: the
  /// allocator hands out pool memory through a non-const reference (the
  /// borrow is stable for the store's lifetime either way).
  std::vector<ConfigPatch> patches();

 private:
  /// One staged edit: the path + the typed parse of the staged text + the
  /// raw text (the display carry).
  struct Entry {
    std::vector<std::string> path;
    ConfigRowType type = ConfigRowType::kUnknown;
    std::string text;                 ///< as staged (display)
    std::string str;                  ///< kString / kEnum
    std::int64_t integer = 0;         ///< kInteger
    double number = 0.0;              ///< kNumber
    bool flag = false;                ///< kBoolean
    std::vector<std::string> strings; ///< kStringArray
  };

  /// The allocator pool every patch value borrows (a MemoryPoolAllocator
  /// never frees before its owner dies — kNeedFree=false — so the borrow
  /// is stable for the store's lifetime).
  rapidjson::MemoryPoolAllocator<> pool_;
  std::vector<Entry> entries_;
};

// ==== implementation (header-only, the repo's pure-seam pattern) ============

namespace config_browser_detail {

/// Dotted display path: a numeric segment renders as "[n]" (the array
/// index), every other segment as ".name".
inline std::string joinPathText(const std::vector<std::string>& path) {
  std::string out;
  for (std::size_t i = 0; i < path.size(); ++i) {
    const std::string& s = path[i];
    if (i == 0) {
      out = s;
      continue;
    }
    bool numeric = !s.empty();
    for (char c : s)
      if (c < '0' || c > '9') numeric = false;
    if (numeric)
      out += "[" + s + "]";
    else
      out += "." + s;
  }
  return out;
}

/// A scalar value's canonical display text (numbers via the compact
/// writer — the shortest round-trip form; booleans as true/false).
inline std::string scalarToText(const rapidjson::Value& v) {
  rapidjson::StringBuffer sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  v.Accept(w);
  return std::string(sb.GetString(), sb.GetSize());
}

/// Find a member, or nullptr (the guard-every-member-read rule).
inline const rapidjson::Value* findMember(const rapidjson::Value& obj,
                                          const std::string& key) {
  if (!obj.IsObject()) return nullptr;
  auto it = obj.FindMember(key.c_str());
  if (it == obj.MemberEnd()) return nullptr;
  return &it->value;
}

/// The row's type from a schema node (the "enum" keyword wins; an
/// array-of-strings is the list shape).
inline ConfigRowType typeFromSchema(const rapidjson::Value& s) {
  if (!s.IsObject()) return ConfigRowType::kUnknown;
  if (s.HasMember("enum") && s["enum"].IsArray())
    return ConfigRowType::kEnum;
  const std::string t = getString(s, "type");
  if (t == "string") return ConfigRowType::kString;
  if (t == "integer") return ConfigRowType::kInteger;
  if (t == "number") return ConfigRowType::kNumber;
  if (t == "boolean") return ConfigRowType::kBoolean;
  if (t == "array") {
    const rapidjson::Value* items = findMember(s, "items");
    if (items && getString(*items, "type") == "string")
      return ConfigRowType::kStringArray;
    return ConfigRowType::kUnknown;  // array-of-objects: the walker groups
  }
  return ConfigRowType::kUnknown;  // object / missing: the walker groups
}

/// Fill one leaf row's value fields from the (optional) config value.
inline void fillRowValue(ConfigBrowserRow& row,
                         const rapidjson::Value* configValue) {
  if (!configValue) {
    row.valueText = kConfigUnsetValue;
    row.rawText.clear();
    return;
  }
  if (row.type == ConfigRowType::kStringArray) {
    if (!configValue->IsArray()) {
      row.valueText = kConfigUnsetValue;
      return;
    }
    std::string joined;
    bool first = true;
    for (auto eltIt = configValue->Begin(); eltIt != configValue->End();
         ++eltIt) {
      if (!first) joined += ", ";
      first = false;
      if (eltIt->IsString())
        joined += std::string(eltIt->GetString(), eltIt->GetStringLength());
      else
        joined += scalarToText(*eltIt);
    }
    row.rawText = joined;
    row.valueText = joined.empty() ? kConfigEmptyValue : joined;
    return;
  }
  if (configValue->IsString()) {
    row.rawText = std::string(configValue->GetString(),
                              configValue->GetStringLength());
  } else {
    row.rawText = scalarToText(*configValue);
  }
  if (row.secret && !row.rawText.empty()) {
    row.valueText = maskSecretValue(row.rawText);
  } else {
    row.valueText = row.rawText.empty() ? kConfigEmptyValue : row.rawText;
  }
}

/// Append one leaf row.
inline void addLeafRow(std::vector<ConfigBrowserRow>* rows,
                       const std::string& section,
                       const std::vector<std::string>& path,
                       const rapidjson::Value& schemaNode,
                       const rapidjson::Value* configValue) {
  ConfigBrowserRow row;
  row.section = section;
  row.path = path;
  row.pathText = joinPathText(path);
  row.label = path.empty() ? std::string() : path.back();
  row.type = typeFromSchema(schemaNode);
  row.secret = isSecretKnobName(row.label);
  row.editable = row.type != ConfigRowType::kUnknown;
  if (row.type == ConfigRowType::kEnum && schemaNode.HasMember("enum")) {
    for (auto it = schemaNode["enum"].Begin(); it != schemaNode["enum"].End();
         ++it) {
      if (it->IsString())
        row.enumValues.emplace_back(it->GetString(), it->GetStringLength());
    }
  }
  fillRowValue(row, configValue);
  rows->push_back(std::move(row));
}

void walkObject(const rapidjson::Value& schemaObj,
                const rapidjson::Value* configObj,
                const std::vector<std::string>& path,
                const std::string& section,
                std::vector<ConfigBrowserRow>* rows);

/// The models section's rows (the chat row + one row per role). Roles come
/// from the config: a reserved provider's role tag ("" / "assistant" is
/// the CHAT pool — never a role row) plus every role_models key. A role's
/// current model: role_models.<role> when present, else the first reserved
/// provider's explicit model, else "(unset)".
inline void buildModelsRows(const rapidjson::Value& config,
                            std::vector<ConfigBrowserRow>* rows) {
  const std::string kSection = "models";
  const rapidjson::Value* inf = findMember(config, "inference");

  // The chat row: inference.model.
  {
    ConfigBrowserRow row;
    row.section = kSection;
    row.path = {"inference", "model"};
    row.pathText = "inference.model";
    row.label = "chat";
    row.type = ConfigRowType::kString;
    row.editable = true;
    fillRowValue(row, inf ? findMember(*inf, "model") : nullptr);
    rows->push_back(std::move(row));
  }

  // The role list: reserved provider tags first (config order), then any
  // role_models key without a provider (the operator may declare a role
  // before wiring its provider).
  std::vector<std::string> roles;
  auto addRole = [&](const std::string& role) {
    for (const auto& r : roles)
      if (r == role) return;
    roles.push_back(role);
  };
  if (inf) {
    if (const rapidjson::Value* provs = findMember(*inf, "providers")) {
      if (provs->IsArray()) {
        for (auto it = provs->Begin(); it != provs->End(); ++it) {
          if (!it->IsObject()) continue;
          const std::string role = getString(*it, "role");
          if (isGeneralPoolRole(role)) continue;  // the chat pool
          addRole(role);
        }
      }
    }
    if (const rapidjson::Value* rm = findMember(*inf, "role_models")) {
      if (rm->IsObject()) {
        for (auto it = rm->MemberBegin(); it != rm->MemberEnd(); ++it)
          addRole(std::string(it->name.GetString(),
                              it->name.GetStringLength()));
      }
    }
  }

  for (const auto& role : roles) {
    ConfigBrowserRow row;
    row.section = kSection;
    row.path = {"inference", "role_models", role};
    row.pathText = joinPathText(row.path);
    row.label = role;
    row.type = ConfigRowType::kString;
    row.editable = true;  // MANUAL text entry (the operator's choice —
                          // reserved models are specific known ids)
    const rapidjson::Value* val = nullptr;
    if (inf) {
      if (const rapidjson::Value* rm = findMember(*inf, "role_models")) {
        if (const rapidjson::Value* m = findMember(*rm, role)) val = m;
      }
    }
    if (!val && inf) {
      // The first reserved provider's explicit model for this role.
      if (const rapidjson::Value* provs = findMember(*inf, "providers")) {
        if (provs->IsArray()) {
          for (auto it = provs->Begin(); it != provs->End(); ++it) {
            if (!it->IsObject()) continue;
            if (getString(*it, "role") != role) continue;
            if (const rapidjson::Value* m = findMember(*it, "model")) {
              val = m;
              break;
            }
          }
        }
      }
    }
    fillRowValue(row, val);
    rows->push_back(std::move(row));
  }
}

inline void walkObject(const rapidjson::Value& schemaObj,
                       const rapidjson::Value* configObj,
                       const std::vector<std::string>& path,
                       const std::string& section,
                       std::vector<ConfigBrowserRow>* rows) {
  if (!schemaObj.IsObject()) return;
  const rapidjson::Value* props = findMember(schemaObj, "properties");
  if (!props || !props->IsObject()) return;

  for (auto it = props->MemberBegin(); it != props->MemberEnd(); ++it) {
    const std::string key(it->name.GetString(), it->name.GetStringLength());
    const rapidjson::Value& sub = it->value;

    // THE MODELS SURFACE is built separately (the chat row + the role
    // rows): inference.model and inference.role_models never render inside
    // the inference section.
    if (path.size() == 1 && path[0] == "inference" &&
        (key == "model" || key == "role_models"))
      continue;

    std::vector<std::string> childPath = path;
    childPath.push_back(key);
    const rapidjson::Value* child =
        configObj ? findMember(*configObj, key) : nullptr;

    const std::string type = getString(sub, "type");
    if (type == "object") {
      if (const rapidjson::Value* subProps = findMember(sub, "properties")) {
        // A nested object: the section is the key at the top level, the
        // enclosing section when nested deeper.
        const std::string childSection = path.empty() ? key : section;
        walkObject(sub, (child && child->IsObject()) ? child : nullptr,
                   childPath, childSection, rows);
      } else if (const rapidjson::Value* addProps =
                     findMember(sub, "additionalProperties")) {
        // An object of DYNAMIC keys (mcp_servers, …env).
        if (!child || !child->IsObject()) continue;
        const std::string addType = getString(*addProps, "type");
        if (addType == "object") {
          // One GROUP per config key (mcp_servers): walk the server's
          // schema through the additionalProperties schema.
          for (auto kit = child->MemberBegin(); kit != child->MemberEnd();
               ++kit) {
            const std::string dynKey(kit->name.GetString(),
                                     kit->name.GetStringLength());
            std::vector<std::string> dynPath = childPath;
            dynPath.push_back(dynKey);
            const std::string base = path.empty() ? key : section;
            walkObject(*addProps, &kit->value, dynPath,
                       base + " \u00b7 " + dynKey, rows);
          }
        } else {
          // One ROW per config key (…env: string → string).
          for (auto kit = child->MemberBegin(); kit != child->MemberEnd();
               ++kit) {
            std::vector<std::string> dynPath = childPath;
            dynPath.push_back(
                std::string(kit->name.GetString(), kit->name.GetStringLength()));
            addLeafRow(rows, section, dynPath, *addProps, &kit->value);
          }
        }
      }
      continue;
    }
    if (type == "array") {
      const rapidjson::Value* items = findMember(sub, "items");
      const bool objectArray =
          items && getString(*items, "type") == "object" &&
          findMember(*items, "properties") != nullptr;
      if (objectArray) {
        // An array of objects (inference.providers): one group per
        // element; the path carries the numeric index, the section names
        // the element. The array itself is NOT a row (its elements are).
        if (child && child->IsArray()) {
          rapidjson::SizeType i = 0;
          for (auto eltIt = child->Begin(); eltIt != child->End();
               ++eltIt, ++i) {
            std::vector<std::string> eltPath = childPath;
            eltPath.push_back(std::to_string(i));
            // The section: "providers[i]" for the known providers array,
            // the path text otherwise — plus the element's name when it
            // has one.
            std::string base = joinPathText(childPath);
            if (path.size() == 1 && path[0] == "inference" &&
                key == "providers")
              base = "providers";
            std::string eltSection = base + "[" + std::to_string(i) + "]";
            if (eltIt->IsObject()) {
              const std::string name = getString(*eltIt, "name");
              if (!name.empty()) eltSection += " \u00b7 " + name;
            }
            walkObject(*items, eltIt->IsObject() ? &*eltIt : nullptr, eltPath,
                       eltSection, rows);
          }
        }
      } else {
        // Array-of-strings (and every other items shape): ONE leaf row —
        // the comma-joined list (the patch replaces the array wholesale).
        addLeafRow(rows, section, childPath, sub, child);
      }
      continue;
    }
    // A scalar leaf (string / integer / number / boolean / enum).
    addLeafRow(rows, section, childPath, sub, child);
  }
}

}  // namespace config_browser_detail

inline std::vector<ConfigBrowserRow> buildConfigBrowserRows(
    const rapidjson::Value& schema, const rapidjson::Value& config) {
  std::vector<ConfigBrowserRow> rows;
  // The models surface leads (the design: "the model surface is a
  // first-class section").
  config_browser_detail::buildModelsRows(config, &rows);
  // The schema walk: root scalars live in "general"; everything else
  // names its own section.
  std::vector<ConfigBrowserRow> rest;
  config_browser_detail::walkObject(
      schema, config.IsObject() ? &config : nullptr, {}, "general", &rest);
  // Group `rest` by section, first-appearance order (the walker emits
  // sections in schema order; grouping keeps each section contiguous).
  std::vector<std::string> order;
  std::vector<std::vector<ConfigBrowserRow>> buckets;
  for (auto& row : rest) {
    bool placed = false;
    for (std::size_t s = 0; s < order.size(); ++s) {
      if (order[s] == row.section) {
        buckets[s].push_back(std::move(row));
        placed = true;
        break;
      }
    }
    if (!placed) {
      order.push_back(row.section);
      buckets.push_back({std::move(row)});
    }
  }
  for (auto& bucket : buckets)
    rows.insert(rows.end(), bucket.begin(), bucket.end());
  return rows;
}

inline bool ConfigEditStore::stage(const ConfigBrowserRow& row,
                                   const std::string& text,
                                   std::string& err) {
  err.clear();
  if (!row.editable || row.type == ConfigRowType::kUnknown) {
    err = "this knob is not editable here";
    return false;
  }
  Entry e;
  e.path = row.path;
  e.type = row.type;
  e.text = text;
  switch (row.type) {
    case ConfigRowType::kString:
    case ConfigRowType::kEnum: {
      // An enum text outside the choices is refused HERE (the picker only
      // offers choices; a typed value must still match).
      if (!row.enumValues.empty()) {
        bool ok = false;
        for (const auto& v : row.enumValues)
          if (v == text) ok = true;
        if (!ok) {
          std::string joined;
          for (const auto& v : row.enumValues) {
            if (!joined.empty()) joined += " | ";
            joined += v;
          }
          err = "'" + text + "' is not one of: " + joined;
          return false;
        }
      }
      e.str = text;
      break;
    }
    case ConfigRowType::kInteger: {
      if (text.empty()) {
        err = "an integer knob needs a number";
        return false;
      }
      const char* begin = text.c_str();
      char* end = nullptr;
      errno = 0;
      const long long v = std::strtoll(begin, &end, 10);
      if (end != begin + text.size() || errno == ERANGE) {
        err = "'" + text + "' is not an integer";
        return false;
      }
      e.integer = v;
      break;
    }
    case ConfigRowType::kNumber: {
      if (text.empty()) {
        err = "a number knob needs a number";
        return false;
      }
      const char* begin = text.c_str();
      char* end = nullptr;
      errno = 0;
      const double v = std::strtod(begin, &end);
      if (end != begin + text.size() || errno == ERANGE) {
        err = "'" + text + "' is not a number";
        return false;
      }
      e.number = v;
      break;
    }
    case ConfigRowType::kBoolean: {
      if (text == "true")
        e.flag = true;
      else if (text == "false")
        e.flag = false;
      else {
        err = "a boolean knob takes true or false";
        return false;
      }
      break;
    }
    case ConfigRowType::kStringArray: {
      // Comma-separated; empty text = the empty list (a clear); elements
      // are trimmed, empties dropped.
      if (!text.empty()) {
        std::size_t start = 0;
        while (start <= text.size()) {
          std::size_t comma = text.find(',', start);
          std::string part = text.substr(
              start, comma == std::string::npos ? std::string::npos
                                                : comma - start);
          // trim
          const auto b = part.find_first_not_of(" \t");
          const auto z = part.find_last_not_of(" \t");
          if (b != std::string::npos) e.strings.push_back(part.substr(b, z - b + 1));
          if (comma == std::string::npos) break;
          start = comma + 1;
        }
      }
      break;
    }
    default:
      err = "this knob is not editable here";
      return false;
  }
  // Replace an existing entry at the same path IN PLACE (re-staging is a
  // correction, not a new edit).
  for (auto& existing : entries_) {
    if (existing.path == row.path) {
      existing = std::move(e);
      return true;
    }
  }
  entries_.push_back(std::move(e));
  return true;
}

inline bool ConfigEditStore::undo(const std::vector<std::string>& path) {
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    if (it->path == path) {
      entries_.erase(it);
      return true;
    }
  }
  return false;
}

inline bool ConfigEditStore::hasStaged(
    const std::vector<std::string>& path) const {
  for (const auto& e : entries_)
    if (e.path == path) return true;
  return false;
}

inline std::string ConfigEditStore::stagedTextOf(
    const std::vector<std::string>& path) const {
  for (const auto& e : entries_)
    if (e.path == path) return e.text;
  return std::string();
}

inline std::vector<ConfigPatch> ConfigEditStore::patches() {
  std::vector<ConfigPatch> out;
  out.reserve(entries_.size());
  for (const auto& e : entries_) {
    ConfigPatch p;
    p.path = e.path;
    switch (e.type) {
      case ConfigRowType::kString:
      case ConfigRowType::kEnum:
        // Copied into the pool: the patch value borrows pool memory,
        // stable for the store's lifetime.
        p.value.SetString(e.str.c_str(),
                          static_cast<rapidjson::SizeType>(e.str.size()),
                          pool_);
        break;
      case ConfigRowType::kInteger:
        if (e.integer >= -2147483648LL && e.integer <= 2147483647LL)
          p.value.SetInt(static_cast<int>(e.integer));
        else
          p.value.SetInt64(e.integer);
        break;
      case ConfigRowType::kNumber:
        p.value.SetDouble(e.number);
        break;
      case ConfigRowType::kBoolean:
        p.value.SetBool(e.flag);
        break;
      case ConfigRowType::kStringArray: {
        rapidjson::Value arr(rapidjson::kArrayType);
        for (const auto& s : e.strings) {
          rapidjson::Value sv;
          sv.SetString(s.c_str(), static_cast<rapidjson::SizeType>(s.size()),
                       pool_);
          arr.PushBack(sv, pool_);
        }
        p.value = std::move(arr);  // the element buffer lives in pool_
        break;
      }
      default:
        continue;  // kUnknown is never staged
    }
    out.push_back(std::move(p));
  }
  return out;
}

}  // namespace nexus

#endif  // NEXUS_TUI_CONFIG_BROWSER_H