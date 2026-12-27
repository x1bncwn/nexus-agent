#ifndef NEXUS_TOOL_OUTPUT_H
#define NEXUS_TOOL_OUTPUT_H

/** @file tool_output.h
 *  @brief The tool output's bound for the MODEL: the inline copy is
 *         capped ✓ AND text-only ✓ — the LOG keeps the full output ✓.
 *
 *  opencode parity (`packages/core/src/tool-output.ts:13-14,95-104`):
 *  the tool's output is bounded for the model ✓ (the full bytes live in
 *  a retained file ✓, named in-band ✓).
 *
 *  The cap is 16 KiB / 1000 lines ✓ — NOT opencode's 50 KiB ✓, because
 *  the measurement (2026-11-14) says otherwise ✓: the live sessions'
 *  tool results were 296.6 KiB over 76 results (max 25.2 KiB ✓) and
 *  113.8 KiB over 32 (max 39.2 KiB ✓) — a 50 KiB cap would have saved
 *  NOTHING ✓; 16 KiB saves 5-20% of the tool-result volume ✓ (the tool
 *  results are roughly half of the shipped context ✓). The job registry's
 *  settled retain is the same 16 KiB ✓ — one number for "what the model
 *  may hold" ✓.
 *
 *  THE BINARY GUARD (2026-12-11): the model's copy is TEXT-ONLY ✓.
 *  A `shell` call that ran a binary printed the ELF header into its
 *  stderr ✓; those bytes rode the context forever ✓ and NVIDIA's
 *  content screening rejected every request with HTTP 422 ("input
 *  rejected by content safety screening" ✓). The CONTENT decides ✓ —
 *  no name/extension lists ✓ (the operator's rule ✓) — and the LOG
 *  keeps every byte ✓ (the record stays complete ✓).
 *
 *  THE VERDICT (2026-12-12, the decoded-tree walk ✓): the guard judges
 *  the DECODED value ✓ — the value the PROVIDER decodes ✓ — because the
 *  writer ESCAPES the control bytes ✓ (the raw text looks clean ✓ while
 *  the decoded value holds them ✓). Every string member is judged ✓
 *  (objects ✓, arrays ✓, nested values ✓) and only the offending member
 *  is replaced ✓ — the envelope stays valid JSON ✓ and its metadata
 *  survives ✓ (the exit code ✓).
 *
 *  TWO DELIBERATE TRADE-OFFS (the guard's thresholds ✓ — the review's
 *  I4 asked for them to be written down ✓):
 *   - "≥ 4 control bytes" is the binary threshold ✓: a text output has
 *     none ✓, a binary one has many ✓. THREE control bytes in an
 *     otherwise textual field ride through ✓ (a stray ESC ✓, a form
 *     feed ✓) — the trade-off is a rare miss in exchange for never
 *     rewriting a legitimate text field ✓ (the old whitelist's fields
 *     are ordinary text ✓ and must not be rewritten ✓).
 *   - the U+FFFD replacement char is binary ✓: the decode already lost
 *     those bytes ✓, so the field is NOT text anymore ✓ — the marker
 *     tells the model the output was omitted ✓ rather than shipping a
 *     silently mangled string ✓.
 *
 *  WHERE IT HAPPENS: in the PROJECTION ✓ (the surface the model sees ✓)
 *  and in the LIVE TOOL ROUND ✓ (the same helper ✓ — one gate ✓, no
 *  drift ✓) — never at the write ✓ (the log is the record ✓ and must
 *  stay complete ✓).
 */

#include "core/json_util.h"

#include <cstddef>
#include <string>

