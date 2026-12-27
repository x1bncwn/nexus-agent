#ifndef NEXUS_MEMORY_CONDENSE_H
#define NEXUS_MEMORY_CONDENSE_H

/** @file memory_condense.h
 *  @brief The CONDENSE seam — the pure prompt + the action parse (G1 Task 3a).
 *
 *  The lifecycle's LLM pass (Task 3b applies it under the deterministic
 *  gate of Task 2 ✓): the record store grows with every distill ✓, so a
 *  scheduled pass keeps it TRUE and SMALL ✓ — merge drifted facts, delete
 *  contradicted/superseded ones, add what the recent activity established ✓.
 *
 *  THE GROUNDING (claude-code, verified 2026-12-25 —
 *  plans/reference-notes/claude-code.md): deterministic code NEVER deletes
 *  memory content; an LLM pass executes consolidation under a prompt
 *  (`src/services/autoDream/consolidationPrompt.ts:44-60` ✓: merge /
 *  absolute dates / delete contradicted / prune index), gated by cheap
 *  deterministic scheduling (Task 2's condenseGateOpen ✓) and bounded by
 *  deterministic guards at APPLY time (Task 3b ✓: unknown-id drop,
 *  >50%-destructive reject, the backup veto). The reference's
 *  consolidation prompt is the contract's model ✓; our guards are the
 *  extra insurance claude-code lacks (its files are regenerable ✓ — our DB
 *  is the memory's source of truth ✓).
 *
 *  PURE ✓ — header-only, no DB, no network, no thread (the
 *  context_compaction.h / memory_capture.h pattern ✓). Unit-tested by
 *  tests/test_memory_condense.cpp ✓.
 */

#include <cstddef>
#include <string>
#include <vector>

#include "core/json_util.h"
#include "core/memory_capture.h"  // captureTrim ✓ (the fence carrier's trim)

