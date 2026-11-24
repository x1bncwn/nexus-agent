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

#include <map>
#include <string>
#include <vector>

#include <nexus_tui.hpp>

#include "core/cpu_probe.hpp"

#include "tui/mb_part.h"

namespace nexus {

class TranscriptBuffer {
 public:
  /// A window row VIEW: a pointer to a part's own cached row (the parts
  /// own their styled rows — the window read never copies them).
  using RowView = const std::vector<MbPart::Cell>*;

  /// Create a part; returns its id (strictly chronological).
  int appendPart() {
    parts_.emplace_back();
    paintOrderDirty_ = true;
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
        pinnedSteerIds_.end()) {
      pinnedSteerIds_.push_back(id);
      paintOrderDirty_ = true;
    }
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
    // THE ANCHOR SURVIVES THE REORDER (the builder check's finding 7):
    // the relation is rebased through the SAME remap — its KEYS (the
    // result ids) AND its VALUES (the call ids). A relation left on the
    // pre-reorder ids would point at the wrong parts (a result would
    // paint under somebody else's call).
    std::map<int, int> rebased;
    for (const auto& kv : resultAfterCall_) {
      const int oldResult = kv.first;
      const int oldCall = kv.second;
      if (oldResult < 0 || oldResult >= (int)remap.size()) continue;
      if (oldCall < 0 || oldCall >= (int)remap.size()) continue;
      const int newResult = remap[(size_t)oldResult];
      const int newCall = remap[(size_t)oldCall];
      if (newResult < 0 || newCall < 0) continue;
      rebased[newResult] = newCall;
    }
    resultAfterCall_ = std::move(rebased);
    paintOrderDirty_ = true;  // the registry IS the new paint order
    return remap;
  }

  /// ANCHOR A RESULT UNDER ITS CALL ROW (the 2026-11-22 bundle, Task 4).
  ///
  /// The relation "this result row paints DIRECTLY UNDER its call row" —
  /// two same-round tool calls each get their own result, even when the
  /// results arrive after both calls (the result of call 1 must not hang
  /// under call 2).
  ///
  /// The REGISTRY stays append-only (the ids never move — the parts are
  /// the storage); only the PAINT ORDER changes, and BOTH the window read
  /// and the mouse walk read it — they can never disagree about which row
  /// belongs to which part.
  ///
  /// Invalid ids are ignored; re-anchoring a result replaces its call.
  ///
  /// @param callId the call row's part id.
  /// @param resultId the result row's part id.
  void anchorResultAfter(int callId, int resultId) {
    if (callId < 0 || callId >= (int)parts_.size()) return;
    if (resultId < 0 || resultId >= (int)parts_.size()) return;
    if (callId == resultId) return;
    resultAfterCall_[resultId] = callId;
    paintOrderDirty_ = true;
  }

  /// The paint order: registry order with pinned steer parts hoisted
  /// last. THE single source for BOTH the window read and the mouse
  /// walk — the two must never disagree on what row belongs to which
  /// part.
  ///
  /// CACHED (2026-11-01): the order changes only on append / pin /
  /// delivery / clear, but the transcript read it on EVERY painted frame
  /// and rebuilt the whole vector each time (a full-size allocation per
  /// frame on a 1000+ part transcript). The returned reference stays
  /// valid until the next mutation that invalidates the cache.
  const std::vector<int>& paintOrder() const {
    if (!paintOrderDirty_) return paintOrderCache_;
    paintOrderCache_.clear();
    paintOrderCache_.reserve(parts_.size());
    // THE ANCHORED RESULTS (the result row paints under its own call
    // row — see anchorResultAfter): the relation is result id -> call id.
    // The map is ordered by result id, so several results under one call
    // keep their registry order.
    std::map<int, std::vector<int>> resultsForCall;
    for (const auto& kv : resultAfterCall_) {
      const int resultId = kv.first;
      const int callId = kv.second;
      if (resultId < 0 || resultId >= (int)parts_.size()) continue;
      if (callId < 0 || callId >= (int)parts_.size()) continue;
      resultsForCall[callId].push_back(resultId);
    }
    const auto isPinned = [this](int id) {
      return std::find(pinnedSteerIds_.begin(), pinnedSteerIds_.end(), id) !=
             pinnedSteerIds_.end();
    };
    // The parts already emitted (an anchored result is emitted under its
    // call, not at its own registry position).
    std::vector<char> emitted(parts_.size(), 0);
    for (int i = 0; i < (int)parts_.size(); ++i) {
      if (isPinned(i)) continue;
      if (emitted[i]) continue;  // already under its call
      paintOrderCache_.push_back(i);
      emitted[i] = 1;
      // THIS CALL's result paints DIRECTLY UNDER it ✓.
      auto it = resultsForCall.find(i);
      if (it != resultsForCall.end()) {
        for (int resultId : it->second) {
          if (resultId < 0 || resultId >= (int)emitted.size()) continue;
          if (isPinned(resultId) || emitted[resultId]) continue;
          paintOrderCache_.push_back(resultId);
          emitted[resultId] = 1;
        }
      }
    }
    for (int id : pinnedSteerIds_) paintOrderCache_.push_back(id);
    paintOrderDirty_ = false;
    ++paintOrderBuilds_;
    return paintOrderCache_;
  }
  /// How many times the paint order was BUILT (a work counter like
  /// MbPart::wrapWork — it pins the "no rebuild without a mutation"
  /// contract).
  long long paintOrderBuilds() const { return paintOrderBuilds_; }
  void show(int id) { parts_[(size_t)id].visible = true; }

