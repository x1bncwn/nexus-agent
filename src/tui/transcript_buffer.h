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
///     via MbPart's bounded tail re-wrap — the single-block O(n²) class
///     (the 100%-CPU phone incident) dies here;
///   - windowRows(from, count, width) returns ONLY the rows in the
///     viewport window — the renderer reads from the formatted cache,
///     never re-wrapping.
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

  /// Format-if-dirty across all visible parts at `width`.
  void formatAll(int width) {
    for (auto& p : parts_) p.wrapAt(width);
  }

  /// Total layout height of visible parts.
  int contentHeight() const {
    int h = 0;
    for (const auto& p : parts_) h += p.contentHeight();
    return h;
  }

  /// The viewport window: up to `count` rows starting at `from`, walking
  /// visible parts' formatted caches in chronological order. The renderer
  /// reads ONLY from this — no re-wrapping, no re-formatting.
  std::vector<std::string> windowRows(int from, int count, int width) {
    std::vector<std::string> out;
    if (from < 0 || count <= 0) return out;
    formatAll(width);
    int skipped = 0;
    for (auto& p : parts_) {
      if (!p.visible) continue;
      const int h = p.contentHeight();
      if (skipped + h <= from) {
        skipped += h;
        continue;
      }
      for (int r = 0; r < h && (int)out.size() < count; ++r) {
        const int abs = skipped + r;
        if (abs >= from) {
          const auto& rows = p.rows();
          out.push_back(r < (int)rows.size() ? rows[(size_t)r]
                                            : std::string());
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
