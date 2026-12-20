#ifndef NEXUS_JSON_REPAIR_H
#define NEXUS_JSON_REPAIR_H

/** @file json_repair.h
 *  @brief The control-byte repair seam for tool-call arguments.
 *
 *  THE DEFECT (the 2026-11 backlog item; a RapidJSON-migration
 *  regression ✓ — the previous jsoncpp reader was LENIENT ✓ and accepted
 *  raw control bytes inside string values ✓):
 *
 *  A tool-call argument value may legitimately contain a newline ✓ (the
 *  model writes a multi-line file body ✓). The model emits it ESCAPED ✓
 *  (`\n` ✓) inside `function.arguments` ✓ — but `function.arguments` is
 *  ITSELF a JSON string ✓, so the outer layer DECODES the `\n` ✓ into a
 *  RAW newline byte ✓. The inner re-parse ✓ (the arguments string parsed
 *  as JSON on its own ✓) then sees a raw control byte inside a string
 *  value ✓ — which STRICT JSON forbids ✓ — and RapidJSON rejects it ✓:
 *
 *      Invalid encoding in string. (offset 17)
 *
 *  The tool call is DROPPED ✓ → the engine nudges ✓ → the model re-emits
 *  ✓ → the same shape repeats ✓ → the nudge budget exhausts ✓ → the turn
 *  ABORTS ✓. The model was CORRECT ✓; the transport rejected it ✓.
 *
 *  THE FIX: escape the raw control bytes inside the arguments string ✓
 *  before the inner parse ✓. The bytes become `\n` ✓ / `\t` ✓ /
 *  `\u00XX` ✓ — the exact form the model originally wrote ✓ — so the
 *  inner parse succeeds ✓ and the VALUE the tool receives is the
 *  model's original text ✓ (a real newline ✓, not a literal backslash-n
 *  ✓).
 *
 *  WHY A SEAM AND NOT A LENIENT READER: the project's parse policy is
 *  ONE policy ✓ (`json_util.h` ✓) and the reader is RapidJSON ✓ (the
 *  ONLY JSON library ✓). Loosening the reader's string rules would
 *  accept corrupt emissions EVERYWHERE ✓ — including the corrupted-entry
 *  echo the `nameOrIdIsCorrupted` gate exists to catch ✓ (the live
 *  2026-10-16 64-round self-mirroring loop ✓). The repair is SCOPED to
 *  the tool-call arguments string ✓ — the one place where a raw
 *  control byte is legitimate model output ✓.
 *
 *  WHAT IT DOES NOT REPAIR ✓: genuinely malformed JSON ✓ (a missing
 *  value ✓, a stray brace ✓) is STILL rejected ✓ — the repair only
 *  touches bytes that are illegal inside a string VALUE ✓ and that the
 *  model had every reason to emit ✓.
 */

#include <string>

namespace nexus {

/// Escape the raw control bytes inside `text` so a strict JSON reader
/// accepts it.
///
/// SCOPE: the bytes INSIDE string values only ✓ — a raw control byte
/// between tokens (outside any string) is a STRUCTURAL defect ✓ and is
/// left alone ✓ (the repair must not paper over a malformed document ✓).
///
/// WHAT IT ESCAPES ✓:
///   - `\n` (0x0A) → `\n` ✓
///   - `\r` (0x0D) → `\r` ✓
///   - `\t` (0x09) → `\t` ✓
///   - `\b` (0x08) → `\b` ✓
///   - `\f` (0x0C) → `\f` ✓
///   - every OTHER C0 control byte (0x00-0x1F) → `\u00XX` ✓
///   - DEL (0x7F) is NOT escaped ✓ (JSON permits it in a string ✓)
///
/// The escaping is byte-wise ✓ and does not touch an ALREADY-escaped
/// sequence ✓: the repair runs on the DECODED text ✓ (the outer layer
/// already resolved the model's `\"` ✓ / `\\` ✓ / `\n` ✓), so a literal
/// backslash in the value stays a literal backslash ✓.
inline std::string escapeControlBytesInStrings(const std::string& text) {
  std::string out;
  out.reserve(text.size() + 16);
  bool inString = false;
  bool escaped = false;
  for (const char rawCh : text) {
    const unsigned char c = static_cast<unsigned char>(rawCh);
    if (escaped) {
      // The byte after a backslash: copy it verbatim ✓ (an escaped
      // quote is not a string terminator ✓).
      out += rawCh;
      escaped = false;
      continue;
    }
    if (inString && c == '\\') {
      out += rawCh;
      escaped = true;
      continue;
    }
    if (c == '"') {
      inString = !inString;
      out += rawCh;
      continue;
    }
    if (inString && c < 0x20) {
      switch (c) {
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: {
          // The remaining C0 bytes → \u00XX ✓ (the JSON form ✓).
          static const char* kHex = "0123456789ABCDEF";
          out += "\\u00";
          out += kHex[(c >> 4) & 0x0F];
          out += kHex[c & 0x0F];
          break;
        }
      }
      continue;
    }
    out += rawCh;
  }
  return out;
}

}  // namespace nexus

#endif  // NEXUS_JSON_REPAIR_H