namespace nexus {

/// The model's inline bounds for one tool result ✓.
struct ToolOutputLimits {
  std::size_t maxBytes = 16 * 1024;  // 16 KiB ✓ (the measured cap ✓)
  int maxLines = 1000;               // the line cap ✓
};

namespace tool_output_detail {

/// The marker that names the cut ✓ — the model is told that the text is
/// incomplete ✓ (never silently dropped ✓).
inline std::string truncationMarker(std::size_t shown,
                                    std::size_t total) {
  return "\n[output truncated: " + std::to_string(shown) + " of " +
         std::to_string(total) + " bytes shown]";
}

/// The first `n` lines of the text ✓ (the head ✓).
inline std::string firstLines(const std::string& text, int n) {
  if (n <= 0) return std::string();
  int lines = 1;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '\n') continue;
    if (++lines > n) return text.substr(0, i);
  }
  return text;
}

/// The last `n` lines of the text ✓ (the tail ✓).
inline std::string lastLines(const std::string& text, int n) {
  if (n <= 0) return std::string();
  int lines = 1;
  std::size_t start = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '\n') continue;
    ++lines;
    if (lines > n) {
      start = i + 1;
      lines = 1;  // recount from the new start ✓
    }
  }
  return text.substr(start);
}

/// The text cut to the budget ✓ — THE HEAD AND THE TAIL SURVIVE ✓.
///
/// Why both: the head is the file's beginning ✓ (a file read ✓) and the
/// tail carries the shell's ERRORS and its in-band SPILL MARKER ✓ (the
/// "full output: <path>" line is at the END ✓ — cutting the head alone
/// would drop the recovery path ✓).
inline std::string cutText(const std::string& text, std::size_t maxBytes,
                            int maxLines) {
  const std::size_t budget = maxBytes ? maxBytes : text.size();
  std::size_t headBytes = budget * 3 / 5;
  std::size_t tailBytes = budget - headBytes;

  // The head: cut back to a line boundary ✓ (a half-line is noise ✓).
  std::size_t headEnd = std::min(headBytes, text.size());
  if (headEnd < text.size()) {
    const std::size_t nl = text.rfind('\n', headEnd);
    if (nl != std::string::npos) headEnd = nl;
  }
  // The tail: advance to a line boundary ✓.
  std::size_t tailStart = text.size() > tailBytes ? text.size() - tailBytes : 0;
  if (tailStart > 0) {
    const std::size_t nl = text.find('\n', tailStart);
    if (nl != std::string::npos) tailStart = nl + 1;
  }
  // THE UTF-8 BOUNDARY ✓ (the 2026-12-12 review's MAJOR ✓): a single-line
  // result has NO newline near an offset ✓, so the raw byte offset decides
  // ✓ — and a multi-byte glyph straddling it is SPLIT ✓. The split half is
  // invalid UTF-8 ✓: the plain path ships it (the 422 class ✓) and the
  // object path trips the last-resort net (the whole envelope collapses ✓).
  // Walk each cut to a character boundary ✓ — the callers hand this helper
  // text that already passed the binary verdict ✓, so a glyph is at most 4
  // bytes and ≤3 steps reach a lead byte ✓ (a bounded walk, exactly like
  // the job registry's tail trim ✓).
  if (headEnd < text.size()) {
    int steps = 0;
    while (headEnd > 0 && steps < 3 &&
           (static_cast<unsigned char>(text[headEnd]) & 0xC0) == 0x80) {
      --headEnd;
      ++steps;
    }
  }
  {
    int steps = 0;
    while (tailStart < text.size() && steps < 3 &&
           (static_cast<unsigned char>(text[tailStart]) & 0xC0) == 0x80) {
      ++tailStart;
      ++steps;
    }
  }
  std::string head = text.substr(0, headEnd);
  std::string tail = text.substr(tailStart);

  // The LINE cap ✓ (half for the head, half for the tail ✓).
  if (maxLines > 0) {
    const int headLines = maxLines / 2;
    head = firstLines(head, headLines);
    tail = lastLines(tail, maxLines - headLines);
  }

  const std::size_t cut = text.size() > head.size() + tail.size()
                              ? text.size() - head.size() - tail.size()
                              : 0;
  return head + "\n…[" + std::to_string(cut) + " bytes cut]…\n" + tail;
}

