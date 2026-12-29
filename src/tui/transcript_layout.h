// The transcript's ROW LAYOUT pieces (the 2026-11-16 child-lane parity,
// plan task 5) — the pure functions the row-producing painters share.
//
// "One renderer, many targets": the main transcript and every child lane
// paint their rows through the SAME code ✓, so the shapes those rows take
// (the arg marquee, the result body's collapsed/expanded text, the
// thinking headers) live here — header-only ✓ — and a test can pin them
// WITHOUT a terminal ✓ (the parity contract ✓).
//
// The pieces take their INPUTS as values ✓ (never a widget, never a
// target, never an AgentEvent ✓) — so the header stays independent of
// the Agent ✓ and of the TUI's widget tree ✓.
#ifndef NEXUS_TRANSCRIPT_LAYOUT_H
#define NEXUS_TRANSCRIPT_LAYOUT_H

#include <cstdio>
#include <sstream>
#include <string>
#include <utility>

#include <nexus_tui.hpp>

#include "core/json_util.h"
#include "tui/mini_highlight.h"
#include "tui/theme.h"

namespace nexus {

// The vendored TUI's types (nexustui ✓ — the nexus:: aliases in
// mini_highlight.h/theme.h do the same ✓).
using nexustui::Color;
using nexustui::StyledText;

/// The compact number form ("1.2K", "340") — the live header's token
/// gauge ✓ (the bytes/4 estimate ✓).
inline std::string prettyCount(long long n) {
  if (n < 1000) return std::to_string(n);
  if (n < 1000000) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.1fK", n / 1000.0);
    return std::string(buf);
  }
  char buf[24];
  std::snprintf(buf, sizeof(buf), "%.1fM", n / 1000000.0);
  return std::string(buf);
}

/// opencode duration (util/locale.ts): 999ms -> "999ms", 61_000 ->
/// "1m 1s". Exact thresholds below.
inline std::string opencodeDuration(float sec) {
  long long ms = (long long)(sec * 1000.0f);
  if (ms < 1000) return std::to_string(ms) + "ms";
  if (ms < 60000) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.1fs", ms / 1000.0);
    return std::string(buf);
  }
  if (ms < 3600000) {
    long long m = ms / 60000, r = (ms % 60000) / 1000;
    return std::to_string(m) + "m " + std::to_string(r) + "s";
  }
  long long h = ms / 3600000, r = (ms % 3600000) / 60000;
  return std::to_string(h) + "h " + std::to_string(r) + "m";
}

/// The spinner frames (the live thinking header's icon ✓).
inline const char* brailleFrame(int frame) {
  static const char* kFrames[] = {"⠋", "⠙", "⠹", "⠸", "⠼",
                                  "⠴", "⠦", "⠧", "⠇", "⠏"};
  return kFrames[((frame % 10) + 10) % 10];
}

/// The live thinking header — opencode's ReasoningHeader: the animated
/// icon + "Thinking"/"Thinking: <title> · <N> tok" ✓.
///
/// A COLLAPSED live block appends the house affordance ("(click to
/// expand)" — the collapsed result fold says the same) ✓ — the body is
/// hidden under the header, so the header is the way back ✓.
inline std::pair<std::string, std::string> buildThinkHeaderLive(
    const std::string& title, long long tok, int frame,
    bool collapsed = false) {
  const std::string gauge = " · " + prettyCount(tok) + " tok";
  const std::string icon = brailleFrame(frame);
  std::string label = title.empty() ? "Thinking" + gauge
                                    : "Thinking: " + title + gauge;
  if (collapsed) label += " (click to expand)";
  return {icon + " ", label};
}

/// The settled thinking header — "+ Thought: <title> · <duration>"
/// (collapsed) / "- Thought: ..." (expanded) ✓. A NEGATIVE duration means
/// UNKNOWN ✓ (a legacy pre-dur row ✓) — the timer is omitted ✓ rather
/// than painting a fake 0ms ✓.
inline std::string buildThinkHeaderDone(const std::string& title, float sec,
                                        bool open) {
  const std::string out = open ? "∴ - Thought" : "∴ + Thought";
  std::string detail;
  if (!title.empty()) detail = title;
  if (sec >= 0) {
    const std::string dur = opencodeDuration(sec);
    detail = detail.empty() ? dur : detail + " · " + dur;
  }
  return detail.empty() ? out : out + ": " + detail;
}

