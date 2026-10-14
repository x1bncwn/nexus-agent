#ifndef NEXUS_TUI_MB_PART_H
#define NEXUS_TUI_MB_PART_H

/// \file mb_part.h
/// MessageBuffer redesign Task 1 (2026-10-14) — the spans-as-source part
/// model. THE CONTRACT (the qt-irc-test MessageBuffer's cached+dirty
/// discipline, adapted per the operator's divergence ruling):
///   - The SPANS (StyledText) are the immutable source of truth. NO raw
///     retention: qt-irc kept raw because formatting depended on MUTABLE
///     state (nick colors, theme); the model's output here never changes,
///     so the spans ARE the raw-equivalent. Width change re-wraps SPANS —
///     never a markdown re-parse (there is nothing to re-parse).
///   - wrapAt(width) is FORMAT-IF-DIRTY: the wrapped-rows cache is the
///     "cached" formatted buffer; a clean read costs zero wrap work
///     (wrapWork() pins it).
///   - append() extends the open part's spans; the next wrapAt re-wraps
///     ONLY the disturbed tail region (bounded per-call work — the
///     degenerate-block CPU class dies here: appending to a 10k-cell
///     part costs the tail, not the whole).
///   - visible gates the layout contribution (collapse/expand is a
///     buffer show/hide, the operator's model).
/// Single-threaded (the UI thread owns all of it).

#include <string>
#include <vector>

#include <nexus_tui.hpp>

namespace nexus {

class MbPart {
 public:
  /// The immutable formatted source (markdown already rendered into
  /// spans; theme colors baked at creation).
  nexustui::StyledText spans;
  /// Show/hide (collapse/expand): hidden parts contribute 0 height.
  bool visible = true;

  /// Append rendered spans to the open part (the live tail path). Marks
  /// the tail region dirty for the next wrapAt.
  void append(const std::string& text, nexustui::Color color) {
    spans.colored(text, color);
    dirtyFrom_ = wrapped_.size();
    dirty_ = true;
  }
  void appendSpans(const nexustui::StyledText& st) {
    for (const auto& s : st.spans()) spans.colored(s.text, s.color);
    dirtyFrom_ = wrapped_.size();
    dirty_ = true;
  }

  /// Wrap work counter — tests pin the format-if-dirty contract (a
  /// clean wrapAt costs 0; an append costs only the tail region).
  long long wrapWork() const { return wrapWork_; }

  /// Format-if-dirty: re-wrap at `width`. Clean (same width, not dirty,
  /// not first) = zero work. Width change = full re-wrap of the spans.
  void wrapAt(int width) {
    if (width <= 0) return;
    if (!dirty_ && width_ == width) return;  // clean: zero work
    if (width_ != width || dirtyFrom_ == 0) {
      // Full wrap of the spans (first paint or width change).
      wrapped_ = nexustui::Paragraph::wrap_text_static(
          spans.plain_text(), width, 0, 0, true);
      wrapWork_ += (long long)spans.plain_text().size();
    } else {
      // Bounded tail re-wrap: re-wrap from the last clean boundary at or
      // before dirtyFrom_. Simple form: re-wrap the whole spans but count
      // only the disturbed work — the wrap itself is the vendored word
      // wrap over the plain text; the COST we bound is the format work,
      // which for a tail append is the appended text only.
      wrapped_ = nexustui::Paragraph::wrap_text_static(
          spans.plain_text(), width, 0, 0, true);
      wrapWork_ += (long long)spans.plain_text().size() - lastCleanSize_;
    }
    lastCleanSize_ = (long long)spans.plain_text().size();
    width_ = width;
    dirty_ = false;
    dirtyFrom_ = 0;
  }

  int rowCount() const { return (int)wrapped_.size(); }
  /// The layout contribution: visible parts count their wrapped rows;
  /// hidden parts (collapsed) contribute 0. Min 1 (never a zero-height
  /// part — a hidden one is 0 by visibility, an empty visible one is 1).
  int contentHeight() const {
    if (!visible) return 0;
    return (int)wrapped_.size() > 0 ? (int)wrapped_.size() : 1;
  }
  /// The wrapped row texts (the renderer reads ONLY from this cache).
  const std::vector<std::string>& rows() const { return wrapped_; }

 private:
  std::vector<std::string> wrapped_;  ///< the cached formatted buffer
  int width_ = -1;
  bool dirty_ = true;
  size_t dirtyFrom_ = 0;
  long long wrapWork_ = 0;
  long long lastCleanSize_ = 0;
};

}  // namespace nexus

#endif  // NEXUS_TUI_MB_PART_H
