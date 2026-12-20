#ifndef NEXUS_TUI_LIVE_REPLY_TEXT_H
#define NEXUS_TUI_LIVE_REPLY_TEXT_H

/** @file live_reply_text.h
 *  @brief The live reply row's text, extracted from the accumulating stream.
 *
 *  ONE shape, TWO carriers (2026-12-04, the transport unification):
 *
 *   - the NATIVE carrier: the server structures the reply, so the content
 *     deltas ARE the prose. The accumulation IS the reply text.
 *   - the SCHEMA carrier: the model writes the native assistant message, so
 *     the content deltas are that message's JSON. The reply text is the
 *     `content` member's VALUE (escape-aware) — never the JSON.
 *
 *  THE ONE-CHARACTER RULE (the same rule the engine uses): a stream that
 *  OPENS WITH '{' is JSON, not prose. A brace-rooted stream that does not
 *  match the assistant-message shape yields "" — a leaked tool call must
 *  never paint as the user's answer (the live leak: the model wrote its
 *  tool call as text and the row showed the JSON).
 *
 *  Pure (header-only, no state) so it is unit-testable: the live row is
 *  painted on EVERY delta, so its extraction must be cheap and total.
 */

#include <cstddef>
#include <string>

namespace nexus {
namespace tui {

/// The reply text the live row paints for the accumulated stream `content`.
///
/// Returns the prose for a prose stream, the `content` member's value for
/// an assistant-message stream, and "" for anything that is neither (an
/// empty stream, a truncated JSON string, a leaked tool call).
inline std::string liveReplyText(const std::string& content) {
  // The leading whitespace is not part of the reply.
  std::size_t i = 0;
  while (i < content.size() && (content[i] == ' ' || content[i] == '\n' ||
                                content[i] == '\t' || content[i] == '\r')) {
    ++i;
  }
  if (i >= content.size()) return std::string();
  // NOT JSON -> the native carrier's prose.
  if (content[i] != '{') return content;

  // THE SCHEMA CARRIER: {"content": "<prose>", "tool_calls": [...]}.
  // The schema fixes the member order (content first — schemas/default.json),
  // and the model follows it; the scan tolerates the whitespace variants.
  ++i;  // the '{'
  while (i < content.size() && (content[i] == ' ' || content[i] == '\n' ||
                                content[i] == '\t' || content[i] == '\r')) {
    ++i;
  }
  static const char kKey[] = "\"content\"";
  const std::size_t keyLen = sizeof(kKey) - 1;
  if (content.compare(i, keyLen, kKey) != 0) return std::string();
  i += keyLen;
  while (i < content.size() && (content[i] == ' ' || content[i] == '\n' ||
                                content[i] == '\t' || content[i] == '\r')) {
    ++i;
  }
  if (i >= content.size() || content[i] != ':') return std::string();
  ++i;
  while (i < content.size() && (content[i] == ' ' || content[i] == '\n' ||
                                content[i] == '\t' || content[i] == '\r')) {
    ++i;
  }
  if (i >= content.size() || content[i] != '"') return std::string();
  ++i;  // the opening quote of the value

  // THE ESCAPE-AWARE SCAN: only the bytes of the string VALUE — the JSON
  // scaffolding after it is structurally excluded by stopping at the
  // unescaped closing quote (a truncated stream yields nothing).
  std::string out;
  out.reserve(content.size());
  bool esc = false;
  bool terminated = false;
  for (; i < content.size(); ++i) {
    const char c = content[i];
    if (esc) {
      switch (c) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'u':
          // \uXXXX: the ASCII char only when printable-ASCII; the full text
          // is rendered when the final reply parses anyway.
          if (i + 4 < content.size()) {
            unsigned hv = 0;
            bool ok = true;
            for (int j = 1; j <= 4; ++j) {
              const char h = content[i + j];
              hv <<= 4;
              if (h >= '0' && h <= '9') hv |= static_cast<unsigned>(h - '0');
              else if (h >= 'a' && h <= 'f') hv |= static_cast<unsigned>(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') hv |= static_cast<unsigned>(h - 'A' + 10);
              else ok = false;
            }
            if (ok) {
              out += (hv < 0x80 ? static_cast<char>(hv) : '?');
              i += 4;
            }
          }
          break;
        default: out += c; break;  // \" \\ \/ etc.
      }
      esc = false;
    } else if (c == '\\') {
      esc = true;
    } else if (c == '"') {
      // The unescaped closing quote: nothing past it can be prose.
      terminated = true;
      break;
    } else {
      out += c;
    }
  }
  return terminated ? out : std::string();
}

}  // namespace tui
}  // namespace nexus

#endif  // NEXUS_TUI_LIVE_REPLY_TEXT_H
