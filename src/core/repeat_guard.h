#ifndef NEXUS_REPEAT_GUARD_H
#define NEXUS_REPEAT_GUARD_H

#include "core/json_util.h"

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace nexus {

/**
 * THE REPEAT GUARD ✓ — the advisory chain over the tool loop's calls ✓.
 *
 * CONTRACTS:
 *  - ADVISORY ✓: the guard NEVER blocks, delays, or rewrites a call ✓ — a
 *    threshold hit appends a reminder to the result text ✓.
 *  - THE CHAIN ✓: one identity (tool name + canonical args) with a
 *    consecutive count ✓; a different tracked call REPLACES the chain
 *    (the count restarts at 1) ✓.
 *  - CANONICAL ARGS ✓: objects with keys deep-sorted ✓, arrays in order ✓,
 *    scalars in compact serialized form ✓ — two argument objects differing
 *    only in property order are the SAME call ✓. The chain key always
 *    compares the FULL canonical string ✓.
 *  - REMINDERS fire at EXACT configured counts ✓ — never between them,
 *    never past the last ✓ (the first threshold is the gentle tier ✓; the
 *    later ones are detailed with a bounded args preview ✓).
 *  - EXCLUDED tools ✓ are TRANSPARENT ✓: neither counted nor reset ✓
 *    (bookkeeping calls interleaved into a loop cannot launder it ✓).
 *  - RESTART-set tools ✓: a SUCCESSFUL call ends the chain without
 *    counting ✓; a failed call counts like any other ✓.
 *  - STATE is per-turn ✓ — the owner holds one guard per request ✓ (a new
 *    turn starts a fresh chain ✓; an operator interjection mid-turn resets
 *    it ✓).
 *  - THREAD ✓: the owner's worker thread only ✓ (the tool loop ✓).
 */

/// The reminder thresholds ✓ — the consecutive counts at which a reminder
/// fires ✓ (the first is the gentle tier ✓; the later ones detailed ✓).
inline constexpr int kRepeatGuardThresholds[] = {3, 5, 8};

inline constexpr std::size_t kRepeatGuardThresholdCount =
    sizeof(kRepeatGuardThresholds) / sizeof(kRepeatGuardThresholds[0]);

/// The args preview bound ✓ — the detailed reminder quotes at most this
/// many BYTES of the canonical args ✓ (the cut lands on a UTF-8 boundary ✓;
/// the bound covers the model-visible text only ✓ — the chain key compares
/// the FULL canonical string ✓).
inline constexpr std::size_t kRepeatGuardArgsPreviewChars = 500;

/// The tools transparent to the chain ✓ (bookkeeping ✓ — neither counted
/// nor reset ✓).
inline bool repeatGuardExcluded(const std::string& toolName) {
  return toolName == "todo" || toolName == "think";
}

/// The tools whose SUCCESSFUL call ends the chain without counting ✓ (the
/// waits and observers ✓ — a failed call counts like any other ✓).
inline bool repeatGuardRestarts(const std::string& toolName) {
  return toolName == "job_output" || toolName == "ask_user" ||
         toolName == "subagent_status";
}

/// The key as a JSON string ✓ — compact, escaped ✓.
inline std::string canonicalKeyString(const std::string& key) {
  rapidjson::StringBuffer sb;
  rapidjson::Writer<rapidjson::StringBuffer> w(sb);
  w.String(key.data(), key.size());
  return sb.GetString();
}

/// The canonical form ✓ — objects with keys deep-sorted ✓, arrays in order
/// ✓, scalars in compact serialized form ✓. Two values with equal canonical
/// forms are the same call's arguments ✓. Pure ✓ (no state, no allocation
/// beyond the returned string ✓).
inline std::string canonicalArgsJson(const rapidjson::Value& v) {
  switch (v.GetType()) {
    case rapidjson::kObjectType: {
      std::vector<std::pair<std::string, const rapidjson::Value*>> members;
      members.reserve(v.MemberCount());
      for (auto& m : v.GetObject())
        members.emplace_back(
            std::string(m.name.GetString(), m.name.GetStringLength()),
            &m.value);
      std::sort(members.begin(), members.end(),
                [](const auto& a, const auto& b) { return a.first < b.first; });
      std::string out = "{";
      for (size_t i = 0; i < members.size(); ++i) {
        if (i != 0) out += ",";
        out += canonicalKeyString(members[i].first);
        out += ":";
        out += canonicalArgsJson(*members[i].second);
      }
      out += "}";
      return out;
    }
    case rapidjson::kArrayType: {
      std::string out = "[";
      for (rapidjson::SizeType i = 0; i < v.Size(); ++i) {
        if (i != 0) out += ",";
        out += canonicalArgsJson(v[i]);
      }
      out += "]";
      return out;
    }
    default:
      return serializeJson(v);
  }
}

/// The head-truncated preview ✓ — at most the preview bound, cut on a UTF-8
/// boundary ✓, with the omitted count marked ✓. Pure ✓.
inline std::string repeatGuardPreview(const std::string& canonical) {
  if (canonical.size() <= kRepeatGuardArgsPreviewChars) return canonical;
  std::size_t cut = kRepeatGuardArgsPreviewChars;
  while (cut > 0 &&
         (static_cast<unsigned char>(canonical[cut]) & 0xC0) == 0x80)
    --cut;
  return canonical.substr(0, cut) + "… (+" +
         std::to_string(canonical.size() - cut) + " more chars)";
}

/// The reminder text for one chain state ✓ — EMPTY unless the count is
/// exactly a configured threshold ✓ (the first threshold is the gentle
/// tier ✓; the later ones name the tool, the run length and the bounded
/// args preview ✓). Pure ✓.
inline std::string repeatGuardReminder(const std::string& toolName, int count,
                                       const std::string& canonicalArgs) {
  if (count == kRepeatGuardThresholds[0])
    return "You are repeating the exact same tool call with identical "
           "arguments. Carefully analyze the previous result before calling "
           "again: if the task is not complete, try a different approach or "
           "different arguments instead of repeating the call.";
  for (std::size_t i = 1; i < kRepeatGuardThresholdCount; ++i) {
    if (count == kRepeatGuardThresholds[i])
      return "Repeated tool call detected:\n"
             "- tool: " +
             toolName + "\n"
                        "- consecutive_calls: " + std::to_string(count) +
                        "\n"
                        "- arguments: " + repeatGuardPreview(canonicalArgs) +
                        "\n"
                        "The repeated calls are not making progress. Do not "
                        "call this tool with these exact arguments again. "
                        "Inspect the latest result and choose a different "
                        "action, different arguments, or finish the task if "
                        "enough evidence has been gathered.";
  }
  return "";
}

/// THE PER-TURN CHAIN ✓ — one identity + its consecutive count ✓. The
/// owner constructs one guard per request ✓ (the turn boundary IS the
/// lifetime ✓). Worker-thread only ✓.
class RepeatGuard {
 public:
  /// Observe one EXECUTED call ✓ — the count point is POST-execution ✓
  /// (`succeeded` is the result's error state ✓). Returns the reminder to
  /// append to the result (EMPTY when none fires ✓). A successful
  /// restart-set call ends the chain without counting ✓; an excluded tool
  /// is transparent ✓; a different tracked call replaces the chain ✓.
  std::string observe(const std::string& toolName,
                      const rapidjson::Value& args, bool succeeded) {
    if (succeeded && repeatGuardRestarts(toolName)) {
      reset();
      return std::string();
    }
    if (repeatGuardExcluded(toolName)) return std::string();
    const std::string canonical = canonicalArgsJson(args);
    count_ = (name_ == toolName && args_ == canonical) ? count_ + 1 : 1;
    name_ = toolName;
    args_ = std::move(canonical);
    return repeatGuardReminder(toolName, count_, args_);
  }

  /// Clear the chain ✓ (the turn/interjection boundary ✓).
  void reset() {
    name_.clear();
    args_.clear();
    count_ = 0;
  }

 private:
  std::string name_;
  std::string args_;
  int count_ = 0;
};

}  // namespace nexus

#endif  // NEXUS_REPEAT_GUARD_H