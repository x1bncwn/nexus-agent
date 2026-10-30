#ifndef NEXUS_ENVELOPE_TEXT_H
#define NEXUS_ENVELOPE_TEXT_H

// The envelope-text contract — header-only pure logic (no curl, no client
// state) following the tool_call_parse.h pattern so
// tests/test_envelope_text.cpp pins it without linking LlamaClient.
//
// Three families:
//
//  1. parseJsonObject — THE typed-parse gate for every structured payload
//     the engine reads (envelopes, chat-completion responses, tool
//     results, model lists). jsoncpp's lenient default parses
//     "21 of 22 passed..." as the INTEGER 21 with the tail silently
//     ignored, and the next isMember() on that non-object root THREW
//     "Json::Value::find ... requires objectValue" (live 2026-10-17,
//     reproduced by MODE=nativemix — any reply beginning with a digit). A
//     JSON OBJECT is part of these payloads' definitions: a scalar or
//     array root parses as FAILURE, never as a value that reaches member
//     access. NO failIfExtra: the model legitimately emits trailing
//     content after its JSON (newline, closing code-fence backtick,
//     prose) — the strict setting rejected VALID tool-call envelopes and
//     the round died as "final-turn" with the calls lost (the live
//     "premature turn end" class, 2026-10-19: len=258 clean envelope,
//     parse=0, two skill calls lost). The isObject() check IS the
//     integer-root guard; failIfExtra was overkill.
//
//  2. looksLikeToolCallEnvelope — the prefix guard: envelope-shaped
//     content (first non-whitespace '{' + a tool-call key) is the model's
//     manual-envelope habit leaking as prose, NEVER a final reply. Native
//     mode routes such content to the manual machinery (salvage → nudge)
//     instead of accepting it as the answer; history hygiene routes it to
//     the marker below instead of persisting the raw shape. Catches the
//     TRUNCATED leak too (len=258 ending mid-token, live 17:42:48) —
//     shape-keyed, not parse-keyed, so truncation cannot dodge it.
//
//  3. sanitizeAssistantProse / extractReadableAssistantText — HISTORY
//     HYGIENE (the self-seeding loop breaker, 2026-10-19): envelope-shaped
//     content must NEVER persist as assistant prose — every leak stored
//     verbatim teaches the next long turn to leak again (the live
//     diagnosis: "history is saturated with it"). extractReadableAssistant
//     Text feeds every persisted assistant row (sync generate(), the
//     async tool-round fold, the final row); failures and raw text still
//     pass through verbatim — we never silently lose a row by failing to
//     parse, but the envelope SHAPE never seeds history again.

#include <json/json.h>

#include <cstddef>
#include <sstream>
#include <string>
#include <utility>

namespace nexus {

/// Typed-parse gate — object-or-failure (see the banner). `out` is reset on
/// entry; on false it is left null, never a scalar/array parse.
inline bool parseJsonObject(const std::string& s, Json::Value& out) {
  out = Json::Value();
  if (s.empty()) return false;
  Json::CharReaderBuilder b;
  std::istringstream is(s);
  std::string errs;
  Json::Value v;
  if (!Json::parseFromStream(b, is, &v, &errs)) return false;
  if (!v.isObject()) return false;
  out = std::move(v);
  return true;
}

/// Prefix guard: true when `s` looks like a manual-envelope tool-call
/// attempt (first non-whitespace byte is '{' and a tool-call key appears
/// anywhere). Complete and truncated leaks both route to salvage/nudge —
/// never to the final-reply branch.
inline bool looksLikeToolCallEnvelope(const std::string& s) {
  const std::size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos || s[b] != '{') return false;
  return s.find("\"tool_calls\"") != std::string::npos ||
         s.find("\"messages\"") != std::string::npos;
}

/// NATIVE-FINAL STRUCTURAL GATE: on the native transport the reply
/// channel is PROSE (prompts/native-output-format.md) — a final reply
/// NEVER OPENS WITH '{'. Any brace-rooted content is a tool-call
/// emission in some dialect, complete or truncated, keys known or not:
/// the full envelope {"messages":...}, the collapsed entry
/// {"id":...,"type":"shell"} (live 2026-10-22 16:18:11), the bare
/// arguments {"bin":...,"args":...,"background":true} (live 2026-10-24),
/// and every brace-rooted shape not yet seen route to the nudge, never
/// to the reply channel. One character class, no key-guessing, no
/// catalog probes, no parsing — truncation cannot dodge it the way it
/// dodged the day's dialect-specific guards. A model that means to
/// hand the user JSON fences it in markdown, per the native contract.
inline bool opensWithBrace(const std::string& s) {
  const std::size_t b = s.find_first_not_of(" \t\r\n");
  return b != std::string::npos && s[b] == '{';
}

/// History hygiene: replace envelope-shaped raw text with a SHORT honest
/// marker; everything else passes through unchanged (error-path strings
/// and degenerate raw-text replies are recorded verbatim — we never
/// silently lose a row). Returns "" only for empty/whitespace-only input.
inline std::string sanitizeAssistantProse(const std::string& raw) {
  if (raw.empty()) return "";
  const std::size_t b = raw.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  // Envelope-shaped: starts with '{' and contains a tool-call key —
  // this is a leak, not a reply. Persist the marker, not the shape.
  if (raw[b] == '{') {
    if (raw.find("\"tool_calls\"") != std::string::npos ||
        raw.find("\"messages\"") != std::string::npos) {
      return "[tool-call envelope leaked as text — see transcript, "
             "not a reply]";
    }
  }
  return raw;
}

/// Extract human-readable text from a response_format envelope so the
/// persisted assistant row stores clean text (joined messages[].message,
/// "\n"-separated), not raw envelope JSON that getHistory would replay as
/// noise. Non-envelope strings pass through the hygiene gate verbatim; a
/// tool-call-only envelope (empty messages) yields EMPTY — never the raw
/// envelope (that is the self-seeding shape) and never a placeholder
/// string (operator ruling 2026-10-24: "we should never get this
/// message" — the old "[tool-call turn — no prose reply]" marker
/// polluted history until the model PARROTED it back as live output).
/// Callers skip painting/recording empty replies.
inline std::string extractReadableAssistantText(const std::string& envelopeStr) {
  if (envelopeStr.empty()) return "";
  Json::Value env;
  if (!parseJsonObject(envelopeStr, env)) {
    // The envelope didn't parse — the raw text might be a truncated
    // leak. History hygiene: NEVER persist envelope-shaped raw text.
    return sanitizeAssistantProse(envelopeStr);
  }
  if (!env.isMember("messages") || !env["messages"].isArray()) {
    // A tool_calls-only object (no messages member) is a tool round —
    // EMPTY, same as the empty-messages case below.
    if (env.isMember("tool_calls") && env["tool_calls"].isArray() &&
        !env["tool_calls"].empty())
      return "";
    return sanitizeAssistantProse(envelopeStr);
  }
  std::string out;
  for (const auto& m : env["messages"]) {
    std::string piece = m.get("message", "").asString();
    // Per-message hygiene: an individual message that is itself
    // envelope-shaped JSON is a nested leak.
    if (!piece.empty()) piece = sanitizeAssistantProse(piece);
    if (!out.empty()) out += "\n";
    out += piece;
  }
  // Tool-call-only round: no prose to show — EMPTY (the marker is dead).
  return out;
}

}  // namespace nexus

#endif  // NEXUS_ENVELOPE_TEXT_H
