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

  /// The pending-steer pin (opencode's pending-inputs-last projection,
/// operator ruling 2026-10-23: NOTHING paints beneath an active steer
/// turn). While part ids are pinned, the paint walks every OTHER part
/// in registry order and paints the pinned parts LAST — new content
/// (a fresh thinking block, a tool row) created while the steer is
/// pending renders ABOVE the marker. The registry itself NEVER
/// reorders during the pin (append-only holds); `deliverPendingSteers`
/// — fired at the engine's drain echo, opencode's inbox.delivered
/// twin — moves each pinned part to the registry end (the sanctioned
/// reconciliation that makes storage match the pinned visual; the
/// single deliberate exception to strictly-chronological part order,
/// exactly opencode's splice+push). UI-thread only.
  void pinAsPendingSteer(int id) {
    if (id < 0 || id >= (int)parts_.size()) return;
    if (std::find(pinnedSteerIds_.begin(), pinnedSteerIds_.end(), id) ==
        pinnedSteerIds_.end())
      pinnedSteerIds_.push_back(id);
  }
  bool hasPendingSteerPins() const { return !pinnedSteerIds_.empty(); }

  /// Delivery reconciliation: rebuilds the registry in the pinned paint
  /// order (non-pinned parts first, pinned markers last) and returns the
  /// old→new index remap so id holders (TailScroll's widget→part map)
  /// can be rebased. One pass — no erase-during-iterate. After this the
  /// markers are chronologically-last (storage matches the pinned
  /// visual) and future appends land below them, chronologically true.
  std::vector<int> deliverPendingSteers() {
    if (pinnedSteerIds_.empty()) return {};
    const std::vector<int> order = paintOrder();
    std::vector<int> remap(parts_.size(), -1);
    for (int newPos = 0; newPos < (int)order.size(); ++newPos)
      remap[order[(size_t)newPos]] = newPos;
    std::vector<MbPart> reordered;
    reordered.reserve(parts_.size());
    for (int oldPos : order) reordered.push_back(std::move(parts_[(size_t)oldPos]));
    parts_ = std::move(reordered);
    pinnedSteerIds_.clear();
    return remap;
  }

  /// The paint order: registry order with pinned steer parts hoisted
  /// last. THE single source for BOTH the window read and the mouse
  /// walk — the two must never disagree on what row belongs to which
  /// part.
  std::vector<int> paintOrder() const {
    std::vector<int> order;
    order.reserve(parts_.size());
    for (int i = 0; i < (int)parts_.size(); ++i) {
      if (std::find(pinnedSteerIds_.begin(), pinnedSteerIds_.end(), i) ==
          pinnedSteerIds_.end())
        order.push_back(i);
    }
    for (int id : pinnedSteerIds_) order.push_back(id);
    return order;
  }
  void show(int id) { parts_[(size_t)id].visible = true; }

  /// Drop every part (plan C resume replay: a session restore clears the
  /// registry before streaming the recorded events through the painters).
  /// Single-threaded (UI thread), same ownership rules as appendPart.
  void clearParts() { parts_.clear(); }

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
  /// no color reconstruction, no re-wrapping. Walks parts in
  /// `paintOrder()` (pinned steer markers hoisted last — nothing
  /// paints beneath an active steer turn).
  std::vector<std::vector<MbPart::Cell>> styledWindowRows(
      int from, int count, int width) {
    std::vector<std::vector<MbPart::Cell>> out;
    if (from < 0 || count <= 0) return out;
    formatAll(width);
    int skipped = 0;
    for (int id : paintOrder()) {
      auto& p = parts_[(size_t)id];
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
  /// Pinned pending-steer marker parts (see pinAsPendingSteer). Ordered
  /// by creation; hoisted last in paintOrder().
  std::vector<int> pinnedSteerIds_;
};

}  // namespace nexus

#endif  // NEXUS_TUI_TRANSCRIPT_BUFFER_H
