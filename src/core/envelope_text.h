#ifndef NEXUS_ENVELOPE_TEXT_H
#define NEXUS_ENVELOPE_TEXT_H

/** @file envelope_text.h
 * The NATIVE-carrier prose gate — header-only pure logic (no curl, no
 * client state) so tests/test_envelope_text.cpp pins it without linking
 * LlamaClient.
 *
 * WHAT DIED (2026-12-04, one transport shape): looksLikeToolCallEnvelope,
 * sanitizeAssistantProse and extractReadableAssistantText. Replies are
 * TYPED now (assistant_reply.h) — the reply's prose is a std::string the
 * engine already owns, so there is no envelope JSON left to sanitize and
 * no envelope-shaped string that could persist as assistant prose. The
 * typed-parse gate itself lives in core/json_util.h (parseJsonObject).
 *
 * WHAT SURVIVES: opensWithBrace, and it is NATIVE-ONLY. On the native
 * carrier the reply channel is prose, so a brace-rooted reply is a leaked
 * tool call. On the schema carrier the reply MUST open with '{' — the
 * gate is never applied there.
 */

#include "core/json_util.h"

#include <cstddef>
#include <string>

namespace nexus {

/// NATIVE-FINAL STRUCTURAL GATE: on the native transport the reply
/// channel is PROSE (prompts/native-output-format.md) — a final reply
/// NEVER OPENS WITH '{'. Any brace-rooted content is a tool-call
/// emission in some dialect, complete or truncated, keys known or not:
/// the collapsed entry {"id":...,"type":"shell"} (live 2026-10-22), the
/// bare arguments {"bin":...,"args":...,"background":true} (live
/// 2026-10-24), and every brace-rooted shape not yet seen route to the
/// nudge, never to the reply channel. One character class, no
/// key-guessing, no catalog probes, no parsing — truncation cannot dodge
/// it the way it dodged the day's dialect-specific guards. A model that
/// means to hand the user JSON fences it in markdown, per the native
/// contract. NEVER applied on the schema carrier (whose reply is JSON).
inline bool opensWithBrace(const std::string& s) {
  const std::size_t b = s.find_first_not_of(" \t\r\n");
  return b != std::string::npos && s[b] == '{';
}

}  // namespace nexus

#endif  // NEXUS_ENVELOPE_TEXT_H
