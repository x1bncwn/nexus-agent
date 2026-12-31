#ifndef NEXUS_MEMORY_EXTRACT_H
#define NEXUS_MEMORY_EXTRACT_H

/** @file memory_extract.h
 *  @brief The DETERMINISTIC EXTRACTOR — the memory distiller's fact source,
 *         with no model in the loop.
 *
 *  extractFacts reads typed session events and emits DistilledRecords in
 *  three tiers keyed to their source:
 *
 *   - STRUCTURED (kExtractConfidenceStructured): the tool/call events'
 *     typed `arguments` JSON — the shell tool's argv shapes and the file
 *     tools' path/pattern members. Tool RESULTS are NOT a source (the
 *     transient, not the durable).
 *   - PROSE (kExtractConfidenceProse): the user/message and
 *     assistant/message CONTENT whose clause matches the signal-phrase
 *     catalog (decisions / conventions / gotchas / operator constraints).
 *   - REASONING (kExtractConfidenceReasoning): the same catalog over the
 *     assistant/message event's top-level `reasoning` member.
 *
 *  HIGH PRECISION: ambiguity emits NOTHING — an event with no structure
 *  and no confident signal match produces no record; there is no
 *  best-guess path. A fact is trimmed to its containing clause, deduped
 *  by exact text, and bounded (kExtractFactCharCap per value,
 *  kExtractMaxFacts per pass).
 *
 *  The shell tool REFUSES the legacy free-form `command` shape (argv-only
 *  is its security model), so such a call never ran and is NOT mined.
 *
 *  PURE — header-only, no DB, no network, no thread (the memory_sketch.h
 *  pattern). Unit-tested by tests/test_memory_extract.cpp.
 */

#include <cctype>
#include <cstddef>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/json_util.h"
#include "core/memory_capture.h"  // DistilledRecord ✓, SessionEvent ✓, captureTrim ✓, captureAlnumCount ✓

namespace nexus {

/// The tier confidences ✓ — keyed to the source's reliability ✓.
inline constexpr double kExtractConfidenceStructured = 0.9;
inline constexpr double kExtractConfidenceProse = 0.7;
inline constexpr double kExtractConfidenceReasoning = 0.6;

/// One extracted value's cap ✓ — a command/path/pattern longer than this
/// is SKIPPED ✓ (an unbounded value is not a fact ✓).
inline constexpr std::size_t kExtractFactCharCap = 400;

/// One pass's record cap ✓ — the forced /distill over a huge span stays
/// bounded ✓ (first-come order ✓; the recall budget bounds what ships ✓).
inline constexpr std::size_t kExtractMaxFacts = 256;

/// The signal-phrase catalog ✓ — the contract's durable categories
/// (decisions / conventions / gotchas / operator constraints ✓). A clause
/// fires ONLY on a phrase match (case-insensitive ✓); the phrases are
/// lowercase ✓.
inline const std::vector<const char*>& extractSignalPhrases() {
  static const std::vector<const char*> kPhrases = {
      // decisions ✓
      "we decided", "decided to", "decided that", "decided on",
      "the decision", "decision:", "we chose", "chose to",
      // conventions ✓
      "by convention", "the convention", "our rule", "the rule is",
      "always use", "always run", "never use", "never run",
      "we prefer", "prefer to",
      // gotchas ✓
      "footgun", "gotcha", "turned out", "be careful", "watch out",
      "pitfall", "the trap",
      // operator constraints ✓
      "the operator requires", "the operator must", "the operator wants",
      "the operator ruled", "the operator's rule", "the operator constraint",
      "operator directive",
  };
  return kPhrases;
}

/// The clause splitter ✓ — boundaries: newline, `;`, and `.!?` when
/// followed by whitespace or end-of-text (a `.` INSIDE a value — a path,
/// a version — is not a boundary ✓). Each clause is returned raw; the
/// caller trims ✓.
inline std::vector<std::string> extractClauses(const std::string& text) {
  std::vector<std::string> out;
  std::string cur;
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char ch = text[i];
    bool boundary = false;
    if (ch == '\n' || ch == ';') {
      boundary = true;
    } else if (ch == '.' || ch == '!' || ch == '?') {
      boundary = (i + 1 == text.size()) ||
                 std::isspace(static_cast<unsigned char>(text[i + 1])) != 0;
    }
    if (boundary) {
      out.push_back(cur);
      cur.clear();
      continue;
    }
    cur.push_back(ch);
  }
  out.push_back(cur);
  return out;
}

