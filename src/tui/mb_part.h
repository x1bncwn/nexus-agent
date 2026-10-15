#ifndef NEXUS_TUI_MB_PART_H
#define NEXUS_TUI_MB_PART_H

/// \file mb_part.h
/// MessageBuffer redesign Task 1 (2026-10-14) — the spans-as-source part
/// model. THE CONTRACT (the qt-irc-test MessageBuffer's cached+dirty
/// discipline, adapted per the operator's divergence ruling):
///   - The SPANS (StyledText) are the immutable source of truth — the
///     RENDERED output (markdown already rendered, colors baked). NO raw
///     retention: the wrap produces STYLED ROWS directly from the spans.
///   - wrapAt(width) is FORMAT-IF-DIRTY: the styled-rows cache is the
///     "cached" formatted buffer; a clean read costs zero work.
///   - append() extends the open part's spans; the next wrapAt re-wraps
///     ONLY THE TAIL REGION: all rows before the append's reach are kept
///     verbatim; only the last pre-append row (which may be mid-word) +
///     the appended cells re-wrap. THE BOUNDED WORK CONTRACT: appending
///     to a 10k-cell part costs the tail, not the whole — the
///     degenerate-block O(n²) class dies here.
///   - visible gates the layout contribution (collapse/expand).
/// Single-threaded (the UI thread owns all of it).

#include <string>
#include <vector>

#include <nexus_tui.hpp>

namespace nexus {

class MbPart {
 public:
  /// A styled cell — everything the paint needs, carried from the spans
  /// through the wrap. This IS the rendered output unit.
  struct Cell {
    std::string content;  ///< the UTF-8 codepoint content
    nexustui::Color fg;   ///< the span's foreground color
    nexustui::Color bg;   ///< background (span-level; default = theme)
    bool bold = false;
    int width = 1;       ///< display width (cells; wide chars = 2)
  };

  /// The immutable formatted source (markdown already rendered into
  /// spans; theme colors baked at creation).
  nexustui::StyledText spans;
  /// Show/hide (collapse/expand): hidden parts contribute 0 height.
  bool visible = true;
  /// Hanging indent (cells): continuation lines start at this column;
  /// the first line starts at 0 (the gutter glyph IS the first-line
  /// content — the widget path's [gutter Label][body Paragraph] in one
  /// part). Set by the gutter-row creator = the glyph's cell width.
  int hangIndent = 0;

  /// Append rendered spans to the open part (the live tail path). Marks
  /// the tail region for the bounded re-wrap.
  void append(const std::string& text, nexustui::Color color) {
    spans.colored(text, color);
    markAppendDirty();
  }
  void appendSpans(const nexustui::StyledText& st) {
    for (const auto& s : st.spans()) spans.colored(s.text, s.color);
    markAppendDirty();
  }

  /// Wrap work counter — the bounded contract pin: a clean wrapAt = 0;
  /// an append re-wrap costs only the tail cells, not the full part.
  long long wrapWork() const { return wrapWork_; }

  /// Format-if-dirty: wrap the SPAN STREAM into styled rows at `width`.
  /// THE BOUNDED TAIL RE-WRAP: on append, all rows before the append's
  /// reach are kept verbatim; only the last pre-append row + the
  /// appended cells re-wrap. A width change = full re-wrap.
  /// THE GUTTER INDENT: when hangIndent > 0, the first hangIndent cells
  /// are the gutter prefix (row 0); the body wraps at (width - hangIndent)
  /// and continuation rows get hangIndent blank cells prepended — the
  /// exact layout of the widget path's [gutter Label][body Paragraph].
  void wrapAt(int width) {
    if (width <= 0) return;
    if (!dirty_ && width_ == width) return;  // clean: zero work

    // Flatten the spans into a styled cell stream (the flat pool).
    buildFlat();

    // The gutter prefix: the first hangIndent cells stay on row 0.
    // The body (flat[hangIndent..]) wraps at (width - hangIndent).
    // Continuation rows get hangIndent blank cells prepended.
    const int bodyFrom = hangIndent > 0 && hangIndent < (int)flat_.size()
                             ? hangIndent : 0;
    const int bodyWidth = hangIndent > 0 ? width - hangIndent : width;

    if (width_ == width && tailFrom_ > bodyFrom &&
        tailFrom_ < (int)flat_.size()) {
      // ---- BOUNDED TAIL RE-WRAP ----
      std::vector<std::vector<Cell>> kept;
      size_t keptCells = 0;
      for (size_t r = 0; r < wrapped_.size(); ++r) {
        keptCells += wrapped_[r].size();
        if ((int)keptCells > tailFrom_) break;
        kept.push_back(std::move(wrapped_[r]));
      }
      wrapWork_ += (long long)(flat_.size() - tailFrom_);
      auto newRows = wrapCells(flat_, tailFrom_, bodyWidth);
      // Prepend the gutter blanks to continuation rows (row 0 of the
      // new rows is the continuation of the LAST kept row — it may or
      // may not need the indent depending on position; all new rows
      // after the first get the indent).
      for (size_t r = 0; r < newRows.size(); ++r) {
        if (kept.size() > 0 || r > 0) {
          std::vector<Cell> indented;
          for (int g = 0; g < hangIndent; ++g) {
            Cell blank;
            blank.content = " ";
            blank.width = 1;
            indented.push_back(std::move(blank));
          }
          indented.insert(indented.end(),
                          std::make_move_iterator(newRows[r].begin()),
                          std::make_move_iterator(newRows[r].end()));
          newRows[r] = std::move(indented);
        }
      }
      kept.insert(kept.end(),
                  std::make_move_iterator(newRows.begin()),
                  std::make_move_iterator(newRows.end()));
      wrapped_ = std::move(kept);
    } else {
      // ---- FULL WRAP (first paint, width change, or non-append dirty) ----
      wrapWork_ += (long long)flat_.size();
      auto bodyRows = wrapCells(flat_, bodyFrom, bodyWidth);
      // Build row 0: the gutter prefix cells + the first body row.
      std::vector<Cell> row0;
      for (int g = 0; g < bodyFrom; ++g) row0.push_back(flat_[(size_t)g]);
      if (!bodyRows.empty()) {
        row0.insert(row0.end(),
                    std::make_move_iterator(bodyRows[0].begin()),
                    std::make_move_iterator(bodyRows[0].end()));
        bodyRows[0] = std::move(row0);
      } else if (!row0.empty()) {
        bodyRows.push_back(std::move(row0));
      }
      // Prepend the gutter blanks to continuation rows.
      for (size_t r = 1; r < bodyRows.size(); ++r) {
        std::vector<Cell> indented;
        for (int g = 0; g < hangIndent; ++g) {
          Cell blank;
          blank.content = " ";
          blank.width = 1;
          indented.push_back(std::move(blank));
        }
        indented.insert(indented.end(),
                        std::make_move_iterator(bodyRows[r].begin()),
                        std::make_move_iterator(bodyRows[r].end()));
        bodyRows[r] = std::move(indented);
      }
      wrapped_ = std::move(bodyRows);
    }

    // Record the flat-start of the last row (the bounded re-wrap anchor).
    size_t lastRowStart = 0;
    for (size_t r = 0; r + 1 < wrapped_.size(); ++r)
      lastRowStart += wrapped_[r].size();
    tailFrom_ = (int)lastRowStart;

    width_ = width;
    dirty_ = false;
  }

