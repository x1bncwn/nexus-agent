// The per-target LIVE STATE (the 2026-11-15/16 child-lane parity).
//
// "One renderer, many targets": the transcript's painters read the CURRENT
// target's live state — the main's and each child lane's are SEPARATE
// copies ✓. The state owns the thinking trio, the reply row, the parked
// blocks, the markdown amortization cache, the segment clock and the
// segment TEXT.
//
// WHY THE SEGMENT TEXT LIVES HERE (the 2026-11-16 review's C1 — a
// blocker ✓): the park (collapseThinking) settles the segment the target
// streamed ✓ — the MAIN's comes from its feed ✓, a LANE's from its own
// buffer ✓. The shared painters call the park from common code ✓, so the
// park MUST read the CURRENT TARGET's text ✓ — reading the main's feed
// instead made a LANE's park clear the MAIN's live reasoning ✓ (the main
// lane's reasoning vanished mid-turn ✓).
//
// Thread safety: the UI thread owns every field (the painters run on the
// UI thread only — the worker posts the events).
#ifndef NEXUS_PAINT_TARGET_H
#define NEXUS_PAINT_TARGET_H

#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include <nexus_tui.hpp>

#include "tui/think_block.h"

namespace nexus {

using nexustui::Horizontal;
using nexustui::Paragraph;
using nexustui::StyledText;

/// A parked thinking block (the settled "∴ ± Thought" row) — it belongs to
/// ONE paint target ✓ (the main's or a lane's ✓).
struct ThinkBlock {
  std::shared_ptr<Paragraph> para;
  /// The FULL raw reasoning text (the model's own bytes — the rendered
  /// BODY is its title-stripped split, see `nexus::splitThinkTitle`).
  std::string full;
  /// The block's current header line (the settled "∴ ± Thought: …" text).
  std::string summary;
  /// The reasoning title (the header's title part; empty when the model
  /// wrote no title block).
  std::string title;
  /// The settled duration in seconds (-1 = unknown — the header omits the
  /// timer rather than painting a fake 0ms).
  float dur = -1;
  /// The block's OWN disclosure state (the "+ / -" marker and the body).
  /// `/thinking` is the MASTER: it re-syncs every block; after that the
  /// blocks may diverge (each row toggles only itself). UI state — never
  /// persisted (a replayed block starts expanded iff the master is on).
  bool expanded = false;
};

/// The live state one transcript target owns.
struct PaintLiveState {
  /// The live thinking header paragraph (the spinner line).
  std::shared_ptr<Paragraph> thinkHeaderPara;
  /// The live thinking body paragraph (the closed blocks).
  std::shared_ptr<Paragraph> thinkingPara;
  /// The live thinking tail paragraph (the active block).
  std::shared_ptr<Paragraph> thinkTailPara;
  /// The live reply body (the text only) and its gutter row.
  std::shared_ptr<Paragraph> liveReplyPara;
  std::shared_ptr<Horizontal> liveReplyRow;
  /// True once the final reply chunk overwrote the live block.
  bool liveConsumed = false;
  /// The once-per-reply park arm (the content-arrival park fires once
  /// per reply row — see the main transcript's live reply note).
  bool replyParkArmed = true;
  /// The parked thinking blocks (the settled thought rows).
  std::vector<ThinkBlock> collapsedThink;
  /// The LIVE block's own disclosure (the operator's 2026-11-22 ruling:
  /// the ACTIVE reasoning block toggles on click — the header collapses
  /// the body under it, the header brings it back).
  ///
  /// The state machine IS the field (one truth — a second raw bool would
  /// be a second truth): the master (`/thinking`) seeds and re-syncs it,
  /// the click flips it. UI state — never persisted (a replayed block
  /// starts collapsed iff the master is off).
  nexus::LiveDisclosure disclosure;
  /// The markdown amortization cache (the closed blocks render once —
  /// the cache holds their spans and the prefix already rendered).
  StyledText reasonSpansCache;
  /// The exact body prefix the cache already covers.
  std::string reasonRenderedUpTo;
  /// True when the cache grew since the last body set_styled.
  bool reasonClosedDirty = false;
  /// The per-segment clock (the header counts this segment's thinking
  /// time, not the cumulative turn).
  std::chrono::steady_clock::time_point segmentStart;
  /// THE TARGET'S OWN SEGMENT TEXT (the reasoning the park settles ✓) —
  /// the main's is copied from the feed ✓; a lane's is its own buffer ✓.
  /// The park reads and clears THIS ✓ — never the main's feed ✓ (the
  /// review's C1 ✓).
  std::string reasoning;
};

/// Take a target's segment text (the park settles it) and clear it ✓.
/// The caller's own source (the main's feed ✓) is cleared by the caller ✓
/// — this helper only ever touches the TARGET's own text ✓ (the review's
/// C1 ✓: a lane's park must never clear the main's reasoning ✓).
inline std::string takeSegmentText(PaintLiveState& live) {
  std::string rt = std::move(live.reasoning);
  live.reasoning.clear();
  return rt;
}

}  // namespace nexus

#endif  // NEXUS_PAINT_TARGET_H