/// The record's status ✓ — set from an EXPLICIT signal only (never
/// inferred ✓): "blocked" / "resolved" words in the clause ✓; default
/// "open" ✓.
inline std::string extractStatus(const std::string& clauseLower) {
  if (clauseLower.find("blocked") != std::string::npos) return "blocked";
  if (clauseLower.find("resolved") != std::string::npos) return "resolved";
  return "open";
}

/// The prose/reasoning tier's pass ✓ — every clause carrying a signal
/// phrase becomes a record at `confidence` ✓; a clause without a match
/// emits NOTHING ✓. Dedup is by exact fact text ✓ (shared with the
/// structured tier's `seen` ✓).
inline void extractSignalFacts(const std::string& text, double confidence,
                               std::vector<DistilledRecord>& out,
                               std::unordered_set<std::string>& seen) {
  for (const std::string& raw : extractClauses(text)) {
    const std::string fact = captureTrim(raw);
    if (fact.empty() || fact.size() > kExtractFactCharCap) continue;
    if (captureAlnumCount(fact) < 2) continue;
    std::string lower = fact;
    for (char& ch : lower)
      ch = (char)std::tolower(static_cast<unsigned char>(ch));
    bool fired = false;
    for (const char* phrase : extractSignalPhrases()) {
      if (lower.find(phrase) != std::string::npos) {
        fired = true;
        break;
      }
    }
    if (!fired) continue;  // no signal — emit nothing ✓
    if (!seen.insert(fact).second) continue;  // exact dedup ✓
    DistilledRecord rec;
    rec.fact = fact;
    rec.confidence = confidence;
    rec.status = extractStatus(lower);
    out.push_back(std::move(rec));
    if (out.size() >= kExtractMaxFacts) return;
  }
}

/// The message event's CONTENT text ✓ — the `message.content` member
/// (string or the text blocks of an array form ✓ — the captureEventText
/// shape ✓, MINUS the reasoning member ✓: the reasoning rides its own
/// tier ✓).
inline std::string extractEventContent(const SessionEvent& ev) {
  rapidjson::Document root;
  if (!parseJsonObject(ev.data, root)) return std::string();
  const rapidjson::Value& msg =
      root.HasMember("message") && root["message"].IsObject() ? root["message"]
                                                              : root;
  if (!msg.IsObject() || !msg.HasMember("content")) return std::string();
  const rapidjson::Value& content = msg["content"];
  std::string text;
  if (content.IsString()) {
    text.assign(content.GetString(), content.GetStringLength());
  } else if (content.IsArray()) {
    for (const auto& block : content.GetArray()) {
      if (!block.IsObject()) continue;
      if (block.HasMember("text") && block["text"].IsString())
        text.append(block["text"].GetString(),
                    block["text"].GetStringLength());
    }
  }
  return text;
}

/// The assistant/message event's top-level `reasoning` member ✓ ("" when
/// absent or not a string ✓).
inline std::string extractEventReasoning(const SessionEvent& ev) {
  rapidjson::Document root;
  if (!parseJsonObject(ev.data, root)) return std::string();
  if (!root.HasMember("reasoning") || !root["reasoning"].IsString())
    return std::string();
  return std::string(root["reasoning"].GetString(),
                     root["reasoning"].GetStringLength());
}

/// One argv array joined with spaces ✓ (false when the member is not an
/// array or any element is not a string ✓ — no guessing ✓; an EMPTY array
/// yields true with an empty out ✓ — the caller decides what an empty
/// argv means ✓).
inline bool extractJoinArgv(const rapidjson::Value& argv, std::string& out) {
  if (!argv.IsArray()) return false;
  out.clear();
  for (const auto& e : argv.GetArray()) {
    if (!e.IsString()) return false;
    if (!out.empty()) out += ' ';
    out.append(e.GetString(), e.GetStringLength());
  }
  return true;
}

/// The shell tool's command line ✓ — the THREE accepted shapes only
/// (bin+args, pipeline, sequence ✓; the tool refuses every other shape ✓).
/// The legacy free-form `command` shape is NOT mined: the shell tool
/// refuses it (no shell ✓), so such a call never ran ✓.
inline bool extractShellCommand(const rapidjson::Value& args,
                                std::string& out) {
  if (!args.IsObject()) return false;
  if (args.HasMember("bin") && args["bin"].IsString()) {
    out.assign(args["bin"].GetString(), args["bin"].GetStringLength());
    if (out.empty()) return false;
    if (args.HasMember("args") && args["args"].IsArray()) {
      std::string rest;
      if (!extractJoinArgv(args["args"], rest)) return false;
      if (!rest.empty()) {
        out += ' ';
        out += rest;
      }
    }
    return true;
  }
  const rapidjson::Value* stages = nullptr;
  std::string sep;
  if (args.HasMember("pipeline")) {
    stages = &args["pipeline"];
    sep = " | ";
  } else if (args.HasMember("sequence")) {
    stages = &args["sequence"];
    sep = " && ";
  } else {
    return false;
  }
  if (!stages->IsArray() || stages->Empty()) return false;
  out.clear();
  for (const auto& stg : stages->GetArray()) {
    std::string line;
    // An empty or malformed stage is refused by the tool ✓ — the event
    // yields nothing ✓.
    if (!extractJoinArgv(stg, line) || line.empty()) return false;
    if (!out.empty()) out += sep;
    out += line;
  }
  return !out.empty();
}