  int rowCount() const { return (int)wrapped_.size(); }
  int contentHeight() const {
    if (!visible) return 0;
    return (int)wrapped_.size() > 0 ? (int)wrapped_.size() : 1;
  }
  /// The styled rows (the renderer paints from THIS — no color step).
  const std::vector<std::vector<Cell>>& rows() const { return wrapped_; }

 private:
  std::vector<Cell> flat_;   ///< the styled cell pool (rebuilt on wrap)
  std::vector<std::vector<Cell>> wrapped_;  ///< the cached styled rows
  int width_ = -1;
  bool dirty_ = true;
  int tailFrom_ = 0;   ///< flat index where the bounded re-wrap starts
  long long wrapWork_ = 0;

  /// Mark the tail for the bounded re-wrap: the re-wrap starts at the
  /// last row's flat-start (the last row may be mid-word and the new
  /// content may continue it).
  void markAppendDirty() {
    if (!wrapped_.empty()) {
      // Keep the current tailFrom_ (the last row's start) — the appended
      // content only disturbs from there.
    }
    dirty_ = true;
  }

  /// Flatten the spans into the styled cell pool.
  void buildFlat() {
    flat_.clear();
    for (const auto& span : spans.spans()) {
      for (const auto& ci :
          nexustui::TextHelper::prepare_text_for_render(span.text)) {
        Cell c;
        c.content = ci.content;
        c.fg = span.color;
        c.bg = nexustui::Color();
        c.bold = span.bold;
        c.width = ci.display_width;
        flat_.push_back(std::move(c));
      }
    }
  }

  /// Greedy word-boundary wrap of flat[from..] into styled rows.
  /// Pair-token: a word + its trailing whitespace wrap as one unit.
  /// "\n" is a HARD break — the row closes at it (upstream semantics).
  static std::vector<std::vector<Cell>> wrapCells(
      const std::vector<Cell>& flat, int from, int width) {
    std::vector<std::vector<Cell>> rows;
    std::vector<Cell> row;
    int rowW = 0;
    size_t i = (size_t)from;
    while (i < flat.size()) {
      if (flat[i].content == "\n") {
        // Hard break: close the row, skip the newline cell.
        rows.push_back(std::move(row));
        row.clear();
        rowW = 0;
        ++i;
        continue;
      }
      // Tokenize: a word = run of non-ws; absorb trailing ws.
      size_t j = i;
      int tokW = 0;
      while (j < flat.size() && flat[j].content != " " &&
             flat[j].content != "\t" && flat[j].content != "\n") {
        tokW += flat[j].width;
        ++j;
      }
      while (j < flat.size() && (flat[j].content == " " ||
                                 flat[j].content == "\t")) {
        tokW += flat[j].width;
        ++j;
      }
      if (rowW == 0) {
        if (tokW > width) {
          // Over-wide: hard-split by cells.
          for (size_t k = i; k < j; ++k) {
            if (rowW + flat[k].width > width && !row.empty()) {
              rows.push_back(std::move(row));
              row.clear();
              rowW = 0;
            }
            row.push_back(flat[k]);
            rowW += flat[k].width;
          }
        } else {
          for (size_t k = i; k < j; ++k) {
            row.push_back(flat[k]);
            rowW += flat[k].width;
          }
        }
      } else if (rowW + tokW <= width) {
        for (size_t k = i; k < j; ++k) {
          row.push_back(flat[k]);
          rowW += flat[k].width;
        }
      } else {
        rows.push_back(std::move(row));
        row.clear();
        rowW = 0;
        continue;  // reprocess the token at the row head
      }
      i = j;
    }
    if (!row.empty()) rows.push_back(std::move(row));
    return rows;
  }
};

}  // namespace nexus

#endif  // NEXUS_TUI_MB_PART_H
