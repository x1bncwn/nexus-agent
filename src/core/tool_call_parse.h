#ifndef NEXUS_TOOL_CALL_PARSE_H
#define NEXUS_TOOL_CALL_PARSE_H

// Structural validation for one entry of the LLM's tool_calls[] array.
// Header-only pure logic (no curl / no Qt) following the reconnect_logic.h
// pattern so tests/test_tool_call_parse.cpp can pin the contract without
// linking LlamaClient.
//
// Why this exists: the tool-execution loops in llama_client.cpp used to do
// tc.get("name", "").asString() directly. A malformed entry — name missing,
// or a non-string field where a string is expected (a rogue/partially-
// compliant endpoint can emit anything) — threw Json::Exception inside the
// inference path and could take down the whole request; an unparseable
// "arguments" string silently executed the tool with null args. This gate
// rejects such entries with a reason string that is fed back to the model
// in the tool-results message so it can correct itself next iteration.

#include <json/json.h>

#include <regex>
#include <sstream>
#include <string>

namespace nexus {

struct ParsedToolCall {
  std::string name;
  std::string id;
  Json::Value args;  // always a JSON object on success (empty when omitted)
};

/// True when `s` contains characters a well-formed model emission can
/// never carry in a tool NAME or call ID: C0/C1 control bytes (jsoncpp's
/// lenient reader accepts RAW newlines inside string values — a corrupt
/// emission smuggles multi-line fragments through as "valid" strings) or
/// JSON-structural bytes (the corrupted-entry echo). Live evidence
/// (2026-10-16, session body 1.5MB): the poisoned id
///   call_pane_ls","name":"shell"}]}\n\njson}]}"\nid2bad:
/// parsed cleanly, DISPATCHED as a real call, and our tool-results
/// message then quoted the garbage back to the model — a 64-round
/// self-mirroring loop to the iteration cap. Legit shapes never trip
/// this: tools.json names, mcp__server__tool virtuals, and provider ids
/// (call_1, call_pane_ls) are [A-Za-z0-9_.:-] only.
inline bool nameOrIdIsCorrupted(const std::string& s) {
  for (const unsigned char c : s) {
    if (c < 0x20 || c == 0x7f) return true;
    switch (c) {
      case '"': case '\\': case '{': case '}': case '[': case ']':
        return true;
      default:
        break;
    }
  }
  return false;
}

// Parse + structurally validate one tool_calls[] entry. Returns true with
// `out` filled on success; returns false with `err` describing the first
// violation otherwise.
//
// Accepted shapes:
//   - object with non-empty string "name"; optional string "id";
//   - optional "arguments" as EITHER a JSON-encoded string (the strict
//     envelope contract: {"id":"call_1","name":"<tool>","arguments":"{...}"})
//     or an inline JSON object (native OpenAI-style tool_calls carry the
//     arguments object directly — tolerate both rather than reject).
inline bool parseToolCallEntry(const Json::Value& tc, ParsedToolCall& out,
                               std::string& err) {
  if (!tc.isObject()) {
    err = "tool call entry is not an object";
    return false;
  }
  if (!tc.isMember("name") || !tc["name"].isString() ||
      tc["name"].asString().empty()) {
    err = "missing/empty/non-string 'name'";
    return false;
  }
  if (tc.isMember("id") && !tc["id"].isNull() && !tc["id"].isString()) {
    err = "'id' must be a string";
    return false;
  }
  // Corrupted-emission gate (see nameOrIdIsCorrupted): a name/id carrying
  // structural or control bytes is a mangled entry, never a real call —
  // dispatching it poisons the tool-results echo and the model mirrors
  // the garbage every round after (the live 64-round loop). One clean
  // rejection lets the model re-emit instead.
  if (nameOrIdIsCorrupted(tc["name"].asString())) {
    err = "'name' contains JSON-structural or control characters "
          "(corrupted emission — re-emit the whole tool_calls entry)";
    return false;
  }
  if (tc.isMember("id") && tc["id"].isString() &&
      nameOrIdIsCorrupted(tc["id"].asString())) {
    err = "'id' contains JSON-structural or control characters "
          "(corrupted emission — re-emit the whole tool_calls entry)";
    return false;
  }

  out.args = Json::Value(Json::objectValue);
  if (tc.isMember("arguments") && !tc["arguments"].isNull()) {
    const Json::Value& a = tc["arguments"];
    if (a.isString()) {
      const std::string s = a.asString();
      if (!s.empty()) {
        Json::CharReaderBuilder builder;
        std::istringstream iss(s);
        std::string errs;
        if (!Json::parseFromStream(builder, iss, &out.args, &errs)) {
          err = "'arguments' is not valid JSON: " + errs;
          return false;
        }
        if (!out.args.isObject()) {
          err = "'arguments' must decode to a JSON object";
          return false;
        }
      }
    } else if (a.isObject()) {
      out.args = a;
    } else {
      err = "'arguments' must be a JSON-encoded string or an object";
      return false;
    }
  }

  out.name = tc["name"].asString();
  out.id = (tc.isMember("id") && tc["id"].isString()) ? tc["id"].asString()
                                                      : std::string();
  return true;
}

// Repair the common malformed tool-call emission: `arguments` shipped as a
// JSON *string* whose inner quotes were NOT escaped, e.g.
//
//   {"messages":[],"tool_calls":[{"id":"call_1","name":"get_current_time",
//    "arguments":"{"timezone": "America/New_York"}"}]}
//
// The unescaped inner quotes make the WHOLE envelope unparseable, so the
// model's otherwise-correct tool call falls into the prose/nudge path and is
// discarded after retries (observed live on stealth/ox-alpha via OpenRouter,
// 2026-08-22). Rewrites each occurrence into an INLINE JSON object:
//
//   "arguments": {"timezone": "America/New_York"}
//
// which both the repaired envelope and parseToolCallEntry accept (inline
// objects are tolerated there alongside JSON-encoded strings).
//
// Returns true when at least one repair was applied AND the result now
// parses as JSON (out = repaired text). Returns false without touching out
// when raw parses as-is or contains no repairable pattern — callers only
// invoke this on a failed parse, but we re-verify so a half-repair never
// replaces the original.
//
// Caveat: the non-greedy match ends each object at the first `"}` sequence,
// so an argument string containing a literal `}"` inside would truncate the
// repair. Acceptable for the tool-argument shapes this bot ships (flat key/
// value maps); a full JSON repair engine is out of scope. Only applied when
// the original text does NOT parse, so well-formed output is never touched.
inline bool repairUnescapedArguments(const std::string& raw, std::string& out) {
  static const std::regex re("\"arguments\"\\s*:\\s*\"(\\{.*?\\})\\s*\"",
                             std::regex::optimize);

  // Fast path: nothing to do if it already parses or has no candidate.
  {
    Json::Value probe;
    std::istringstream probeStream(raw);
    std::string probeErrs;
    if (Json::parseFromStream(Json::CharReaderBuilder(), probeStream, &probe,
                              &probeErrs)) {
      return false;
    }
  }

  std::string rebuilt;
  bool repaired = false;
  auto begin =
      std::regex_iterator<std::string::const_iterator>(raw.begin(), raw.end(), re);
  auto end = decltype(begin)();
  std::string::size_type lastPos = 0;
  for (auto it = begin; it != end; ++it) {
    const auto& m = *it;
    rebuilt.append(raw, lastPos, static_cast<size_t>(m.position()) - lastPos);
    rebuilt += "\"arguments\":";
    rebuilt += m.str(1);  // the inner {...}, now unquoted => inline object
    lastPos = static_cast<size_t>(m.position() + m.length());
    repaired = true;
  }
  if (!repaired) return false;
  rebuilt.append(raw, lastPos, raw.size() - lastPos);

  Json::Value probe;
  std::istringstream probeStream(rebuilt);
  std::string probeErrs;
  if (!Json::parseFromStream(Json::CharReaderBuilder(), probeStream, &probe,
                             &probeErrs)) {
    return false;  // repair didn't yield valid JSON — keep the original
  }
  out = rebuilt;
  return true;
}

}  // namespace nexus

#endif  // NEXUS_TOOL_CALL_PARSE_H