/// A string member of the arguments object, trimmed ✓ ("" when absent or
/// not a string ✓).
inline std::string extractArgString(const rapidjson::Value& args,
                                    const char* key) {
  if (!args.IsObject() || !args.HasMember(key) || !args[key].IsString())
    return std::string();
  return captureTrim(std::string(args[key].GetString(),
                                 args[key].GetStringLength()));
}

/// The STRUCTURED tier ✓ — one record per tool/call whose arguments carry
/// a command/path/pattern ✓. The arguments member is the typed-log's
/// string form (a JSON document ✓ — the parseJsonObject gate ✓); an
/// unparseable payload skips the event ✓ (no guessing ✓).
inline void extractStructuredFacts(const std::vector<SessionEvent>& events,
                                   std::vector<DistilledRecord>& out,
                                   std::unordered_set<std::string>& seen) {
  for (const SessionEvent& ev : events) {
    if (ev.type != "tool/call") continue;  // tool results are NOT a source ✓
    rapidjson::Document root;
    if (!parseJsonObject(ev.data, root)) continue;
    const std::string name = getString(root, "name");
    const std::string argsText = getString(root, "arguments");
    if (name.empty() || argsText.empty()) continue;
    rapidjson::Document args;
    if (!parseJsonObject(argsText, args)) continue;
    std::string fact;
    std::string value;
    if (name == "shell") {
      if (extractShellCommand(args, value) && value.size() <= kExtractFactCharCap)
        fact = "ran the command: " + value;
    } else if (name == "read_file") {
      value = extractArgString(args, "path");
      if (!value.empty() && value.size() <= kExtractFactCharCap)
        fact = "read the file: " + value;
    } else if (name == "write_file") {
      value = extractArgString(args, "path");
      if (!value.empty() && value.size() <= kExtractFactCharCap)
        fact = "wrote the file: " + value;
    } else if (name == "edit_file") {
      value = extractArgString(args, "path");
      if (!value.empty() && value.size() <= kExtractFactCharCap)
        fact = "edited the file: " + value;
    } else if (name == "glob") {
      value = extractArgString(args, "pattern");
      if (!value.empty() && value.size() <= kExtractFactCharCap)
        fact = "searched files matching: " + value;
    } else if (name == "grep") {
      value = extractArgString(args, "pattern");
      if (!value.empty() && value.size() <= kExtractFactCharCap)
        fact = "searched for: " + value;
    } else {
      continue;  // an unmined tool ✓ — no guessing ✓
    }
    if (fact.empty()) continue;
    if (!seen.insert(fact).second) continue;  // dedup by command/path ✓
    DistilledRecord rec;
    rec.fact = fact;
    rec.confidence = kExtractConfidenceStructured;
    rec.status = "open";
    out.push_back(std::move(rec));
    if (out.size() >= kExtractMaxFacts) return;
  }
}

/// THE EXTRACTOR'S ENTRY POINT ✓ — the events in, the records out ✓
/// (structured tier first ✓, then prose ✓, then reasoning ✓ — each in
/// event order ✓; deterministic ✓). Ambiguity emits NOTHING ✓.
inline std::vector<DistilledRecord> extractFacts(
    const std::vector<SessionEvent>& events) {
  std::vector<DistilledRecord> out;
  std::unordered_set<std::string> seen;
  extractStructuredFacts(events, out, seen);
  for (const SessionEvent& ev : events) {
    if (out.size() >= kExtractMaxFacts) break;
    if (ev.type != "user/message" && ev.type != "assistant/message") continue;
    extractSignalFacts(extractEventContent(ev), kExtractConfidenceProse, out,
                       seen);
  }
  for (const SessionEvent& ev : events) {
    if (out.size() >= kExtractMaxFacts) break;
    if (ev.type != "assistant/message") continue;
    extractSignalFacts(extractEventReasoning(ev), kExtractConfidenceReasoning,
                       out, seen);
  }
  return out;
}

}  // namespace nexus

#endif  // NEXUS_MEMORY_EXTRACT_H