/// The tool call row's ARG MARQUEE ✓ — the ONE identifying field per tool
/// ✓ (the shell's command ✓, the file's path ✓ …). A shape the marquee
/// doesn't render shows as BARE "name" ✓ (the live report ✓).
///
/// BYTE-IDENTICAL with the pre-extraction implementation ✓ (the main's
/// rendering must not change ✓ — this is the SAME code, moved ✓).
inline std::string toolArgMarquee(const std::string& name,
                                  const std::string& argsJson) {
    auto oneLine = [](std::string s, size_t cap) {
      for (auto& ch : s)
        if (ch == '\n') ch = ' ';
      return s.size() > cap ? s.substr(0, cap) + "…" : s;
    };
    rapidjson::Document a;
    if (!parseJson(argsJson, a) || !a.IsObject()) {
      return oneLine(argsJson, 100);
    }
    if (name == "shell") {
      // Cover the SCHEMA's declared shapes (tools.json): bin+args (one
      // command), pipeline (unix |), sequence (unix &&). A shape the
      // marquee doesn't render shows as BARE "shell" — the live report.
      auto stageJoin = [](const rapidjson::Value& stages,
                          const char* sep) -> std::string {
        std::string s;
        bool firstStage = true;
        for (const auto& st : stages.GetArray()) {
          if (!st.IsArray()) continue;
          if (!firstStage) s += sep;
          firstStage = false;
          bool firstWord = true;
          for (const auto& w : st.GetArray()) {
            if (!w.IsString()) continue;  // model-supplied shape, never throw
            if (!firstWord) s += " ";
            firstWord = false;
            s.append(w.GetString(), w.GetStringLength());
          }
        }
        return s;
      };
      std::string cmd;
      if (a.HasMember("pipeline") && a["pipeline"].IsArray())
        cmd = stageJoin(a["pipeline"], " | ");
      else if (a.HasMember("sequence") && a["sequence"].IsArray())
        cmd = stageJoin(a["sequence"], " && ");
      else {
        cmd = getString(a, "bin");
        if (a.HasMember("args") && a["args"].IsArray())
          for (const auto& av : a["args"].GetArray())
            if (av.IsString())
              cmd += " " +
                     std::string(av.GetString(), av.GetStringLength());
      }
      return oneLine(cmd, 100);
    }
    if (name == "read_file" || name == "write_file" || name == "edit_file") {
      std::string s = getString(a, "path");
      if (name == "read_file") {
        // THE RANGE SUFFIX ✓ (opencode parity — the 2026-12-28
        // "implement all"): ":start-end" ONLY when the call carries an
        // offset/limit ✓ (a bare read shows the path alone ✓). The
        // plugin's keys: offset_line (fallback offset) + max_lines
        // (fallback limit) ✓; end = start+count-1 ✓; a start alone is
        // OPEN-ENDED (trailing dash ✓ — the "260-" shape ✓).
        long start = 0;
        bool hasStart = false;
        if (a.HasMember("offset_line") && a["offset_line"].IsInt() &&
            a["offset_line"].GetInt() > 0) {
          start = a["offset_line"].GetInt();
          hasStart = true;
        } else if (a.HasMember("offset") && a["offset"].IsInt() &&
                   a["offset"].GetInt() > 0) {
          start = a["offset"].GetInt();
          hasStart = true;
        }
        long count = 0;
        bool hasCount = false;
        if (a.HasMember("max_lines") && a["max_lines"].IsInt() &&
            a["max_lines"].GetInt() > 0) {
          count = a["max_lines"].GetInt();
          hasCount = true;
        } else if (a.HasMember("limit") && a["limit"].IsInt() &&
                   a["limit"].GetInt() > 0) {
          count = a["limit"].GetInt();
          hasCount = true;
        }
        if (hasStart || hasCount) {
          if (!hasStart) start = 1;
          s += ":" + std::to_string(start);
          s += hasCount ? ("-" + std::to_string(start + count - 1)) : "-";
        }
      }
      if (name == "write_file" && a.HasMember("content"))
        s += " (" + std::to_string(getString(a, "content").size()) +
             " bytes)";
      if (name == "edit_file") {
        s += " (" + std::to_string(a.HasMember("edits") &&
                                           a["edits"].IsArray()
                                       ? a["edits"].Size()
                                       : 1) +
             " edit(s))";
      }
      return s;
    }
    if (name == "glob" || name == "grep")
      return oneLine(getString(a, "pattern"), 100);
    if (name == "patch") {
      // The FIRST edit's path + the remaining count ✓ — the group chrome
      // carries the per-file detail ✓ (the batch is the whole point ✓).
      std::string s;
      if (a.HasMember("edits") && a["edits"].IsArray() &&
          a["edits"].Size() > 0) {
        const rapidjson::Value& first = a["edits"][0];
        if (first.IsObject()) s = getString(first, "path");
        if (a["edits"].Size() > 1)
          s += " (+" + std::to_string(a["edits"].Size() - 1) + ")";
      }
      return s;
    }
    if (name == "web_search")
      return oneLine(getString(a, "query"), 100);
    if (name == "remember")
      return oneLine(getString(a, "key"), 60);
    if (name == "ask_user")
      return oneLine(getString(a, "question"), 100);
    if (name == "think" || name == "todo") return std::string();
    // Unknown tool: compact single-line dump.
    return oneLine(argsJson, 100);
}