  /// Drop every part (plan C resume replay: a session restore clears the
  /// registry before streaming the recorded events through the painters).
  /// Single-threaded (UI thread), same ownership rules as appendPart.
  void clearParts() {
    parts_.clear();
    pinnedSteerIds_.clear();
    resultAfterCall_.clear();
    paintOrderDirty_ = true;
  }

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
  ///
  /// ROW VIEWS (2026-11-11): the rows are the parts' OWN cached rows —
  /// the window read returns POINTERS to them, never copies. The copy
  /// was the transcript's hottest path: duplicating every visible cell
  /// (a std::string per cell) measured ~640us per frame, more than the
  /// part scan itself.
  ///
  /// LIFETIME: a view is valid until the OWNING part's next wrapAt()
  /// (which reallocates its cached rows). The caller must not mutate the
  /// buffer between the read and the use — the render path does not.
  std::vector<RowView> styledWindowRows(int from, int count, int width) {
    std::vector<RowView> out;
    if (from < 0 || count <= 0) return out;
    {
      cpu_probe::ScopeProbe p("swr_format");
      formatAll(width);
    }
    // The cached order — BY REFERENCE (a copy would re-introduce the
    // per-frame allocation the cache removes).
    const std::vector<int>& order = [&] {
      cpu_probe::ScopeProbe p("swr_paintOrder");
      return paintOrder();
    }();
    int skipped = 0;
    {
      cpu_probe::ScopeProbe p("swr_walk");
      for (int id : order) {
        auto& p = parts_[(size_t)id];
        // ONE visibility read per part (visibleHeight): the engine
        // widget's `visible` flag is a pointer chase into a separate
        // heap object, and the walk used to pay it twice per part.
        const int h = p.visibleHeight();
        if (h <= 0) continue;  // hidden: contributes no rows
        if (skipped + h <= from) {
          skipped += h;
          continue;
        }
        const auto& rows = p.rows();
        for (int r = 0; r < h && (int)out.size() < count; ++r) {
          const int abs = skipped + r;
          if (abs >= from) {
            out.push_back(r < (int)rows.size() ? &rows[(size_t)r]
                                                : &emptyRow());
          }
        }
        skipped += h;
        if ((int)out.size() >= count) break;
      }
    }
    return out;
  }

 private:
  /// The shared empty row a gap points at: a visible part with no
  /// cached rows still reserves one row (see MbPart::visibleHeight).
  static const std::vector<MbPart::Cell>& emptyRow() {
    static const std::vector<MbPart::Cell> empty;
    return empty;
  }

  std::vector<MbPart> parts_;
  /// Pinned pending-steer marker parts (see pinAsPendingSteer). Ordered
  /// by creation; hoisted last in paintOrder().
  std::vector<int> pinnedSteerIds_;
  /// The ANCHORED results (see anchorResultAfter): result part id -> the
  /// call part id it paints under. The registry stays append-only; this
  /// map is the ONE reordering relation (the pinned-steer hoist is the
  /// other).
  std::map<int, int> resultAfterCall_;
  /// The cached paint order (see paintOrder) and its build counter.
  mutable std::vector<int> paintOrderCache_;
  mutable bool paintOrderDirty_ = true;
  mutable long long paintOrderBuilds_ = 0;
};

}  // namespace nexus

#endif  // NEXUS_TUI_TRANSCRIPT_BUFFER_H