/// Is the text over the caps ✓?
inline bool overLimits(const std::string& text, std::size_t maxBytes,
                       int maxLines) {
  if (maxBytes > 0 && text.size() > maxBytes) return true;
  if (maxLines > 0) {
    int lines = 1;
    for (char c : text)
      if (c == '\n' && ++lines > maxLines) return true;
  }
  return false;
}

/// Is the text well-formed UTF-8 ✓? The strict decoder's rule ✓: no
/// overlong forms ✓, no surrogates ✓, nothing above U+10FFFF ✓.
///
/// Why it matters: the wire body is JSON ✓ and JSON's text is UTF-8 ✓ —
/// a raw 0xb7 is not text a provider can decode ✓ (it rejected the
/// request ✓ — the 422 of 2026-12-11 ✓).
inline bool isValidUtf8(const std::string& text) {
  const unsigned char* p =
      reinterpret_cast<const unsigned char*>(text.data());
  const unsigned char* const end = p + text.size();
  while (p < end) {
    const unsigned char c = *p;
    if (c < 0x80) {
      ++p;
      continue;
    }
    int extra = 0;
    unsigned int cp = 0;
    if ((c & 0xE0) == 0xC0) {
      extra = 1;
      cp = c & 0x1Fu;
    } else if ((c & 0xF0) == 0xE0) {
      extra = 2;
      cp = c & 0x0Fu;
    } else if ((c & 0xF8) == 0xF0) {
      extra = 3;
      cp = c & 0x07u;
    } else {
      return false;  // a stray continuation byte or a 5/6-byte form ✓
    }
    if (static_cast<std::size_t>(end - p) <
        static_cast<std::size_t>(extra) + 1)
      return false;
    for (int i = 1; i <= extra; ++i) {
      const unsigned char cc = p[i];
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3Fu);
    }
    if (extra == 1 && cp < 0x80) return false;       // overlong ✓
    if (extra == 2 && cp < 0x800) return false;      // overlong ✓
    if (extra == 3 && cp < 0x10000) return false;    // overlong ✓
    if (cp >= 0xD800 && cp <= 0xDFFF) return false;  // surrogate ✓
    if (cp > 0x10FFFF) return false;                 // out of range ✓
    p += extra + 1;
  }
  return true;
}

/// The text's control-byte count ✓ — the C0 controls ✓ (tab ✓, newline ✓,
/// CR ✓ and ESC ✓ are exempt ✓ — the ANSI color codes ✓ are text ✓) plus
/// DEL ✓.
inline int controlByteCount(const std::string& text) {
  int count = 0;
  for (char ch : text) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == '\t' || c == '\n' || c == '\r' || c == 0x1b) continue;
    if (c < 0x20 || c == 0x7f) ++count;
  }
  return count;
}

/// The marker that names the omission ✓ — the model is told the output
/// was not text ✓ (never silently dropped ✓).
inline std::string binaryMarker(std::size_t bytes) {
  return "[binary output omitted: " + std::to_string(bytes) + " bytes]";
}

/// The text's binary verdict ✓ — the CONTENT decides ✓ (no name/extension
/// lists ✓ — the operator's rule ✓).
///
/// Four signals ✓:
///   1. a NUL byte ✓ — the C-string terminator's twin ✓;
///   2. the U+FFFD replacement char ✓ — the decode's "I could not read
///      this" ✓ (the bytes are already lost ✓);
///   3. an invalid UTF-8 sequence ✓ — the bytes cannot travel as JSON
///      text ✓ (the provider's decoder rejects them ✓);
///   4. four or more control bytes ✓ — the binary's control-byte density
///      ✓ (a text output has none ✓).
inline bool looksBinary(const std::string& text) {
  if (text.empty()) return false;
  if (text.find('\0') != std::string::npos) return true;
  if (text.find("\xef\xbf\xbd") != std::string::npos) return true;  // U+FFFD
  if (!isValidUtf8(text)) return true;
  return controlByteCount(text) >= 4;
}

}  // namespace tool_output_detail