/// The tool RESULT's collapsed preview ✓ — the parsed preview text ✓, the
/// hidden-line count ✓, the note ✓ and the error flag ✓.
struct ResultPreview {
  std::string text;   ///< the collapsed body ✓
  int hidden = 0;     ///< the lines the fold hides ✓
  std::string note;   ///< the stderr note ✓
  bool error = false; ///< the result failed ✓
};

inline ResultPreview toolResultPreview(const std::string& toolResult,
                                       bool isError) {
  const size_t kLines = 3;
  const size_t kLineCap = 200;
  ResultPreview out;
  std::string body = toolResult;
  out.error = isError;
  rapidjson::Document r;
  bool parsed = false;
  {
    parsed = parseJson(toolResult, r) && r.IsObject();
  }
  if (parsed && getBool(r, "background") && r.HasMember("message") &&
      r["message"].IsString()) {
    // THE BACKGROUND LAUNCH ENVELOPE ✓: the human message rides in the
    // envelope's "message" field ✓ (the pane shows it ✓ — the raw JSON
    // would be noise ✓).
    body = getString(r, "message");
  }
  if (parsed && r.HasMember("stdout")) {
    // shell shape: {exit_code, stdout, stderr, ...}
    const long long exitCode = getInt64(r, "exit_code");
    if (exitCode != 0) out.error = true;
    std::string stdoutText = getString(r, "stdout");
    std::string stderrText = getString(r, "stderr");
    body = stdoutText.empty() ? std::string() : stdoutText;
    while (!body.empty() && body.back() == '\n') body.pop_back();
    if (!stderrText.empty()) {
      std::string flat = stderrText;
      for (auto& ch : flat)
        if (ch == '\n') ch = ' ';
      if (flat.size() > 120) flat = flat.substr(0, 120) + "…";
      out.note = "stderr: " + flat;
    }
  }
  // The fold: the first kLines lines ✓ (the rest are counted ✓).
  std::vector<std::string> lines;
  {
    std::istringstream is(body);
    std::string line;
    while (std::getline(is, line)) lines.push_back(line);
  }
  if (lines.empty() && !body.empty()) lines.push_back(body);
  std::string shown;
  for (size_t i = 0; i < lines.size() && i < kLines; ++i) {
    if (i) shown += "\n";
    shown += lines[i].size() > kLineCap ? lines[i].substr(0, kLineCap) + "…"
                                       : lines[i];
  }
  out.text = shown;
  out.hidden = (int)(lines.size() > kLines ? lines.size() - kLines : 0);
  return out;
}

