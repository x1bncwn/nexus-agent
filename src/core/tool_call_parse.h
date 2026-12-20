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
// compliant endpoint can emit anything) — threw inside the inference path
// and could take down the whole request; an unparseable "arguments" string
// silently executed the tool with null args. This gate rejects such entries
// with a reason string that is fed back to the model in the tool-results
// message so it can correct itself next iteration.

#include "core/json_repair.h"
#include "core/json_util.h"

#include <regex>
#include <string>

namespace nexus {

struct ParsedToolCall {
  std::string name;
  std::string id;
  rapidjson::Document args;  // always a JSON object on success (empty when
                             // omitted). Move-only: Document owns its
                             // allocator and forbids copying.
};

/// True when `s` contains characters a well-formed model emission can
/// never carry in a tool NAME or call ID: C0/C1 control bytes (the lenient
/// reader accepts RAW newlines inside string values — a corrupt emission
/// smuggles multi-line fragments through as "valid" strings) or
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
inline bool parseToolCallEntry(const rapidjson::Value& tc, ParsedToolCall& out,
                               std::string& err) {
  if (!tc.IsObject()) {
    err = "tool call entry is not an object";
    return false;
  }
  if (!tc.HasMember("name") || !tc["name"].IsString() ||
      tc["name"].GetStringLength() == 0) {
    err = "missing/empty/non-string 'name'";
    return false;
  }
  if (tc.HasMember("id") && !tc["id"].IsNull() && !tc["id"].IsString()) {
    err = "'id' must be a string";
    return false;
  }
  const std::string rawName(tc["name"].GetString(),
                            tc["name"].GetStringLength());
  // Corrupted-emission gate (see nameOrIdIsCorrupted): a name/id carrying
  // structural or control bytes is a mangled entry, never a real call —
  // dispatching it poisons the tool-results echo and the model mirrors
  // the garbage every round after (the live 64-round loop). One clean
  // rejection lets the model re-emit instead.
  if (nameOrIdIsCorrupted(rawName)) {
    err = "'name' contains JSON-structural or control characters "
          "(corrupted emission — re-emit the whole tool_calls entry)";
    return false;
  }
  if (tc.HasMember("id") && tc["id"].IsString()) {
    const std::string rawId(tc["id"].GetString(), tc["id"].GetStringLength());
    if (nameOrIdIsCorrupted(rawId)) {
      err = "'id' contains JSON-structural or control characters "
            "(corrupted emission — re-emit the whole tool_calls entry)";
      return false;
    }
  }

  out.args.SetObject();
  if (tc.HasMember("arguments") && !tc["arguments"].IsNull()) {
    const rapidjson::Value& a = tc["arguments"];
    if (a.IsString()) {
      const std::string s(a.GetString(), a.GetStringLength());
      if (!s.empty()) {
        // THE CONTROL-BYTE REPAIR ✓ (json_repair.h ✓): the arguments
        // string is a DOUBLE-encoded payload ✓ — the outer layer decoded
        // the model's `\n` ✓ into a RAW newline ✓, and strict JSON
        // forbids a raw control byte inside a string value ✓. The
        // repair re-escapes those bytes ✓ so the inner parse succeeds ✓
        // and the tool receives the model's ORIGINAL text ✓ (a real
        // newline ✓ — not a literal backslash-n ✓).
        //
        // A GENUINELY malformed payload ✓ (a missing value ✓, a stray
        // brace ✓) is STILL rejected ✓ — the repair only touches bytes
        // that are illegal inside a string VALUE ✓.
        const std::string repaired = escapeControlBytesInStrings(s);
        std::string parseErr;
        if (!parseJson(repaired, out.args, &parseErr)) {
          err = "'arguments' is not valid JSON: " + parseErr;
          return false;
        }
        if (!out.args.IsObject()) {
          err = "'arguments' must decode to a JSON object";
          return false;
        }
      }
    } else if (a.IsObject()) {
      out.args.CopyFrom(a, out.args.GetAllocator());
    } else {
      err = "'arguments' must be a JSON-encoded string or an object";
      return false;
    }
  }

  out.name = rawName;
  out.id = (tc.HasMember("id") && tc["id"].IsString())
               ? std::string(tc["id"].GetString(), tc["id"].GetStringLength())
               : std::string();
  return true;
}

// Repair the common malformed tool-call emission: `arguments` shipped as a
// JSON *string* whose inner quotes were NOT escaped, e.g.
//
//   {"content":"","tool_calls":[{"id":"call_1","type":"function",
//    "function":{"name":"shell","arguments":"{"cmd":"ls"}"}}]}
//
// The unescaped inner quotes make the WHOLE reply unparseable, so the
// model's otherwise-correct tool call falls into the prose/nudge path and is
// discarded after retries (observed live on stealth/ox-alpha via OpenRouter,
// 2026-08-22). Rewrites each occurrence into an INLINE JSON object:
//
//   "function":{"name":"shell","arguments":{"cmd":"ls"}}
//
// which both the repaired reply and the native entry gate accept (inline
// objects are tolerated there alongside JSON-encoded strings).
//
// THE TARGET (2026-12-04, one transport shape): the `arguments` key lives
// inside the entry's NESTED `function` object — the wire shape is nested,
// full stop. The regex therefore requires the `"function":{` context, so a
// stray flat `"arguments"` key elsewhere in the text is never rewritten.
// (The old private envelope's flat `arguments` is dead: the flat entry
// cannot parse any more, so repairing it would be pointless.)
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
  // group 1: the `"function":{… "arguments":` prefix; group 2: the inner
  // object (still quoted in the source — the rebuild drops the quotes).
  static const std::regex re(
      R"RX(("function"\s*:\s*\{[^{}]*?"arguments"\s*:\s*)"(\{.*?\})\s*")RX",
      std::regex::optimize);

  // Fast path: nothing to do if it already parses or has no candidate.
  {
    rapidjson::Document probe;
    if (parseJson(raw, probe)) return false;
  }

  std::string rebuilt;
  bool repaired = false;
  auto begin =
      std::regex_iterator<std::string::const_iterator>(raw.begin(), raw.end(), re);
  auto end = decltype(begin)();
  std::string::size_type lastPos = 0;
  for (auto it = begin; it != end; ++it) {
    const auto& m = *it;
    rebuilt.append(raw, lastPos, static_cast<size_t>(m.position(1)) - lastPos);
    rebuilt += m.str(1);  // `"function":{… "arguments":`
    rebuilt += m.str(2);  // the inner {...}, now unquoted => inline object
    lastPos = static_cast<size_t>(m.position() + m.length());
    repaired = true;
  }
  if (!repaired) return false;
  rebuilt.append(raw, lastPos, raw.size() - lastPos);

  rapidjson::Document probe;
  if (!parseJson(rebuilt, probe)) {
    return false;  // repair didn't yield valid JSON — keep the original
  }
  out = rebuilt;
  return true;
}

}  // namespace nexus

#endif  // NEXUS_TOOL_CALL_PARSE_H