/// The RECURSIVE WALK over the DECODED tree ✓ — every string member ✓
/// (objects ✓, arrays ✓ and every nested value ✓) is judged on its
/// DECODED value ✓ and bounded IN PLACE ✓:
///   - a BINARY value (the CONTENT decides ✓) is replaced by the honest
///     marker ✓ — the raw bytes never reach the provider ✓ (the 422 of
///     2026-12-11 ✓);
///   - an OVER-CAP value is cut ✓ (the head + the tail + the marker ✓).
///
/// WHY THE WALK (the 2026-12-12 review's I1 + I2 ✓): the writer ESCAPES
/// the control bytes ✓ — so the raw JSON text looks clean ✓ while the
/// DECODED value holds them ✓. Judging the raw text therefore missed every
/// member outside a field-name whitelist ✓ (the escape hole ✓). The walk
/// judges the value the PROVIDER decodes ✓ — and it replaces only the
/// offending member ✓, so the envelope stays valid JSON ✓ and its metadata
/// survives ✓ (the exit code ✓ — the whole-envelope collapse is gone ✓).
///
/// NO FIELD-NAME LIST ✓: the walk covers every member ✓ (the operator's
/// rule ✓ — and this file's own "the content decides" ✓). The old
/// whitelist (`stdout, stderr, output, content, text`) is GONE ✓.
///
/// Returns true when anything was changed ✓ (the caller re-serializes only
/// then ✓ — an untouched result rides byte-identical ✓).
inline bool boundStringMembers(rapidjson::Value& node,
                               rapidjson::Document::AllocatorType& alloc,
                               const ToolOutputLimits& limits) {
  using namespace tool_output_detail;
  if (node.IsObject()) {
    bool changed = false;
    for (auto it = node.MemberBegin(); it != node.MemberEnd(); ++it) {
      if (boundStringMembers(it->value, alloc, limits)) changed = true;
    }
    return changed;
  }
  if (node.IsArray()) {
    bool changed = false;
    for (auto it = node.Begin(); it != node.End(); ++it) {
      if (boundStringMembers(*it, alloc, limits)) changed = true;
    }
    return changed;
  }
  if (!node.IsString()) return false;

  const std::string value(node.GetString(), node.GetStringLength());
  // THE BINARY GUARD ✓ — the verdict is on the DECODED value ✓.
  if (looksBinary(value)) {
    const std::string marker = binaryMarker(value.size());
    node.SetString(marker.c_str(),
                   static_cast<rapidjson::SizeType>(marker.size()), alloc);
    return true;
  }
  // THE CAP ✓ (0 = unlimited ✓ — the binary-only walk ✓).
  if (!overLimits(value, limits.maxBytes, limits.maxLines)) return false;
  const std::string cut = cutText(value, limits.maxBytes, limits.maxLines);
  const std::string replaced = cut + truncationMarker(cut.size(), value.size());
  node.SetString(replaced.c_str(),
                 static_cast<rapidjson::SizeType>(replaced.size()), alloc);
  return true;
}

/// The BINARY-ONLY walk ✓ — every string member is judged on its decoded
/// value ✓ and the offending one is replaced IN PLACE ✓ with the honest
/// marker ✓. The structure and the metadata survive ✓.
///
/// Returns true when anything was replaced ✓.
inline bool neutralizeBinaryMembers(rapidjson::Value& node,
                                    rapidjson::Document::AllocatorType& alloc) {
  ToolOutputLimits unlimited;  // 0 = no cap ✓ (the binary verdict only ✓)
  unlimited.maxBytes = 0;
  unlimited.maxLines = 0;
  return boundStringMembers(node, alloc, unlimited);
}

/// THE TEXT-ONLY GATE for a loose text tail ✓ (the background job's
/// settle notice ✓): the text when it IS text ✓, the honest marker when it
/// is BINARY ✓ — the raw bytes never reach the provider ✓ (the 422 of
/// 2026-12-11 ✓).
///
/// The whole tail is replaced ✓ (not the offending bytes inside it ✓) —
/// the model is told the output was omitted ✓ rather than shown a string
/// with holes in it ✓ — and the FULL bytes stay in the job's ring ✓ and in
/// its spill file ✓ (the LOG keeps every byte ✓).
inline std::string textOnlyOrBinaryMarker(const std::string& s) {
  using namespace tool_output_detail;
  if (!looksBinary(s)) return s;
  return binaryMarker(s.size());
}