/// The result row's BODY ✓ — the collapsed fold ("… +N more lines (click
/// to expand)") ✓, the expanded form ("(click to collapse)") ✓, the
/// diff colouring for edit_file ✓ and the "(no output)"/"(error)" forms ✓.
/// The lane and the main paint the SAME body ✓ (the parity ✓).
/// `width` = the pane's width ✓ (0 = unknown): the DIFF bodies take it —
/// > 120 switches the diff renderer to opencode's SPLIT view ✓ (the
/// numbered/bordered block ✓ — mini_highlight's seam ✓).
inline StyledText buildResultBody(const std::string& toolName,
                                  const std::string& toolResult,
                                  bool isError, bool expanded,
                                  const std::string& settledLine,
                                  int width = 0) {
  const auto& theme = Theme::current();
  const MiniTheme miniTheme;  // the callable theme factory ✓
  // THE SETTLED ROW ✓: a background job that finished flips its launch
  // row to "background job <id> — <status>" ✓ — the completion stays
  // attached to its own job ✓.
  if (!settledLine.empty()) {
    StyledText st;
    st.colored(settledLine, theme.secondary);
    return st;
  }
  const ResultPreview pv = toolResultPreview(toolResult, isError);
  StyledText st;
  std::string expandedText = toolResult;
  if (expanded) {
    // Shell-shaped results: expanded shows the PARSED stdout, not the raw
    // JSON envelope (the collapsed preview parses; the expanded state must
    // not regress to {"exit_code":0,...} soup).
    rapidjson::Document r;
    if (parseJson(toolResult, r) && r.IsObject()) {
      if (r.HasMember("stdout")) {
        std::string out = getString(r, "stdout");
        while (!out.empty() && out.back() == '\n') out.pop_back();
        expandedText = out;
      } else if (getBool(r, "background") && r.HasMember("message") &&
                 r["message"].IsString()) {
        // THE BACKGROUND LAUNCH ENVELOPE ✓: the expanded view shows the
        // launch MESSAGE ✓ — the collapsed view already parses it ✓ (the
        // two views must agree ✓).
        expandedText = getString(r, "message");
      }
    }
  }
  const std::string& text = expanded ? expandedText : pv.text;
  const std::string& note2 = expanded ? std::string() : pv.note;
  const int hidden2 = expanded ? 0 : pv.hidden;
  // The DIFF-KEYED body ✓ — edit_file's and patch's results are diff
  // bodies ✓ (the same coloring ✓; the tool NAME is the key ✓).
  const bool isDiff = (toolName == "edit_file" || toolName == "patch") &&
                      !pv.error && text.find('\n') != std::string::npos;
  const Color bodyC = pv.error ? theme.error : theme.secondary;
  if (text.empty() && note2.empty())
    st.colored(pv.error ? "(error)" : "(no output)", theme.input_placeholder);
  if (!text.empty()) {
    if (isDiff) {
      // First line is the "Edited path (N replaced)" summary; the rest are
      // diff lines → MiniHighlight's diff role colors (the NUMBERED,
      // BORDERED block ✓ — split above 120 columns ✓).
      const size_t nl = text.find('\n');
      st.colored(text.substr(0, nl), bodyC);
      st.colored("\n", bodyC);
      appendSpans(st, highlightCode(text.substr(nl + 1), "diff", miniTheme,
                                     nullptr, 1.0, width));
    } else {
      st.colored(text, bodyC);
    }
  }
  if (!note2.empty())
    st.colored(std::string(text.empty() ? "" : "\n  ") + note2,
                pv.error ? theme.error : theme.input_placeholder);
  if (hidden2 > 0)
    st.colored("\n  … +" + std::to_string(hidden2) +
                   " more lines (click to expand)",
               theme.input_placeholder);
  else if (expanded)
    st.colored("\n  (click to collapse)", theme.input_placeholder);
  return st;
}

/// THE LANE'S LIVE BODY — THE MAIN'S INPUT (the 2026-11-19 parity fix ✓).
///
/// THE CONTRACT: the lane's live body is the FULL buffer ✓ — byte-identical
/// to the main's input ✓ (the main's body is uncapped ✓ — AGENTS.md: "FULL
/// live markdown (no tail cap)" ✓). ONE renderer, MANY targets ✓ means the
/// same INPUT ✓ — a window on the input is a DIFFERENT input ✓, so the
/// output differs ✓ and the lane is no longer 1:1 with the main ✓.
///
/// WHY IT WAS WINDOWED (2026-11-14, the child-lane plan's phase 6 ✓): the
/// lane's live body re-wrapped per layout ✓ — a 16 KiB tail is ~400 lines ✓
/// → 7.9 ms per layout ✓ → the two-subagents → 45%-CPU report ✓. The
/// window's premise was "the window is in the DATA ✓, so the main's and the
/// lane's rendering stay ONE code path ✓" — TRUE of the PAINTER ✓, FALSE of
/// the OUTPUT ✓ (the painter received different bytes ✓). It also broke the
/// shared painter's amortization cache ✓: the cache keys on a byte OFFSET
/// into the body ✓ and assumes append-only growth ✓ ("a SHRINK is the
/// non-append signature" ✓), so a moving cut point shifts the content under
/// a constant length ✓ → the lane's body FREEZES (nothing re-renders ✓) or
/// GARBLES (the delta is taken from a shifted string ✓) once the cut
/// engages ✓.
///
/// The amortization is not the window's job ✓ — it is the painter's ✓ (the
/// lane's target carries its own cache ✓ — the child-lane plan's task 6 ✓:
/// "the lane's live state carries its own amortization cache ✓" ✓) — so the
/// full body costs O(new bytes) per delta ✓, exactly like the main's ✓.
///
/// A REFERENCE, not a copy ✓ — the full body is handed over per delta ✓
/// (a copy would be O(n) per delta ✓ — the O(n²) the window avoided ✓).
inline const std::string& laneLiveBody(const std::string& buf) {
  return buf;
}

}  // namespace nexus

#endif  // NEXUS_TRANSCRIPT_LAYOUT_H
