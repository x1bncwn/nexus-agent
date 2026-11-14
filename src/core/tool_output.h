#ifndef NEXUS_TOOL_OUTPUT_H
#define NEXUS_TOOL_OUTPUT_H

/** @file tool_output.h
 *  @brief The tool output's bound for the MODEL: the inline copy is
 *         capped ✓ — the LOG keeps the full output ✓.
 *
 *  opencode parity (`packages/core/src/tool-output.ts:13-14,95-104`):
 *  the tool's output is bounded for the model ✓ (the full bytes live in
 *  a retained file ✓, named in-band ✓).
 *
 *  The cap is 16 KiB / 1000 lines ✓ — NOT opencode's 50 KiB ✓, because
 *  the measurement (2026-11-14) says otherwise ✓: the live sessions'
 *  tool results were 296.6 KiB over 76 results (max 25.2 KiB ✓) and
 *  113.8 KiB over 32 (max 39.1 KiB ✓) — a 50 KiB cap would have saved
 *  NOTHING ✓; 16 KiB saves 5-20% of the tool-result volume ✓ (the tool
 *  results are roughly half of the shipped context ✓). The job registry's
 *  settled retain is the same 16 KiB ✓ — one number for "what the model
 *  may hold" ✓.
 *
 *  WHERE IT HAPPENS: in the PROJECTION ✓ (the surface the model sees ✓)
 *  — never at the write ✓ (the log is the record ✓ and must stay
 *  complete ✓).
 */

#include <json/json.h>

#include <cstddef>
#include <sstream>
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

}  // namespace tool_output_detail

/// The tool result as the MODEL may see it ✓.
///
/// A JSON envelope (the shell tool's shape ✓) keeps its structure ✓: the
/// long text fields are truncated in place ✓ and the metadata survives ✓
/// (the model still reads the exit code ✓). A plain-text result is cut at
/// the cap ✓. Both carry the truncation marker ✓.
inline std::string truncateToolResult(const std::string& result,
                                       const ToolOutputLimits& limits =
                                           ToolOutputLimits()) {
  using namespace tool_output_detail;
  if (result.empty()) return result;

  // THE ENVELOPE PATH ✓: the structured shape stays valid ✓.
  Json::Value root;
  Json::CharReaderBuilder rb;
  std::istringstream is(result);
  if (Json::parseFromStream(rb, is, &root, nullptr) && root.isObject()) {
    bool changed = false;
    static const char* kTextFields[] = {"stdout", "stderr", "output",
                                         "content", "text"};
    for (const char* field : kTextFields) {
      if (!root.isMember(field) || !root[field].isString()) continue;
      const std::string value = root[field].asString();
      if (!overLimits(value, limits.maxBytes, limits.maxLines)) continue;
      const std::string cut = cutText(value, limits.maxBytes, limits.maxLines);
      root[field] = cut + truncationMarker(cut.size(), value.size());
      changed = true;
    }
    if (!changed) return result;
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    return Json::writeString(wb, root);
  }

  // THE PLAIN-TEXT PATH ✓.
  if (!overLimits(result, limits.maxBytes, limits.maxLines)) return result;
  const std::string cut = cutText(result, limits.maxBytes, limits.maxLines);
  return cut + truncationMarker(cut.size(), result.size());
}

}  // namespace nexus

#endif  // NEXUS_TOOL_OUTPUT_H