/// The tool result as the MODEL may see it ✓ — BOUNDED ✓ and TEXT-ONLY ✓.
///
/// A JSON envelope (the shell tool's shape ✓) keeps its structure ✓: every
/// string member is bounded IN PLACE ✓ (the long ones are truncated ✓, the
/// binary ones are replaced by the marker ✓) and the metadata survives ✓
/// (the model still reads the exit code ✓). A plain-text result is cut at
/// the cap ✓. Both carry the truncation marker ✓.
///
/// A field whose bytes are NOT text (the ELF header a shell printed ✓)
/// is replaced by the binary marker ✓ — the model is told the output was
/// omitted ✓ and the raw bytes never reach the provider ✓ (the 422 of
/// 2026-12-11 ✓). The LOG keeps every byte ✓.
inline std::string truncateToolResult(const std::string& result,
                                       const ToolOutputLimits& limits =
                                           ToolOutputLimits()) {
  using namespace tool_output_detail;
  if (result.empty()) return result;

  // THE DECODED-TREE PATH ✓ (the 2026-12-12 fix ✓): an OBJECT or an ARRAY
  // root is walked ✓ — every string member ✓ (nested ✓) is judged on its
  // DECODED value ✓ and bounded IN PLACE ✓. The envelope stays valid JSON ✓
  // and its metadata survives ✓.
  rapidjson::Document root;
  if (parseJson(result, root) && (root.IsObject() || root.IsArray())) {
    if (!boundStringMembers(root, root.GetAllocator(), limits))
      return result;  // nothing changed ✓ — the raw copy rides untouched ✓
    const std::string out = serializeJson(root);
    // THE LAST-RESORT NET ✓: only a BINARY MEMBER NAME can reach it now ✓
    // (the values are all judged ✓) — a shape that cannot be trusted is
    // replaced wholesale ✓ rather than shipped ✓.
    if (looksBinary(out)) return binaryMarker(out.size());
    return out;
  }

  // THE PLAIN-TEXT PATH ✓ (a string root ✓ or a scalar root ✓) — the raw
  // text is the value ✓, so it can be judged directly ✓.
  if (looksBinary(result)) return binaryMarker(result.size());
  if (!overLimits(result, limits.maxBytes, limits.maxLines)) return result;
  const std::string cut = cutText(result, limits.maxBytes, limits.maxLines);
  return cut + truncationMarker(cut.size(), result.size());
}

/// THE MODEL-VISIBLE RESULT (the operator's think-tool finding, 2026-12-23):
/// the result a tool call's entry carries in the MODEL's context. Most tools
/// ride as-is; the `think` tool is the exception. The think tool exists for
/// the MODEL to internalize its own reasoning — its acknowledgement
/// ("noted.") is USER-FACING feedback (the UI tool row), and the model
/// INTERPRETED that human-sounding ack as USER INPUT (it answered the ack
/// instead of continuing its reasoning). The model's context therefore gets
/// an EMPTY result for `think` — nothing to interpret — while the LOG and
/// the UI keep "noted." (the decoupling is at the call site: the log/UI
/// carry the tool's real result via appendToolResult, the model's context
/// carries this one via appendToolResultMessage).
inline std::string modelVisibleToolResult(const std::string& toolName,
                                          const std::string& result) {
  if (toolName == "think") return std::string();  // UI-only acknowledgement
  return result;
}