namespace nexus {

/// One condense action ✓ — the LLM's per-record decision ✓.
struct CondenseAction {
  std::string kind;         ///< "delete" | "add" ✓.
  std::string id;           ///< delete ✓: the record id (or its prefix ✓ —
                            ///< Task 3b resolves prefixes ✓).
  std::string fact;         ///< add ✓: the durable fact's text ✓.
  double confidence = 0.0;  ///< add ✓: [0,1] ✓.
  std::string status;       ///< add ✓: open / investigating / blocked /
                            ///< resolved ✓ (the store's vocabulary ✓).
  std::string reason;       ///< both ✓ (optional ✓): the why ✓.
};

/// One manifest row ✓ — an existing record as the prompt shows it ✓.
struct CondenseManifestRow {
  std::string idPrefix;  ///< the record's id (prefix ✓ — the prompt shows it,
                         ///< the LLM echoes it, Task 3b resolves it ✓).
  std::string fact;      ///< the fact text ✓ (truncated at the prompt seam ✓).
  int ageDays = 0;       ///< the age in days ✓ — staleness is VISIBLE at the
                         ///< decision point ✓ (the recall-time age's twin ✓).
  std::string status;    ///< the record's status ✓.
};

/// The caps ✓ — the manifest is bounded by COUNT and per-row fact length ✓;
/// the digest by CHARACTERS ✓ (the kCaptureLogCharCap mirror ✓ — the prompt
/// never grows with the store ✓).
inline constexpr std::size_t kCondenseManifestMaxRows = 96;
inline constexpr std::size_t kCondenseFactCharCap = 200;
inline constexpr std::size_t kCondenseDigestCharCap = 24000;

/// The contract ✓ — claude-code's consolidation shape ✓
/// (consolidationPrompt.ts:44-60 ✓): merge drifted facts (delete + add),
/// ABSOLUTE dates, delete contradicted/superseded ✓, add what the recent
/// activity established ✓ — and the empty array is a first-class answer ✓
/// (a pass that changes nothing is a valid pass ✓).
inline const char* condenseContract() {
  return
      "You are the memory CONDENSER for a coding agent. The record store "
      "has grown; this is the periodic consolidation pass — keep it TRUE "
      "and SMALL. You receive (1) a MANIFEST of the existing records (id "
      "prefix, age, status, fact) and (2) a digest of the recent "
      "activity.\n"
      "\n"
      "Output contract — a JSON array of actions, NOTHING else:\n"
      "- {\"action\":\"delete\",\"id\":\"<the manifest id prefix>\","
      "\"reason\":\"<why>\"} — the fact is contradicted, superseded, or no "
      "longer true. To MERGE drifted facts: delete the stale one AND add "
      "the corrected one in the SAME array.\n"
      "- {\"action\":\"add\",\"fact\":\"<the durable fact>\","
      "\"confidence\":<0..1>,\"status\":"
      "\"open|investigating|blocked|resolved\",\"reason\":\"<what "
      "established it>\"} — what the recent activity established that the "
      "manifest does not yet carry.\n"
      "\n"
      "Rules:\n"
      "- Delete ONLY records the manifest lists, by their id prefix.\n"
      "- Never restate a manifest fact as an \"add\" — the store keeps one "
      "record per fact; revising means delete + add.\n"
      "- Use ABSOLUTE dates in facts (\"2026-12-26\"), never relative ones "
      "(\"today\", \"last week\").\n"
      "- Few, surgical actions beat many: an EMPTY array [] is the right "
      "answer whenever nothing needs changing.\n";
}

/// The prompt ✓ — the contract + the bounded manifest + the digest ✓. The
/// manifest's count is the TRUE count ✓ (the omission note says what the
/// cap cut ✓ — the LLM never sees a silent truncation ✓).
inline std::string buildCondensePrompt(
    const std::vector<CondenseManifestRow>& manifest,
    const std::string& activityDigest) {
  std::string prompt = condenseContract();
  prompt += "\n--- memory manifest (" + std::to_string(manifest.size()) +
            " record(s)) ---\n";
  std::size_t shown = 0;
  for (const auto& row : manifest) {
    if (shown >= kCondenseManifestMaxRows) break;
    std::string fact = row.fact;
    if (fact.size() > kCondenseFactCharCap)
      fact = fact.substr(0, kCondenseFactCharCap) + "...";
    prompt += "[" + row.idPrefix + "] (age " + std::to_string(row.ageDays) +
              "d, " + row.status + ") " + fact + "\n";
    ++shown;
  }
  if (manifest.size() > shown)
    prompt += "... " + std::to_string(manifest.size() - shown) +
              " more record(s) omitted — the manifest is bounded\n";
  prompt += "--- end of memory manifest ---\n\n";
  std::string digest = activityDigest;
  if (digest.size() > kCondenseDigestCharCap)
    digest = digest.substr(0, kCondenseDigestCharCap) +
             "\n... [digest truncated]\n";
  prompt += "--- recent activity ---\n" + digest +
            "\n--- end of recent activity ---\n";
  return prompt;
}

/// THE OUTPUT GATE ✓ — the two-layer parse (parseDistillRecords' shape ✓).
///
/// Layer 1 ✓: the body must be a JSON ARRAY ✓ (the typed-parse contract ✓ —
/// digit-leading prose parses as a NUMBER with the tail ignored, and the
/// structural gate rejects it ✓).
/// Layer 2 ✓: every item is an object whose members are EXACTLY from
/// {action, id, fact, confidence, status, reason} ✓ (an extra field
/// rejects ✓); action is "delete" or "add" ✓; delete carries a non-empty
/// id ✓; add carries fact (non-empty) + confidence (number [0,1]) + status
/// (one of the four) ✓.
///
/// All-or-nothing ✓: any violation rejects the WHOLE body ✓ (a half-parsed
/// action set is worse than none ✓ — Task 3b applies under the guards).
/// An empty array is a PASS ✓.
inline bool parseCondenseActions(const std::string& raw,
                                 std::vector<CondenseAction>& out) {
  out.clear();
  std::string body = captureTrim(raw);
  const std::size_t first = body.find("```");
  if (first != std::string::npos) {
    const std::size_t last = body.rfind("```");
    if (last > first) body = body.substr(first + 3, last - first - 3);
    body = captureTrim(body);
    if (body.size() >= 4 && body.compare(0, 4, "json") == 0)
      body = captureTrim(body.substr(4));
  }
  rapidjson::Document root;
  if (!parseJson(body, root)) return false;  // layer 1
  if (!root.IsArray()) return false;         // layer 1
  std::vector<CondenseAction> actions;
  for (const auto& item : root.GetArray()) {
    if (!item.IsObject()) return false;  // layer 2
    // The member set is EXACTLY the six keys ✓ — an extra field rejects ✓.
    for (auto it = item.MemberBegin(); it != item.MemberEnd(); ++it) {
      const std::string key(it->name.GetString(), it->name.GetStringLength());
      if (key != "action" && key != "id" && key != "fact" &&
          key != "confidence" && key != "status" && key != "reason")
        return false;
    }
    if (!item.HasMember("action") || !item["action"].IsString()) return false;
    const std::string action(item["action"].GetString(),
                             item["action"].GetStringLength());
    CondenseAction a;
    if (action == "delete") {
      a.kind = "delete";
      if (!item.HasMember("id") || !item["id"].IsString()) return false;
      a.id.assign(item["id"].GetString(), item["id"].GetStringLength());
      if (a.id.empty()) return false;
    } else if (action == "add") {
      a.kind = "add";
      if (!item.HasMember("fact") || !item["fact"].IsString()) return false;
      a.fact.assign(item["fact"].GetString(), item["fact"].GetStringLength());
      if (a.fact.empty()) return false;
      if (!item.HasMember("confidence") || !item["confidence"].IsNumber())
        return false;
      a.confidence = item["confidence"].GetDouble();
      if (a.confidence < 0.0 || a.confidence > 1.0) return false;
      if (!item.HasMember("status") || !item["status"].IsString())
        return false;
      a.status.assign(item["status"].GetString(),
                      item["status"].GetStringLength());
      if (a.status != "open" && a.status != "investigating" &&
          a.status != "blocked" && a.status != "resolved")
        return false;
    } else {
      return false;  // an unknown action name ✓.
    }
    if (item.HasMember("reason") && item["reason"].IsString())
      a.reason.assign(item["reason"].GetString(),
                      item["reason"].GetStringLength());
    actions.push_back(std::move(a));
  }
  out = std::move(actions);
  return true;
}

}  // namespace nexus

#endif  // NEXUS_MEMORY_CONDENSE_H