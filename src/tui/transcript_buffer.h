#ifndef NEXUS_TUI_TRANSCRIPT_BUFFER_H
#define NEXUS_TUI_TRANSCRIPT_BUFFER_H

/// \file transcript_buffer.h
/// MessageBuffer redesign Task 2 (2026-10-14) — the part registry the
/// renderer reads from. qt-irc's MessageBufferManager keyed buffers by
/// (server, channel); this keys parts by id, strictly chronological (the
/// transcript is append-only — parts never reorder). THE CONTRACT:
///   - appendPart() creates a part; formatAll(width) is format-if-dirty
///     across the registry (each part's MbPart contract applies);
///   - hide/show = collapse/expand (content height responds);
///   - THE DEGENERATE PIN: appending to an open part costs O(new bytes)
///     via MbPart's spans-into-styled-rows wrap;
///   - styledWindowRows walks ONLY the parts overlapping the viewport —
///     the renderer paints styled cells directly, no color step.
/// Single-threaded (the UI thread owns all of it).

#include <string>
#include <vector>

#include <nexus_tui.hpp>

#include "tui/mb_part.h"

namespace nexus {

class TranscriptBuffer {
 public:
  /// Create a part; returns its id (strictly chronological).
  int appendPart() {
    parts_.emplace_back();
    return (int)parts_.size() - 1;
  }

  int parts() const { return (int)parts_.size(); }
  MbPart& part(int id) { return parts_[(size_t)id]; }
  const MbPart& part(int id) const { return parts_[(size_t)id]; }

  void hide(int id) { parts_[(size_t)id].visible = false; }
  void show(int id) { parts_[(size_t)id].visible = true; }

  /// Format-if-dirty across all parts at `width`.
  void formatAll(int width) {
    for (auto& p : parts_) p.wrapAt(width);
  }

  /// Total layout height of visible parts.
  int contentHeight() const {
    int h = 0;
    for (const auto& p : parts_) h += p.contentHeight();
    return h;
  }

  /// The STYLED viewport window: up to `count` rows starting at `from`.
  /// Each cell carries its span's fg/bold — the paint reads from THIS,
  /// no color reconstruction, no re-wrapping.
  std::vector<std::vector<MbPart::Cell>> styledWindowRows(
      int from, int count, int width) {
    std::vector<std::vector<MbPart::Cell>> out;
    if (from < 0 || count <= 0) return out;
    formatAll(width);
    int skipped = 0;
    for (auto& p : parts_) {
      if (!p.effectiveVisible()) continue;
      const int h = p.contentHeight();
      if (skipped + h <= from) {
        skipped += h;
        continue;
      }
      const auto& rows = p.rows();
      for (int r = 0; r < h && (int)out.size() < count; ++r) {
        const int abs = skipped + r;
        if (abs >= from) {
          out.push_back(r < (int)rows.size() ? rows[(size_t)r]
                                            : std::vector<MbPart::Cell>{});
        }
      }
      skipped += h;
      if ((int)out.size() >= count) break;
    }
    return out;
  }

 private:
  std::vector<MbPart> parts_;
};

}  // namespace nexus

#endif  // NEXUS_TUI_TRANSCRIPT_BUFFER_H