/// THE DELIVERY SEAM ✓ (REA executable recovery —
/// plans/2026-12-25-rea-executable-recovery-plan.md ✓): the truncated
/// result's EXECUTABLE follow-up — the exact read_file call that pages the
/// full record from its spill file ✓ ("executable, not 'a file you can go
/// read' ✓). The page constants match read_file's REAL defaults ✓
/// (offset_line 1 / limit 1000 ✓ — tool_read_file.cpp ✓) and the keys are
/// its canonical names ✓ — a copied call WORKS ✓. ADDITIVE + fail-open ✓:
/// the SITES attach the result under the envelope's `delivery` key ONLY
/// when a spill path is non-empty ✓ (no spill → no field ✓ — absence is
/// meaningful ✓; a delivery failure never truncates, errors, or downgrades
/// the result ✓). The human-readable in-band notices STAY ✓ (the field is
/// additive ✓); our caps + spill files STAY ✓ (the field points AT them ✓).
inline constexpr int kDeliveryPageOffsetLine = 1;
inline constexpr int kDeliveryPageLimit = 1000;

/// Builds the `delivery` object ✓ — {"next": {"tool": "read_file", "args":
/// {"path": <spillPath>, "offset_line": 1, "limit": 1000}}} ✓. The caller
/// owns the allocator ✓ (the repo's convention ✓ — the SAME
/// Document::AllocatorType& makeString/makeInt take ✓; the returned Value's
/// strings reference it ✓ — keep the Document alive ✓). The caller GATES on
/// the spill path's presence ✓ (an empty path never reaches the envelope ✓).
inline rapidjson::Value deliveryNextForSpill(
    rapidjson::Document::AllocatorType& alloc, const std::string& spillPath) {
  rapidjson::Value args(rapidjson::kObjectType);
  args.AddMember("path", rapidjson::Value(spillPath.c_str(), alloc), alloc);
  args.AddMember("offset_line", kDeliveryPageOffsetLine, alloc);
  args.AddMember("limit", kDeliveryPageLimit, alloc);
  rapidjson::Value next(rapidjson::kObjectType);
  next.AddMember("tool", rapidjson::Value("read_file", alloc), alloc);
  next.AddMember("args", args, alloc);
  rapidjson::Value delivery(rapidjson::kObjectType);
  delivery.AddMember("next", next, alloc);
  return delivery;
}

/// REA recovery (Task 3): the lossy job_output read's executable paging
/// LINE ✓ — a compact JSON object `{"delivery": {"next": {...}}}` ✓. The
/// job_output result surface is TEXT (body + status line), so the call
/// rides as a self-contained line BETWEEN them ✓ (the plugin appends it
/// only when the read was lossy AND a spill exists ✓). The EMPTY spill
/// path is fail-open ✓ → returns EMPTY (no line: the in-band notice
/// already names "(unavailable)"; absence is the contract ✓).
inline std::string lossyDeliveryLine(const std::string& firstSpillPath) {
  if (firstSpillPath.empty()) return std::string();
  rapidjson::Document d;
  d.SetObject();
  d.AddMember("delivery",
              deliveryNextForSpill(d.GetAllocator(), firstSpillPath),
              d.GetAllocator());
  return serializeJson(d);
}

/// REA recovery (Task 5): the settle notice's in-band executable line's
/// JSON part ✓ — a compact args object `{"path": ..., "offset_line": 1,
/// "limit": 1000}` ✓ (the SAME constants/keys as deliveryNextForSpill ✓ —
/// ONE source ✓). The notice STAYS registry-formatted prose ✓ (a message
/// to the model, not an envelope ✓); the site assembles
/// "→ page the full log: read_file <args>" ✓ — a copied call works ✓.
inline std::string deliveryPageArgsJson(const std::string& spillPath) {
  rapidjson::Document d;
  d.SetObject();
  d.AddMember("path", rapidjson::Value(spillPath.c_str(), d.GetAllocator()),
              d.GetAllocator());
  d.AddMember("offset_line", kDeliveryPageOffsetLine, d.GetAllocator());
  d.AddMember("limit", kDeliveryPageLimit, d.GetAllocator());
  return serializeJson(d);
}

}  // namespace nexus

#endif  // NEXUS_TOOL_OUTPUT_H
