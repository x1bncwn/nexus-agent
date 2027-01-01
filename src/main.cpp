#include <atomic>
#include <chrono>
#include <nexus_tui.hpp>
#include "core/json_util.h"
#include <deque>
#include <filesystem>
#include <fstream>     // the /config browser's config + schema reads
#include <functional>
#include <iterator>    // istreambuf_iterator (the /config reads)
#include <tuple>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <csignal>
#include <cstdlib>  // getenv — NEXUS_TRACE_SCROLL (Phase 0 scroll trace)
#include <map>      // the paint target's widget -> part map

#include "agent.h"
#include "config.h"
#include "core/provider_pool.h"  // generalProviderPool — the status bar reads the CHAT pool
#include "mcp/mcp_server.h"
#include "core/logger.hpp"
#include "core/cpu_probe.hpp"
#include "core/job_notice.h"
#include "core/session_export.h"
#include "tui/theme.h"
#include "tui/mini_highlight.h"
#include "tui/clickable_paragraph.h"
#include "tui/tool_group.h"
#include "tui/mb_part.h"
#include "tui/transcript_buffer.h"
#include "tui/paint_target.h"
#include "tui/transcript_layout.h"

// The per-target live state + the parked block (src/tui/paint_target.h ✓
// — unit-pinned by tests/test_paint_target.cpp ✓).
using nexus::PaintLiveState;
using nexus::ThinkBlock;
#include "tui/lane_nav.h"
#include "tui/lane_keys.h"
#include "tui/lane_input.h"
#include "tui/lane_status.h"
#include "tui/picker_activation.h"
#include "tui/picker_close.h"
#include "tui/tap_capture.h"
#include "tui/context_gauge.h"
#include "tui/viewport_geometry.h"
#include "tui/row_anchor.h"
#include "tui/prompt_history.h"
#include "tui/think_block.h"
#include "tui/compaction_banner.h"
#include "tui/config_browser.h"   // the /config browser's pure seam (Task 6)
#include "core/config_writer.h"   // the atomic-swap save (Task 1) + the patch apply
#include "tui/child_lane_text.h"
#include "tui/live_reply_text.h"
#include "tui/status_fit.h"
#include "tui/help_text.h"

using namespace nexustui;

// Bounded, keyboard-driven list picker. nexustui's plain Dialog never maps
// fixed_width/fixed_height onto width/height (MenuDialog does it manually in
// show()); and ScrollableVertical scrolls on arrows without moving focus.
// This dialog owns selection + scroll so Up/Down/Enter/Esc always work.
class PickerDialog;

/// The open picker, if any. The app's own registered keys (Enter/Esc/arrows
/// — all pre-existing handlers) check this FIRST and route to the picker
/// when one is open; no key is ever re-registered or unregistered, so
/// nothing can be lost (the collision-erase class my earlier registration
/// approach produced: the picker's uninstall wiped the app's submit,
/// cancel, and scroll handlers — Enter/Esc/arrows dead after any picker).
std::shared_ptr<PickerDialog> g_activePicker;

class PickerDialog : public Dialog {
 public:
  std::shared_ptr<ScrollableVertical> list;
  std::vector<std::shared_ptr<Button>> rows;
  std::vector<std::function<void()>> actions;
  /// The per-row KEY handler (the picker's own event path ✓ — the dialog
  /// NEVER registers keys on the app ✓ — the collision-erase class ✓).
  /// The app routes its row keys here ("r" rename, "d" delete, "x" export
  /// ✓) with the SELECTED row's index ✓.
  std::function<void(char, int)> on_row_key;
  std::function<void()> on_close;  // fired once when the picker closes
  int selected = 0;
  /// The picker's ONE-SHOT activation state (src/tui/picker_activation.h ✓
  /// — unit-pinned ✓): the ghost Enter (the Enter that opened the picker
  /// synchronously ✓) and the exactly-once action claim ✓.
  ///
  /// SHARED: the action wrappers (wrapAction ✓) capture the state BY
  /// VALUE ✓, so a late callback never touches a dead dialog ✓.
  ///
  /// WHY THE CLAIM: nexustui dispatches the Enter key TWICE ✓ — the app's
  /// registered key first ✓ (consume=false ✓) and then the focused row's
  /// own activate path ✓ (the Button's on_event ✓) — so without the claim
  /// the action would run TWICE ✓ (the picker would pick a row, dismiss
  /// itself, and the second dispatch would fire the action again ✓).
  std::shared_ptr<nexus::PickerActivation> activation =
      std::make_shared<nexus::PickerActivation>();

  explicit PickerDialog(App *app) : Dialog(app, BorderStyle::Rounded) {}

  /// Arm the GHOST Enter (the picker was opened from inside the Enter-key
  /// handler ✓ — e.g. /theme, /sessions — so the Enter that opened it is
  /// still in flight ✓ and must be dropped ✓).
  ///
  /// A picker opened by a key that is NOT Enter (the subagent picker — the
  /// Down arrow ✓) must NOT arm it ✓: there is no ghost Enter to drop ✓,
  /// and arming it would swallow the operator's FIRST deliberate Enter ✓
  /// (the 2026-12-02 finding ✓ — the pick then rode the focused row's own
  /// activate path by accident ✓).
  void armGhostEnter() { activation->armGhostEnter(); }

  /// Wrap a pick action with the ONE-SHOT activation claim ✓.
  ///
  /// The same action runs from SEVERAL dispatch paths ✓ (the app's
  /// registered Enter key ✓, the focused row's own activate path ✓, the
  /// dialog's own event path ✓) — the claim makes it fire EXACTLY ONCE ✓
  /// per opening ✓.
  ///
  /// THE GATE LIVES IN THE HEADER ✓ (src/tui/picker_activation.h ✓ — the
  /// `wrap` factory ✓) so the unit test drives the PRODUCTION gate ✓ and
  /// not a copy of it ✓.
  ///
  /// @param action the raw action (the site's lambda ✓).
  /// @return the wrapped action ✓ (the same action, claimed ✓).
  std::function<void()> wrapAction(std::function<void()> action) {
    return nexus::PickerActivation::wrap(activation, action);
  }

  /// Register a pick action (the ONE-SHOT wrapped form ✓).
  ///
  /// The Button's on_click AND the actions vector share the SAME wrapper ✓
  /// — so whichever dispatch path fires first wins ✓ and the other is
  /// refused ✓ (nexustui dispatches the Enter TWICE ✓: the app's registered
  /// key ✓ and the focused row's own activate path ✓).
  ///
  /// @param action the raw action (the site's lambda ✓).
  /// @return the wrapped action ✓ (the caller hands it to the Button ✓).
  std::function<void()> registerPick(std::function<void()> action) {
    auto wrapped = wrapAction(action);
    actions.push_back(wrapped);
    return wrapped;
  }

  // The app's own registered keys (Enter/Esc/arrows) route through
  // g_activePicker — the dialog NEVER registers or unregisters keys.
  void open() {
    // THE LIST IS PASSIVE (the 2026-11-25 finding): the fork's App focus
    // walk gives the focus to the dialog's FIRST focusable widget ✓ —
    // the list (ScrollableVertical opts IN ✓) took it ✓ — and the walk
    // BLURS the widget the app had focused ✓ (the SELECTED row ✓) → the
    // picker opened with NO highlighted row ✓ (the same class as the app's
    // transcript container ✓ — see the transcript's own focusable=false ✓).
    // With the list passive ✓, the walk lands on the first ROW ✓ — the
    // selection is visible from the FIRST frame ✓.
    if (list) list->focusable = false;
    Dialog::open();
    g_activePicker = std::static_pointer_cast<PickerDialog>(shared_from_this());
  }

  void dismiss() {
    // THE HOOK GOES FIRST (the 2026-11-23 picker segfault): the hook is a
    // MEMBER of this dialog, and close() can DESTROY the dialog (the app's
    // dialog stack holds the last reference) → reading the member after
    // the close is a USE-AFTER-FREE: the hook's closure is freed with the
    // dialog, and the move-clone that follows copies the freed block's
    // bytes (the allocator's freelist pointers) into the new closure → the
    // hook fires with GARBAGE captures → SIGSEGV on the first dereference
    // (the gdb backtrace: `requestInputFocus` reading a null capture).
    // Taking the hook out FIRST makes it independent of the dialog's
    // lifetime ✓ (tests/test_picker_close.cpp pins the contract).
    nexus::PickerCloseHook hook = nexus::takePickerCloseHook(on_close);
    if (g_activePicker.get() == this) g_activePicker.reset();
    close();
    if (hook) hook();
  }

  /// The app's pre-existing registered key handlers call these through
  /// g_activePicker when a picker is open (arrows navigate, Enter picks,
  /// Esc dismisses). No registration happens here — the collision-erase
  /// class is structurally impossible.
  void routeUp() { if (is_open) select(selected - 1); }
  void routeDown() { if (is_open) select(selected + 1); }
  void routeEscape() { if (is_open) dismiss(); }
  /// The app's registered Enter key picks the selected row ✓.
  ///
  /// THE GHOST ENTER IS NOT CHECKED HERE ✓ (the 2026-12-03 audit): the
  /// ghost check lived in the two paths that NEVER run first — the fork
  /// dispatches the focused row's Button BEFORE the dialogs ✓, and the
  /// Button consumes the Enter ✓, so the dialog's own on_event never saw
  /// it ✓ and the armed ghost was never consumed ✓ (the first row was
  /// applied instantly ✓). The gate now lives in the WRAPPER ✓
  /// (PickerActivation::allowAction ✓), which every dispatch path goes
  /// through ✓.
  void routeEnter() {
    if (!is_open) return;
    if (selected < (int)actions.size()) actions[selected]();
  }

  void select(int i) {
    if (rows.empty()) return;
    selected = std::max(0, std::min(i, (int)rows.size() - 1));
    for (size_t k = 0; k < rows.size(); ++k)
      rows[k]->set_focus((int)k == selected);
    int vis = list && list->height > 0 ? list->height : 1;
    if (selected < list->scroll_offset) list->scroll_offset = selected;
    if (selected >= list->scroll_offset + vis)
      list->scroll_offset = selected - vis + 1;
    if (list->scroll_offset < 0) list->scroll_offset = 0;
    layout();  // re-position children for the new scroll offset
  }

  bool on_event(const Event &e) override {
    if (!is_open) return false;
    if (e.is_key_event()) {
      // THE GHOST ENTER IS NOT CHECKED HERE ✓ (the 2026-12-03 audit): this
      // dialog's on_event is the LAST dispatch step ✓ — the focused row's
      // Button consumes the Enter BEFORE this runs ✓ — so a ghost check
      // here was a check in a path that never runs first ✓ (the first row
      // was applied instantly ✓). The gate lives in the WRAPPER ✓
      // (PickerActivation::allowAction ✓).
      if (e.is_escape()) { dismiss(); return true; }
      // THE ARROWS ARE NOT HANDLED HERE ✓ (2026-11-20): the app's
      // registered keys OWN the picker's navigation ✓ (they route through
      // g_activePicker ✓). The app's ↑/↓ registrations consume the event ✓
      // (2026-11-22 — the plain arrows are the SESSION keys ✓ — one owner,
      // one move ✓) and they route the press HERE ✓ — so a branch in this
      // dialog would move the selection a SECOND time ✓ — one press, TWO
      // rows ✓.
      if (e.is_enter() && selected < (int)actions.size()) {
        actions[selected]();
        return true;
      }
      // THE ROW KEYS ✓: a plain character (no modifiers ✓) goes to the
      // app's handler with the SELECTED row's index ✓ (the nav/enter/escape
      // keys are handled above ✓ — they never reach here ✓).
      if (on_row_key && e.key > 0 && e.key < 128 && !e.ctrl && !e.alt &&
          !e.shift) {
        on_row_key(static_cast<char>(e.key), selected);
        return true;
      }
    }
    return Dialog::on_event(e);
  }
};


namespace {

// ==== Live-stream buffers ==================================================
// Mutated from the agent worker thread (via the AgentEvent sink) on every SSE
// delta; flushed into widgets by a ~80ms timer on the UI thread. No per-delta
// redraw — the timer is the coalescer.
struct TurnFeed {
  std::mutex m;
  std::string reasoning;  // folded delta.reasoning_content (thinking), this turn
  std::string content;    // folded delta.content (envelope JSON), this turn
  bool dirty = false;
};

/// A parked thinking block: the settled thought row plus its raw text.
///
/// A live tool row: the pending dot of a tool call row.
///
/// The rows belong to one paint target (the main transcript's or a child
/// lane's) — the shared painters resolve the matching row through the
/// current target.
struct ToolRowLive {
  std::shared_ptr<Label> dot;
  std::string name;
  /// The painted label (the name + the arg marquee) — the permission tint
  /// re-styles the row with it (the 2026-10-28 opencode port: a blocked
  /// command turns the warning color).
  std::string label;
  /// The label's body paragraph (the tint re-styles it in place).
  std::shared_ptr<Paragraph> body;
  bool resolved = false;
  std::shared_ptr<Widget> row;  ///< the compound row — the part key for
                                ///< the re-render when the dot recolors
  /// The NATIVE tool-call id this row was opened by (the provider's own
  /// id ✓ — empty when the provider sent none ✓). The end event pairs
  /// with ITS OWN row through it ✓ — the FIFO-by-name pairing stays the
  /// fallback for an id-less call ✓ (the 2026-11-22 bundle, Task 4 ✓).
  std::string callId;
};

/// A click-to-expand tool result: each result body keeps its payload so
/// the click handler can repaint it collapsed (the short fold) or
/// expanded (the full body).
struct ExpandableResult {
  std::shared_ptr<Horizontal> row;
  std::shared_ptr<Paragraph> body;
  agent::AgentEvent ev;
  bool expanded = false;
  int gutterWidth = 2;  ///< row's gutter cells (the toggle refits the body)
  /// The background job's id when this row launched one (the tool event's
  /// structured job id) — the row's key (the settle event carries the same
  /// id — no text matching anywhere).
  std::string jobId;
  /// The settled line, set when the job settles (the row flips to it).
  std::string settledLine;
};

/// A tool group (folding, plans/2026-12-28-tool-grouping-plan.md): a
/// run of compatible tool calls folded into ONE entry. Exploration:
/// an OWN label row ("Explored/Exploring: N reads, M searches") + every
/// call line as a child; member result bodies are never drawn. Mutation:
/// the first call's row is the header (the path on join ✓ — the count
/// lives in the body's diff sections ✓) + ONE accumulated result body;
/// joiners paint no line. The children (call rows + gaps)
/// HIDE while collapsed — the buffer's hide/show is the mechanism
/// (content height responds ✓); the label's click toggles the fold. The
/// part ids ride here — remapParts rebases them on a steer delivery ✓
/// (a group finalized before the delivery stays toggleable after it).
struct ToolGroup {
  nexus::ToolGroupKind kind = nexus::ToolGroupKind::None;
  std::string path;  ///< the group's path — the mutation same-path
                     ///< compatibility key ✓
  std::string toolName;
  int headerRowPart = -1;  ///< the header row's part id (ALWAYS visible)
  std::shared_ptr<Horizontal> headerRow;
  std::shared_ptr<ClickableParagraph> headerBody;
  int gutterWidth = 2;
  bool expanded = false;
  int count = 1;  ///< the calls in the group
  std::vector<int> childPartIds;  ///< hidden-while-collapsed part ids
  /// THE SAME-FILE FOLD ✓ — an exploration member line keyed by the read
  /// path: the line's widgets + its ×N count ✓. A same-path joiner GROWS
  /// the line instead of painting a new one ✓ (successive same-file
  /// actions fold into ONE line ✓).
  struct MemberLine {
    int part = -1;
    int count = 1;
    std::shared_ptr<Horizontal> row;
    std::shared_ptr<ClickableParagraph> body;
    int gutterWidth = 2;
    std::string name;     ///< the display name (the label rebuild ✓)
    std::string marquee;  ///< the first call's marquee ✓
  };
  std::map<std::string, MemberLine> memberLines;  ///< read path → line ✓
  std::map<std::string, int> callRowParts;  ///< native call id → call row part
  int lastPaintPart = -1;  ///< the group's newest painted part (adjacency)
  /// Per-tool call counts (FIRST-SEEN order ✓ — the label's shape:
  /// "3 reads, 1 search").
  std::vector<std::pair<std::string, int>> toolCounts;
  /// Calls whose results have NOT joined yet — the label's
  /// Exploring/Explored state ✓ (0 = every result arrived ✓).
  int pendingResults = 0;
  /// The mutation group's SINGLE accumulated result body — the member
  /// results joined, rendered through ONE ↳ row ✓. Joiners paint no
  /// call line ✓.
  std::string resultText;
  /// The member results in arrival order ✓ — the fold's single body is
  /// rebuilt from them on every arrival: at count 1 the body IS the
  /// member's own result ✓; from two on, ONE synthesized summary heads
  /// the joined diff portions ✓.
  std::vector<std::string> memberResults;
  int bodyPart = -1;         ///< the body row's part id ✓
  int bodyExpandIdx = -1;    ///< the body's expandables index ✓
};

/// One paint target: the parts buffer plus the per-target state the
/// transcript's painters read (the 2026-11-15 parity plan, step 1).
///
/// The painters (appendPara, gapBeforeBlockRow, addGutterRow,
/// addAgentRow, renderToolEvent, collapseThinking, the result toggle)
/// read the current target instead of closing over the main transcript's
/// state — no signature churn.
///
/// The main's target holds the main's state verbatim (the refactor is
/// behavior-preserving by construction). A child lane's target holds
/// the lane's own buffer, map, rows and live state.
///
/// Thread safety: the UI thread owns the target and everything it
/// points at (the painters run on the UI thread only).
struct PaintTarget {
  /// The render truth (the parts registry) — the target owns it: the
  /// main's registry and a lane's registry are the SAME KIND of thing.
  nexus::TranscriptBuffer parts;
  /// The app-level widget to part id map (the re-render signal's key).
  std::map<std::shared_ptr<Widget>, int> widgetToPart;
  /// The target's row widgets in paint order (the gap rule, the resize
  /// refit and the expand-toggle anchor read it). The transcript widget
  /// does NOT own the rows — the target does — so a lane's rows are the
  /// same kind of thing as the main's.
  std::vector<std::shared_ptr<Widget>> rows;
  /// The live tool rows (the dots).
  std::vector<ToolRowLive> liveRows;
  /// The click-to-expand tool results.
  std::vector<ExpandableResult> expandables;
  /// The live job id to the expandable result index.
  std::map<std::string, size_t> jobRows;
  /// The tool-call id → the CALL row's part ids (FIFO per id ✓ — a
  /// repeated id still pairs in order ✓).
  ///
  /// The pair is the NATIVE call id (the provider's own ✓ — never prose
  /// matching ✓): the result row is anchored under ITS OWN call row
  /// through it ✓ (the 2026-11-22 bundle, Task 4 ✓ — two same-round
  /// calls must not share a result row ✓).
  std::map<std::string, std::deque<int>> callParts;
  /// The tool groups (opencode-style folding): EVERY group ever opened on
  /// this target (the headers stay toggleable after the run closes ✓) +
  /// the CURRENT open group (null when no compatible call is painting).
  std::vector<std::shared_ptr<ToolGroup>> groups;
  std::shared_ptr<ToolGroup> openGroup;
  /// The recorder (which session the rows belong to).
  std::function<void(const std::string&, const rapidjson::Value&)> record;
  /// The target's VIEW stores (the scroll offset + the tail-follow flag ✓
  /// — the main's are the transcript's scroll_offset + followTail ✓; a
  /// lane's are its own ✓). The result toggle anchors against the OWNER's
  /// ✓ (the review's I2 ✓).
  int* scrollOffset = nullptr;
  bool* follow = nullptr;
  /// The per-target live state (the thinking trio, the reply row, the
  /// collapsed blocks, the amortization cache, the segment clock).
  PaintLiveState live;
  /// The compaction banner rows (opencode parity, the 2026-12-13 live
  /// audit): each banner's row + its usage counts, so a RESIZE can
  /// rebuild the rule to the new width (the rule's length IS the width —
  /// a stale rule would leave the banner short ✓).
  std::vector<std::pair<std::shared_ptr<Horizontal>,
                        std::pair<long long, long long>>>
      compactionBanners;

  /// Register a part for an appended row (the creator hook).
  int appendPart(const std::shared_ptr<Widget>& w) {
    const int id = parts.appendPart();
    widgetToPart[w] = id;
    return id;
  }
  /// The part for a widget, or -1 when untracked. Compound-child
  /// resolution: a gutter row's body maps to its parent part.
  int partOf(const std::shared_ptr<Widget>& w) const {
    auto it = widgetToPart.find(w);
    if (it != widgetToPart.end()) return it->second;
    for (const auto& [rowWidget, id] : widgetToPart) {
      if (auto cont = std::dynamic_pointer_cast<Container>(rowWidget)) {
        for (const auto& child : cont->get_children())
          if (child == w) return id;
      }
    }
    return -1;
  }
  /// Mark the part owning the widget dirty — the re-render signal.
  void markDirty(const std::shared_ptr<Widget>& w) {
    const int id = partOf(w);
    if (id >= 0) parts.part(id).markDirty();
  }
  /// Rebase the widget to part map onto a reordered registry (the steer
  /// delivery reconciliation).
  void remapParts(const std::vector<int>& remap) {
    for (auto& [w, id] : widgetToPart) {
      if (id >= 0 && id < (int)remap.size()) id = remap[(size_t)id];
    }
    // The group state rides part ids too ✓ — rebase them (a group
    // finalized before a steer delivery stays toggleable after it ✓).
    auto fix = [&remap](int& id) {
      if (id >= 0 && id < (int)remap.size()) id = remap[(size_t)id];
    };
    for (auto& g : groups) {
      fix(g->headerRowPart);
      fix(g->lastPaintPart);
      fix(g->bodyPart);
      for (auto& pid : g->childPartIds) fix(pid);
      for (auto& [cid, pid] : g->callRowParts) fix(pid);
      for (auto& [mpath, ml] : g->memberLines) fix(ml.part);
    }
  }
  /// Append a row widget (the target's row list IS the row order).
  void addRow(const std::shared_ptr<Widget>& w) { rows.push_back(w); }
  /// Drop every row, part and per-row table (a session switch). The live
  /// state is reset by the caller (it owns the hooks).
  void clearRows() {
    parts.clearParts();
    widgetToPart.clear();
    rows.clear();
    liveRows.clear();
    expandables.clear();
    jobRows.clear();
    callParts.clear();
    compactionBanners.clear();
    groups.clear();
    openGroup.reset();
  }
};

/// The CURRENT paint target — the painters read it (the 2026-11-15 parity
/// plan's decision: the target is a POINTER, not a parameter — no painter
/// signature changes). The main's target is the default; a lane's target
/// is swapped in for the duration of that lane's event and restored after
/// (the swap is SCOPED and the UI thread owns both — a lane's rows can
/// never land in the main's buffer).
PaintTarget* curTarget = nullptr;

// Width-fitted paragraph height — Paragraph has no auto-height, and
// ScrollableVertical flex-distributes container height across unfixed
// children, so every transcript line MUST have its wrapped height pinned or
// the transcript collapses weirdly (few long flex rows / clipped text).
void fitParagraph(std::shared_ptr<Paragraph> p, int width) {
  if (!p) return;
  int w = width > 4 ? width : 100;
  // The paragraph's OWN incremental line count (2026-12-02): the old
  // wrap_text_static here was a SECOND full wrap of the same text per
  // paint, outside the render layout cache — the streaming reasoning
  // body paid it on every delta. line_count() uses the same wrap
  // settings (preserve_whitespace + the indent fields, both read off the
  // paragraph) and is append-incremental, so measurement and paint share
  // one O(delta) path instead of two O(body) ones. A shrink or a layout
  // change falls back to a full wrap, exactly like the render.
  p->fixed_height = std::max(1, p->line_count(w));
}

StyledText dimStyled(const std::string& text) {
  return StyledText().colored(text, Theme::current().input_placeholder);
}

// Right-pinned status bar, no vendored patch: the section at `fillIdx`
// absorbs whatever width remains after the others, recomputed at every
// paint so resizes/stale pre-layout widths can't desync it. The wide
// filler naturally frames the gap with the "│" separator on both sides.
class PinnedStatusBar : public StatusBar {
 public:
  size_t fillIdx = 0;
  /// The live-section updater (the subagent affordance): called at RENDER
  /// time, so the running-children count and the focused-lane segment
  /// never lag behind the bar.
  std::function<void(StatusBar&)> beforeRender;
  void render(Buffer& b) override {
    if (beforeRender) beforeRender(*this);
    if (width > 0 && fillIdx < sections.size()) {
      auto dispW = [](const StyledText& st) {
        int w = 0;
        for (const auto& ci :
             TextHelper::prepare_text_for_render(st.plain_text()))
          w += std::max(1, ci.display_width);
        return w;
      };
      int sepW = 0;
      for (const auto& sc : TextHelper::prepare_text_for_render(separator))
        sepW += sc.display_width;
      int used = (int)(sections.size() - 1) * sepW;  // a "│" per gap
      for (size_t i = 0; i < sections.size(); ++i) {
        if (i == fillIdx) continue;
        used += sections[i].fixed_width > 0
                    ? sections[i].fixed_width
                    : dispW(sections[i].styled_content);
      }
      const int fill = width - used;
      sections[fillIdx].fixed_width = fill > 0 ? fill : 0;
    }
    StatusBar::render(b);
  }
};

// Tail-following transcript: App::post callbacks run BEFORE the relayout,
// so pinning scroll inside them used a stale content_height — the old 80ms
// timer masked this by re-pinning forever. Pinning at LAYOUT time is exact.
// ClickableParagraph (transcript tool-result click-to-expand) lives in
// tui/clickable_paragraph.h — extracted so the press/release state machine
// is unit-pinned (tests/test_clickable_paragraph.cpp).

/// Phase 0 scroll diagnostics (plans/2026-10-13-scroll-stability-design.md):
/// env-gated (NEXUS_TRACE_SCROLL) DEBUG trace at every viewport-affecting
/// site — pin moves/skips, drag clamps, follow re-derivation, tail
/// visible-flips, segment parks, steer appends, follow re-arms. Hot sites
/// (pin/drag) are CHANGE-GATED so a live stream doesn't flood the log;
/// steady-state silence is itself evidence. Zero cost when the env var is
/// unset (one cached getenv). All callers are UI-thread.
void traceScroll(const std::string& msg) {
  static const bool on = std::getenv("NEXUS_TRACE_SCROLL") != nullptr;
  if (on) Logger::log(msg, Logger::DEBUG, "scroll");
}

class TailScroll : public ScrollableVertical {
 public:
  // Follow-tail policy (the UI's followTail flag); false = user scrolled
  // away, and the pin must not fight them.
  std::function<bool()> follow = [] { return true; };
  // Called by the drag handler when the user touch-scrolls (breaks follow).
  std::function<void()> on_manual_scroll = [] {};
  /// PHASE 1: explicit-gesture re-arm (bottom-release). TailScroll calls
  /// this on a drag that ends at the bottom — the only drag-side path
  /// allowed to re-arm follow. Default no-op so the widget stays standalone.
  std::function<void()> on_rearm = [] {};
  // TOUCH DRAG-TO-SCROLL (2026-09-22): with the soft keyboard hidden the
  // terminal forwards finger-drags as mouse drag events — nothing else in
  // the app scrolls on drag (wheel keys only). A press anchors y; each
  // drag scrolls by the vertical delta (natural touch direction: finger
  // up = content up). Drag = manual scroll: breaks follow while active.
  int drag_anchor_y_ = -1;
  /// Did the CURRENT press->release gesture actually MOVE (a drag)?
  ///
  /// The bottom-release re-arm is a DRAG gesture ✓ — a plain CLICK is not
  /// ✓ (the 2026-11-24 live proof: the click that expanded a parked
  /// reasoning block anchored the view on the block's top ✓ — the
  /// release then re-armed the follow against a STALE tail ✓ — the pin
  /// yanked the view to the new end ✓ and the block's header scrolled
  /// out of sight ✓). The gate is PURE ✓
  /// (`nexus::releaseRearmsFollow` ✓ — src/tui/viewport_geometry.h ✓ —
  /// unit-pinned ✓ — tests/test_viewport_geometry.cpp ✓).
  bool dragMoved_ = false;

  /// THE TAP CAPTURE (the 2026-11-23 live proof): the widget that consumed
  /// the PRESS, with its geometry at that moment.
  ///
  /// WHY: a streaming row MOVES between the press and the release — the
  /// tail re-pins under the growing content — so the CONTENT position under
  /// the finger changes and the release would map to a DIFFERENT part: the
  /// tapped widget never sees its release and the tap is LOST (the live
  /// reasoning block expanded but never collapsed). The capture routes the
  /// release to the widget that took the press, with its press-time
  /// geometry restored — the widget-local anchor then measures the
  /// FINGER's drift only ✓ (src/tui/tap_capture.h ✓).
  nexus::TapCapture tapCapture_;

    // ---- MESSAGEBUFFER — THE transcript path (the 2026-10-15 ruling,
    // single-path since 2026-10-17: the offscreen machinery and the
    // legacy widget-tree walk are DELETED; the phone pass verified the
    // buffer path) ----------------------------------------------------------
   // The TranscriptBuffer IS the data model: parts own their format-
   // engine widgets (render-once into per-part buffers, 1:1 cell
   // readback); render() is a window read + blit. layout() sets
   // content_height from the parts (+2 = the permanent blank window
   // under the content) and pins the tail THERE — layout precedes render
   // in the frame, so the pin never sees a stale height.
   /// THE MAIN TRANSCRIPT'S PARTS BUFFER (the 2026-11-16 parity step 1):
   /// the buffer lives in the MAIN's paint target — the SINGLE SOURCE OF
   /// TRUTH for the rows. The widget tree's child list was the
   /// DUPLICATION this removes: the transcript's layout, render and event
   /// walk all read the PARTS, never the children (the children's geometry
   /// is never assigned — layout() is fully overridden). The transcript
   /// widget POINTS at the main target's buffer.
   nexus::TranscriptBuffer* mainParts_ = nullptr;
   /// Point the transcript at the main's parts buffer (the app wires it
   /// once the main target exists).
   void setMainParts(nexus::TranscriptBuffer* p) { mainParts_ = p; }

    /// The ACTIVE render lane (the 2026-10-26 plan, Tasks 3-4): the
    /// main transcript by default, or a child lane's parts while the
    /// operator has navigated into it. Render, layout, and the mouse
    /// walk all read the active lane; each lane carries its own scroll
    /// offset (the main lane's is scroll_offset) so a focus swap
    /// restores the previous view EXACTLY. The steer pin lives in the
    /// MAIN buffer only (children never steer).
    nexus::TranscriptBuffer* activeParts_ = nullptr;
    /// The active lane's scroll offset. It points at the MAIN lane's own
    /// `scroll_offset` until a child lane is focused — the pointer is
    /// NEVER null (the first render reads it).
    int* activeOffset_ = &scroll_offset;
    /// Point the render at `parts` (null = back to the main lane). The
    /// offsets swap through the stores so each view survives round
    /// trips. UI-thread only.
    void setActiveLane(nexus::TranscriptBuffer* parts, int* offsetStore) {
      activeParts_ = parts;
      activeOffset_ = offsetStore ? offsetStore : &scroll_offset;
    }
    /// The active lane's parts (never null — defaults to the main).
    nexus::TranscriptBuffer& activeBuf() {
      return activeParts_ ? *activeParts_ : *mainParts_;
    }
    /// The active lane's scroll offset (the main lane's until a child
    /// lane is focused).
    int& activeOffset() {
      return activeOffset_ ? *activeOffset_ : scroll_offset;
    }

    /// Render override: the single path — styled window read + blit.
   void render(Buffer& buffer) override {
    if (width > 0) {
      // NO formatAll HERE: styledWindowRows() formats the buffer itself
      // (the window read is the only consumer of the formatted rows),
      // and layout() already formatted it for content_height. The third
      // format pass per frame was pure repetition.
      // tailOffset() is the SAME formula the pin uses — the +1 window
      // keeps the content's last row one row above the input line.
      buffer.push_clip({x, y, width, height});
      const int maxOff = tailOffset();
      const int soff = std::max(0, std::min(activeOffset(), maxOff));
      auto rows = [&] {
        cpu_probe::ScopeProbe p("styledWindowRows");
        return activeBuf().styledWindowRows(soff, height, width);
      }();
      for (int row = 0; row < height; ++row) {
        const int ly = y + row;
        int col = 0;
        if (row < (int)rows.size()) {
          // The window read returns VIEWS into the parts' own cached
          // rows — the paint reads them in place (no per-cell copy).
          for (const auto& cell : *rows[(size_t)row]) {
            if (col >= width) break;
            Cell c;
            c.content = cell.content;
            // FG: default spans resolve against the theme foreground (the
            // Paragraph contract — text must never vanish).
            // BG: DEFAULT STAYS DEFAULT — the transcript rides the
            // TERMINAL's own background (operator ruling 2026-10-18: no
            // panel bg for transcript rows); only EXPLICIT bgs paint
            // (the you-line band, tool rows, error bands — the engine's
            // readback carries them as real colors).
            c.fg_color = cell.fg.is_default
                             ? fg_color.resolve(Theme::current().foreground)
                             : cell.fg;
            c.bg_color = cell.bg;
            c.bold = cell.bold;
            buffer.set(x + col, ly, c);
            if (cell.width == 2 && col + 1 < width) {
              Cell skip;
              skip.bg_color = cell.bg;
              buffer.set(x + col + 1, ly, skip);
              ++col;
            }
            ++col;
          }
        }
        for (; col < width; ++col) {
          Cell blank;
          buffer.set(x + col, ly, blank);
        }
      }
      buffer.pop_clip();
      return;
    }
  }

  bool on_event(const Event& e) override {
    if (e.is_mouse_event()) {
      // ---- MBUF mouse routing: the parts are the layout truth (the child
      // tree's geometry is stale — layout() never assigns it on this
      // path), so map the event's CONTENT position to its part and
      // forward with the widget placed at its on-screen position (the
      // geometry the tree's layout would have assigned). The
      // ClickableParagraph tap machine then runs on real coordinates —
      // tap-to-expand works by construction. Consumed events still fall
      // through the drag/anchor branches below (press anchor + release
      // re-arm are container-level side effects, exactly like the tree
      // path's combined dispatch).
      bool mbufConsumed = false;
      // FORWARD ONLY PRESS + RELEASE to part widgets (tap-to-expand's
      // state machine needs them). DRAGS and MOTION are SCROLL intent —
      // the container owns them. Forwarding drags let any part widget
      // that returns true eat the event before the drag branch below
      // could run (the live report: "have to PageUp before drag-scroll
      // works" — the press anchored, the drag was consumed by the part,
      // and the pin snapped back every frame).
      const bool isPress = e.mouse_left() && !e.mouse_motion();
      const bool isRelease = e.mouse_release();
      // THE RELEASE GOES TO THE CAPTURED WIDGET (the tap capture ✓): the
      // content moved under the finger (the streaming tail re-pinned), so
      // the content-position mapping would hand the release to a DIFFERENT
      // part and the tap would be lost ✓. The captured widget is routed to
      // with its PRESS-time geometry ✓ — the finger's drift only ✓.
      if (isRelease && tapCapture_.armed()) {
        mbufConsumed = tapCapture_.withPressGeometry(
            [&](const std::shared_ptr<nexustui::Widget>& w) {
              return w->on_event(e);
            });
        tapCapture_.clear();
        // NO early return: the container's own release side effects (the
        // drag anchor reset + the bottom-release re-arm) still run ✓.
      } else if (!e.mouse_wheel() && (isPress || isRelease) &&
                 e.x >= x && e.x < x + width &&
                 e.y >= y && e.y < y + height) {
        const int cy = activeOffset() + (e.y - y);
        int walked = 0;
        // Paint-order walk (pinned steer markers hoisted last) — the
        // mouse mapping must agree with the window read, never with the
        // raw registry order (a click in the pinned rows would hit the
        // part that PAINTS there). SNAPSHOT the order: the cached vector
        // is invalidated by a registry mutation, and the widget callback
        // below runs app code.
        const std::vector<int> order = activeBuf().paintOrder();
        for (int id : order) {
          auto& p = activeBuf().part(id);
          if (!p.effectiveVisible()) continue;
          const int h = p.contentHeight();
          if (cy >= walked && cy < walked + h && p.widget) {
            p.widget->x = x;
            p.widget->y = y + (walked - activeOffset());
            p.widget->width = width;
            p.widget->height = h;
            if (auto cont =
                std::dynamic_pointer_cast<nexustui::Container>(p.widget))
              cont->layout();  // compound rows: children at real geometry
            mbufConsumed = p.widget->on_event(e);
            // THE PRESS CAPTURE (the tap capture ✓): the widget that took
            // the press OWNS the release — the content may move under the
            // finger before it comes ✓ (the streaming tail re-pins).
            if (isPress && mbufConsumed && p.widget) {
              tapCapture_.capture(p.widget, p.widget->x, p.widget->y);
            }
            break;
          }
          walked += h;
        }
      }
      if (e.mouse_left() && !e.mouse_motion()) {
        drag_anchor_y_ = e.y;
        dragMoved_ = false;  // a fresh gesture: the drag flag starts clean
      } else if (e.mouse_drag() && drag_anchor_y_ >= 0) {
        int dy = e.y - drag_anchor_y_;
        drag_anchor_y_ = e.y;
        if (dy != 0) {
          dragMoved_ = true;  // the gesture MOVED — a drag, not a click
          // PHASE 1 CLAMP UNIFICATION: the drag clamp uses the SAME tail
          // formula as the pin (tailOffset), so a following user's pinned
          // position is always INSIDE the drag's legal range — the pty
          // evidence measured drag clamp maxScroll=6 vs pin target=8 (the
          // +2 blank-row window), meaning a one-row drag SNAPPED 2 rows.
          // Unifying keeps the +2 window (the deliberate blank-under-content
          // design) while killing the disagreement.
          int maxScroll = tailOffset();
          int next = activeOffset() - dy;
          if (next < 0) next = 0;
          if (next > maxScroll) next = maxScroll;
          if (next != activeOffset()) {
            // Phase 0: the clamp disagreement is on trial — log BOTH the
            // drag clamp AND the pin target so any +2 window gap shows.
            traceScroll("drag: dy=" + std::to_string(dy) +
                        " offset " + std::to_string(activeOffset()) +
                        " -> " + std::to_string(next) +
                        " (drag clamp maxScroll=" +
                        std::to_string(maxScroll) +
                        ", pin target=" + std::to_string(tailOffset()) +
                        ")");
            activeOffset() = next;
            on_manual_scroll();  // user drag = manual: break tail-follow
            return true;
          }
          return true;
        }
        return true;
      } else if (e.mouse_release()) {
        drag_anchor_y_ = -1;
        // PHASE 1 BOTTOM-RELEASE RE-ARM: dragging TO the bottom and
        // releasing is an explicit "take me to the tail" gesture — the one
        // drag-side path allowed to re-arm follow (clears the sticky hold).
        //
        // THE GESTURE MUST BE A DRAG ✓ (the 2026-11-24 live proof ✓ — the
        // gate is PURE ✓ — `nexus::releaseRearmsFollow` ✓): a plain CLICK
        // is not "take me to the tail" ✓ — and the click's own side effect
        // (the toggle's row anchor ✓) moves the offset ✓ — against the
        // STALE tail (the layout has not run since the expansion ✓) the
        // offset reads as "at the bottom" ✓ → the re-arm fired ✓ → the
        // pin yanked the view to the new end ✓ → the toggled row's header
        // scrolled out of sight ✓.
        if (nexus::releaseRearmsFollow(dragMoved_, activeOffset(),
                                       tailOffset())) {
          traceScroll("drag-release at bottom: explicit re-arm");
          on_rearm();
        }
        dragMoved_ = false;
      }
      // MBUF: non-wheel mouse events never reach the base's child walk —
      // the tree's geometry is stale under the buffer path (a stale-
      // positioned child could consume presses meant for empty space).
      if (!e.mouse_wheel()) return mbufConsumed;
      // THE WHEEL MOVES THE ACTIVE VIEW (the 2026-11-20 lane view).
      //
      // THE BUG THIS FIXES: the wheel used to fall through to
      // `ScrollableVertical::on_event`, which writes the BASE class's own
      // `scroll_offset` — the MAIN's offset. With a child lane focused the
      // wheel scrolled the main's HIDDEN offset and the lane did not move
      // at all (the lane's own offset was untouched).
      //
      // The new offset is computed from the ACTIVE view's own offset and
      // clamped to the PIN target (the same target the pin uses — the
      // library's own clamp stopped one row short, which showed up as a
      // one-row snap when the user scrolled to the bottom).
      //
      // The base class must NEVER see a wheel event here (it would write
      // its own offset behind our back) — so the wheel is handled here and
      // never delegated.
      const bool wheelUp = e.mouse_wheel_up();
      const bool overTranscript = (e.x >= x && e.x < x + width &&
                                   e.y >= y && e.y < y + height);
      if (overTranscript) {
        const int next = nexus::wheelOffset(activeOffset(), wheelUp ? -1 : 1,
                                            content_height, height);
        if (next != activeOffset()) {
          activeOffset() = next;
          // WHEEL = manual scroll: break tail-follow (the live report:
          // "have to PageUp before wheel works after turn close" — the
          // position re-derivation is delta-driven and dead after
          // BusyChanged "0").
          on_manual_scroll();
          return true;  // consumed here — the base must not touch its offset
        }
      }
      // NO MOVEMENT (already at the top / at the tail): today's side
      // effects survive — a wheel-up breaks the follow, and a wheel-down
      // within 1 row of the tail is the explicit bottom-release gesture.
      if (wheelUp) {
        on_manual_scroll();
      } else if (activeOffset() >= tailOffset() - 1) {
        on_rearm();
      }
      return false;
    }
    return ScrollableVertical::on_event(e);
  }
  // Pin target: the bottom content row sits one row above the viewport's
  // last line (permanent blank under the content — it never presses
  // against the input row); 0 when everything fits. SINGLE SOURCE OF
  // TRUTH — scrollTail() calls pinTail() too, so the layout-time pin and
  // the callback-time pin can never disagree (two different formulas
  // toggling the offset by ±1 every frame was the scroll bounce).
  int tailOffset() const {
    // THE ONE PIN TARGET (the pure arithmetic: src/tui/viewport_geometry.h
    // ✓ — unit-pinned ✓): the pin, the clamp, the drag and the wheel all
    // read it, so they can never disagree by a row (the scroll bounce).
    return nexus::tailOffsetFor(content_height, height);
  }
  void pinTail() {
    if (follow() && height > 0) {
      const int target = tailOffset();
      if (activeOffset() != target) {
        // CHANGE-GATED: a pin that MOVES the viewport is the bounce signal;
        // identical re-pins (every layout frame while streaming) stay silent.
        traceScroll("pin: MOVE offset " + std::to_string(activeOffset()) +
                    " -> " + std::to_string(target) +
                    " (content_height=" +
                    std::to_string(content_height) + ", height=" +
                    std::to_string(height) + ")");
        activeOffset() = target;
      }
    } else if (!follow()) {
      // Manual-scroll hold: trace TARGET DRIFT under the user, not the
      // per-frame skip (a resize/stream growth moving the target while
      // held is the snap-back precondition — Issue 1 evidence).
      const int target = tailOffset();
      if (target != last_pin_trace_target_) {
        traceScroll("pin: SKIP (manual) offset=" +
                    std::to_string(activeOffset()) + ", target=" +
                    std::to_string(target) +
                    " (drifted under manual hold)");
        last_pin_trace_target_ = target;
      }
    }
  }
  /// Phase 0 trace dedup for the manual-hold SKIP branch (not behavior).
  int last_pin_trace_target_ = -1000000000;

  void layout() override {
    /// THE single path: the PARTS are the layout truth (the child tree's
    // geometry is stale — layout() never assigns it). content_height
    // comes from the part registry (+2 = the permanent blank window
    // under the content, the same contract the pin implements) and the
    // pin runs HERE — layout() precedes render() in the frame, so the
    // pin sees the current height instead of a one-frame-stale value
    // (the "transcript not auto-scrolling" live report: the deleted
    // legacy branches derived content_height from the stale widget
    // tree and the render-time recompute came too late for the pin).
    if (width > 0) {
      {
        cpu_probe::ScopeProbe p("formatAll_layout");
        activeBuf().formatAll(width);
      }
      // NO +2 here: the blank window is tailOffset()'s job (its formula
      // is content_height - height + 2) — adding it here too compounded
      // to 4 blank rows under the content (the operator's "too much
      // padding" report). content_height is the REAL content height.
      {
        cpu_probe::ScopeProbe p("contentHeight");
        content_height = activeBuf().contentHeight();
      }
      pinTail();
      return;
    }
  }
};

/// THE LANE'S LIVE TAIL (2026-11-14 — the operator's directive: "buffering
/// and only rendering live tail per delta" ✓).
///
/// The lane accumulates the child's whole stream ✓ (the buffer ✓ — the
/// settle renders it in full ✓) and the LIVE view shows its TAIL ✓ (the
/// same tail-retention model as the shell tool's streams ✓ and the job
/// registry's ring ✓).
///
/// WHY: re-rendering the WHOLE accumulated text per delta is O(n²) ✓ —
/// the operator's live report: two subagents → 45%+ CPU and a hung UI ✓.
/// A bounded tail makes every delta's render O(1) ✓ (the window ✓).
}  // namespace

// nexus-agent entry point: load config, start the Agent core, run the TUI.
// All widget mutation happens on the main thread; agent events arrive via
// App::post from the worker thread (nexustui guarantees thread-safe post).
// The look comes from nexus::themeFromName(cfg.theme) (src/tui/theme.h) —
// data, not a hardcoded block — and can be switched live with `/theme`.
// SIGTERM trampoline for serve mode: McpServer::setStopRequested is
// async-signal-safe (volatile sig_atomic_t store).
static mcp::McpServer* g_mcpServe = nullptr;
static void mcpServeTermHandler(int) {
  if (g_mcpServe) g_mcpServe->setStopRequested();
}

int main(int argc, char** argv) {
  Logger::log("nexus-agent starting", Logger::INFO, "main");
  if (cpu_probe::enabled())
    Logger::log("cpu_probe enabled", Logger::INFO, "cpu_probe");

  // --- CLI args -------------------------------------------------------------
  // --config PATH: load an alternate base config (default ./config.json with
  //   ./config.local.json overlay). Needed for test rigs pointing the app at a
  //   fake provider.
  // --session NAME / --session=NAME: use (and create if new) a named session.
  // --resume / -c/--continue: resume the most-recently-used session.
  std::vector<std::string> argsView(argv + 1, argv + argc);
  std::string sessionArg;
  bool resumeLast = false;
  std::string configPath = "config.json";
  std::string configOverlay = "config.local.json";
  bool serveMode = false;
  for (size_t i = 0; i < argsView.size(); ++i) {
    const std::string& a = argsView[i];
    if (a == "--session" && i + 1 < argsView.size()) {
      sessionArg = argsView[++i];
    } else if (a.rfind("--session=", 0) == 0) {
      sessionArg = a.substr(10);
    } else if (a == "--resume" || a == "-c" || a == "--continue") {
      resumeLast = true;
    } else if (a == "--config" && i + 1 < argsView.size()) {
      configPath = argsView[++i];
      // If the base path is custom, the overlay defaults to "<base>.local.json"
      // unless explicitly given.
      configOverlay = configPath + ".local.json";
    } else if (a.rfind("--config=", 0) == 0) {
      configPath = a.substr(9);
      configOverlay = configPath + ".local.json";
    } else if (a == "--mcp-serve") {
      serveMode = true;
    }
  }

  // --- MCP serve mode (Stage 1 outbound, plans/2026-09-30-mcp-bridge-*
  // design.md) ----------------------------------------------------------
  // Speak the Model Context Protocol over stdio instead of booting the
  // TUI/actor: same dlopen tool path, curated surface (mcp.expose), NO
  // LLM client, NO API keys on this path. stdout carries only protocol
  // ndjson; diagnostics go to the per-run log. Serial loop; the spawning
  // client owns the process group (SIGINT ignored, stdin EOF is the primary
  // shutdown; SIGTERM is honored at the next line boundary).
  //
  // MEMORY ON THIS PATH (2026-11-01): the serve mode opens the SAME SQLite
  // store the TUI writes (db_path from config) and hands the shared
  // ContextManager to the plugins via the ABI setter — the `remember` tool
  // reads/writes the agent_memory KV (the global "main" scope + the
  // session-scoped scopes the model names). SQLite is the concurrency
  // boundary (2 writers: the TUI and a spawned serve instance;
  // busy_timeout already set in ContextManager).
  //
  // (`history` was REMOVED — the operator's 2026-12-07 ruling: the tool was
  // never used, the model had no way to reach it in practice, and it was
  // the crash trigger. The transcript is read through the resume/replay
  // path and the `subagent` status surface, not through a DB query tool.)
  if (serveMode) {
    signal(SIGINT, SIG_IGN);
    agent::Config mcfg;
    if (!agent::loadConfig(configPath, configOverlay, mcfg)) {
      Logger::log("config invalid; serve mode refused", Logger::ERROR,
                  "main");
      return 1;
    }
    auto serveCtx = std::make_shared<nexus::ContextManager>(mcfg.dbPath);
    if (!serveCtx->ok()) {
      Logger::log("mcp serve mode: database '" + mcfg.dbPath +
                      "' failed to open — memory will report unavailable",
                  Logger::WARN, "mcp");
    }
    auto tm = std::make_shared<nexus::ToolManager>();
    tm->setPluginLibDir(mcfg.toolsLibDir);
    const auto serveReport =
        tm->loadFromFile(mcfg.toolsConfigPath, /*force=*/true);
    if (!serveReport.ok) {
      Logger::log("tools manifest load failed; serve mode refused",
                  Logger::ERROR, "main");
      return 1;
    }
    tm->setContextManager(serveCtx);
    if (!serveReport.failedNames.empty()) {
      // Not fatal — the surface filter already hides unloadable tools —
      // but a half-broken tools/lib must be loud in the log.
      std::string failed;
      for (const auto& n : serveReport.failedNames) failed += " " + n;
      Logger::log("mcp serve mode: " +
                      std::to_string(serveReport.failedNames.size()) +
                      " plugin(s) failed to load:" + failed,
                  Logger::WARN, "mcp");
    }
    mcp::McpServer server(tm, mcfg.mcpExpose);
    // (The "newest session" override that used to live here is GONE with the
    // `history` tool — it existed only so an external client's bare
    // history{action:"recent"} would read the live transcript. No tool
    // declares a `session` schema property any more, so the ToolManager's
    // session auto-inject has nothing to fill.)
    g_mcpServe = &server;
    signal(SIGTERM, mcpServeTermHandler);
    Logger::log("mcp serve mode: " +
                    std::to_string(tm->getToolsJson(false).Size()) +
                    " tools available; surface per mcp.expose",
                Logger::INFO, "mcp");
    return server.run(std::cin, std::cout);
  }

  agent::Config cfg;
  if (!agent::loadConfig(configPath, configOverlay, cfg)) {
    Logger::log("config invalid — copy config.example.json to config.json "
                "and fill in providers",
                Logger::ERROR, "main");
    return 1;
  }

  // Session resolution happens BEFORE the agent locks the DB — the session id
  // decides conversation-history reads in generate() and every remember write.
  {
    nexus::ContextManager ctx(cfg.dbPath);
    if (!sessionArg.empty()) {
      // --session NAME
    } else if (resumeLast) {
      auto sessions = ctx.listSessions();
      if (!sessions.empty()) {
        sessionArg = sessions.front().id;
      }
    }
  }

  Theme::set_theme(nexus::themeFromName(cfg.theme));
  App app;
  // Single-keyboard-consumer app (opencode `autoFocus: false` pattern):
  // the Input is the ONLY keyboard consumer — taps must never move or
  // clear focus. Tap-to-expand, scrolling, dialogs all work; typing
  // always lands in the input.
  app.focus_on_click = false;  // taps never steal Input focus

  // --- agent core (constructed before the TUI so the status bar can read it) --
  agent::Agent agent(cfg);
  if (!sessionArg.empty()) {
    agent.startWithSession(sessionArg);  // --session / --resume resolved above
  }

  auto root = std::make_shared<Vertical>();

  // === main row: conversation only ===========================================
  // File-tree sidebar REMOVED (2026-09-22): 28 columns reclaimed for the
  // transcript, one fewer focus target in the tap dispatch path, one fewer
  // container in the layout. Paths enter via typed prompts; the agent
  // resolves content through tools.
  auto main_row = std::make_shared<Horizontal>();

  // === main column: transcript + prompt =====================================
  auto main_area = std::make_shared<Vertical>();

  // Tail-follow policy: shared by TailScroll's layout-time pin and the
  // immediate scrollTail() below. Declared here so the transcript's follow
  // hook can capture it.
  /// PHASE-1 STICKY HOLD (plans/2026-10-13-scroll-stability-design.md): a
  /// drag sets a sticky manual hold — the position-based re-derivation
  /// can NEVER re-arm follow while held (phone trace 20:39:39: content
  /// collapsed to target<=0, stale offset 193 re-armed follow and the pin
  /// annihilated the user's position; plus two more re-arms at 20:40:36
  /// and 20:40:47). Only EXPLICIT gestures clear the hold: End key,
  /// submit, drag-release at the bottom, turn start. UI-thread only.
  bool followTail = true;
  bool manualHold = false;

  /// Navigation state (the 2026-10-26 plan, Task 4; the 2026-11-22 key
  /// map): the focused lane ("" = the MAIN transcript). Down opens the
  /// subagent picker; Left/Right walk the sibling lanes; Esc (or Up)
  /// returns to the main.
  std::string focusedSession;      ///< the focused child's session id ("" = main)

  /// Explicit-gesture re-arm (End/submit/bottom-release/turn start):
  /// clears the sticky hold AND re-arms follow — the ONLY paths allowed
  /// to re-arm.
  auto rearmFollow = [&]() {
    manualHold = false;
    followTail = true;
    traceScroll("rearm: explicit gesture (hold cleared, follow re-armed)");
  };
  // Transcript: scrolling list of fitted, styled message paragraphs, framed.
  auto transcript = std::make_shared<TailScroll>();
  /// One child transcript lane (the 2026-10-26 plan, Task 3): its OWN
  /// part registry + scroll offset + follow flag + lean painter state.
  /// The MAIN transcript machinery stays byte-identical; a lane renders
  /// only while focused (TailScroll::setActiveLane). Created lazily on
  /// the child's first ChildActivity event; UI-thread only.
  ///
  /// The map is keyed by the child session id: node-based storage, so a
  /// lane's ADDRESS (and the buffer/offset pointers the focus holds) stays
  /// valid when another lane appears.
  struct ChildLane {
    std::string session;
    std::string description;
    /// THE LANE'S PAINT TARGET (the 2026-11-16 parity task 2): the lane
    /// owns its buffer, its row order, its live tool rows, its expandable
    /// results, its job rows, its recorder (the CHILD's session) and its
    /// live state — the SAME kind of thing the main's target is. The lane
    /// paints through the main's painters by swapping curTarget.
    PaintTarget target;
    int scrollOffset = 0;
    bool follow = true;  ///< the lane follows its OWN tail
    /// The lane's OWN streamed text (the reasoning and the reply) — the
    /// lane paints them through the MAIN's painters ✓ (the parity task 3 ✓
    /// — the lane's private paragraphs are GONE ✓).
    std::string reasonBuf;
    std::string replyBuf;
    /// THE LIVE-RENDER THROTTLE (2026-11-14): the lane's live paragraphs
    /// The lane's LIVE VIEW is the TAIL of the accumulated stream ✓
    /// (2026-11-14 — the operator's directive: "buffering and only
    /// rendering live tail per delta" ✓). Re-rendering the whole text per
    /// delta was O(n²) ✓ (the live report: two subagents → 45%+ CPU and a
    /// hung UI ✓); the tail is O(1) per delta ✓. The settle renders the
    /// full body ✓.
    /// The MAIN transcript's affordance row for a BACKGROUND child
    /// ("● ↳ subagent(desc) — running"): painted once, flipped on settle.
    std::shared_ptr<Paragraph> mainRowBody;
    bool hasMainRow = false;
    bool settled = false;
    /// THE LANE'S OWN USAGE (the per-child gauge ✓ — the 2026-11-20 lane
    /// view): the child's counters + its resolved window ✓ (TYPED ✓ — they
    /// ride the structured usage channel ✓ — never parsed out of prose ✓).
    /// The FOCUSED lane's numbers are what the status bar paints ✓.
    nexus::LlamaClient::UsageTotals usage;
  };
  std::map<std::string, ChildLane> childLanes;
  /// The usage snapshots that arrived BEFORE their lane existed (a child
  /// that speaks only through tool calls can report usage first ✓). The
  /// snapshot is applied when the lane is CREATED ✓ — no phantom lane in
  /// the picker ✓ and no dropped usage ✓.
  std::map<std::string, nexus::LlamaClient::UsageTotals> pendingUsage;
  /// The active lane's follow flag: the main lane's followTail, or the
  /// focused child's own flag (each lane follows its OWN tail — a focus
  /// swap never moves the other lane's cursor).
  transcript->follow = [&followTail, &childLanes, &focusedSession]() {
    if (focusedSession.empty()) return followTail;
    auto it = childLanes.find(focusedSession);
    return it != childLanes.end() && it->second.follow;
  };
  /// Drag sets the sticky hold (Phase 1): breaks follow AND parks it —
  /// the position-based re-derivation checks manualHold and must not
  /// flip follow back on while the user is scrolled away.
  transcript->on_manual_scroll = [&followTail, &manualHold, &childLanes,
                                  &focusedSession]() {
    if (focusedSession.empty()) {
      followTail = false;
      manualHold = true;
      return;
    }
    auto it = childLanes.find(focusedSession);
    if (it != childLanes.end()) it->second.follow = false;
  };
  /// PHASE 1: bottom-release is the drag's only explicit re-arm path.
  transcript->on_rearm = [&rearmFollow, &childLanes, &focusedSession]() {
    if (focusedSession.empty()) {
      rearmFollow();
      return;
    }
    auto it = childLanes.find(focusedSession);
    if (it != childLanes.end()) it->second.follow = true;
  };
  /// The lane order: the child lanes in the picker's — and the sibling
  /// walk's — order (live first, settled after; natural session-id order
  /// inside each group; the pure rule lives in tui/lane_nav.h). The MAIN
  /// transcript is NOT in this list: the picker and Esc own that
  /// transition.
  auto navOrder = [&]() {
    std::vector<nexus::LaneInfo> infos;
    std::vector<std::string> sessions;
    for (const auto& [sid, lane] : childLanes) {
      infos.push_back({sid, lane.description, lane.settled});
      sessions.push_back(sid);
    }
    const auto idx = nexus::laneCycleOrder(infos);
    std::vector<std::string> out;
    out.reserve(idx.size());
    for (auto i : idx) out.push_back(sessions[i]);
    return out;
  };
  /// THE TICK'S ARMING HOOK (the 2026-11-20 lane view): the 250 ms tick
  /// drives the SPINNER's frame ✓ — so it must be armed while the
  /// FOCUSED view is running ✓: the parent's turn ✓ OR any lane's turn ✓
  /// (the background-child case ✓: the parent's turn ends while the child
  /// keeps working ✓ — the live report: the lane's spinner froze ✓).
  ///
  /// The hook is a `std::function` because the tick helpers are defined
  /// LATER in this scope ✓ (the assignment follows them ✓).
  std::function<void()> syncTick;
  /// THE STATUS BAR'S REFRESH HOOK (the 2026-11-20 lane view): the gauge
  /// reads the FOCUSED view's occupancy ✓ — so a FOCUS CHANGE must repaint
  /// the bar ✓ (the live proof caught this: focusing a settled lane left
  /// the PREVIOUS view's numbers on the bar until the next unrelated
  /// event ✓).
  ///
  /// The hook is a `std::function` because `setStatus` is defined LATER in
  /// this scope ✓ (the gauge's reader) — the assignment follows it ✓.
  std::function<void()> refreshStatus;
  /// Point the transcript at the focused lane (the swap keeps every lane's
  /// own scroll offset — the main view returns EXACTLY as it was).
  // THE INPUT LINE'S MODE HOOK (the operator's 2026-11-22 ruling): the
  // input line is READ-ONLY while a child lane is focused — we cannot
  // prompt a subagent directly. The hook is ASSIGNED after the input
  // widget exists (the input is created later in this scope) — applyFocus
  // is the ONE focus-change point, so it drives the mode from here.
  std::function<void()> applyInputMode;

  auto applyFocus = [&]() {
    if (focusedSession.empty()) {
      transcript->setActiveLane(nullptr, nullptr);
    } else {
      auto it = childLanes.find(focusedSession);
      if (it == childLanes.end()) {
        focusedSession.clear();
        transcript->setActiveLane(nullptr, nullptr);
      } else {
        transcript->setActiveLane(&it->second.target.parts,
                                  &it->second.scrollOffset);
      }
    }
    // THE INPUT LINE FOLLOWS THE FOCUS ✓ (the one mode-change point ✓):
    // the lane's line is read-only ✓ and the parent's draft is stashed
    // and restored across the change ✓.
    if (applyInputMode) applyInputMode();
    // THE GAUGE FOLLOWS THE FOCUS ✓ (the one repaint point ✓): every focus
    // change (the picker ✓, Esc → parent ✓, the sibling walk ✓) lands here
    // ✓ — the status bar now shows the NEW view's numbers ✓.
    if (refreshStatus) refreshStatus();
  };
  /// Move the focus one SIBLING lane (the ←/→ walk — the wrapped
  /// movement over the lanes only; the main is not a sibling).
  ///
  /// The walk's arithmetic is PURE (src/tui/lane_nav.h — siblingStep ✓):
  /// the UI only maps the index back to the session id ✓.
  auto cycleSibling = [&](int dir) {
    const auto order = navOrder();
    const int n = (int)order.size();
    if (n <= 0) return;
    int cur = -1;
    for (std::size_t i = 0; i < order.size(); ++i)
      if (order[i] == focusedSession) cur = (int)i;
    const int next = nexus::siblingStep(n, cur, dir);
    if (next < 0) return;
    focusedSession = order[(std::size_t)next];
    applyFocus();
    // THE STATUS BAR REFRESHES THROUGH applyFocus ✓ (the one repaint
    // point ✓ — the gauge follows the focus ✓).
  };
  transcript->tab_stop = false;  // passive scroll area; don't enter Tab cycle
  // THE transcript container must NOT be focusable: ScrollableVertical's
  // constructor opts IN (focusable = true), so with every row widget
  // non-focusable, App::run's global click-to-focus walk climbs to THIS
  // container on any transcript tap — focus left the Input and typed text
  // vanished. Non-focusable container → tap finds nothing → the Input (the
  // only focusable consumer) keeps focus. Matches the original library
  // behavior for every region outside the prompt.
  transcript->focusable = false;
  // Borderless transcript: no frame/title; the panel_bg tint separates it
  // from the sidebar and prompt (claude-code's flat surface look).
  // UNIFORM PADDING: one structural inset instead of per-row hacks, so
  // every row type (you-band, ●, ↳, ✻, ∴) shares one alignment.
  auto convo_pad = std::make_shared<Horizontal>();
  auto left_pad = std::make_shared<Label>(StyledText(" "));
  auto right_pad = std::make_shared<Label>(StyledText(" "));
  // 2-column padding each side (operator spec 2026-10-11: 67-col screen
  // → 63-col transcript). Nothing paints within 2 cells of either edge,
  // so no glyph drift, terminal clip zone, or transient mid-word
  // streaming delta can ever READ as edge truncation.
  left_pad->fixed_width = 2;
  right_pad->fixed_width = 2;
  for (auto* pad : {left_pad.get()}) {
    pad->fixed_height = 0;  // stretches with the row; it's chrome
    pad->selectable = false;
    pad->focusable = false;
  }
  transcript->scrollbar_visible_ = false;  // no glyphs, no reserve
  convo_pad->add(left_pad);
  convo_pad->add(transcript);
  convo_pad->add(right_pad);
  auto convo_box = std::make_shared<Vertical>();
  convo_box->add(convo_pad);
  main_area->add(convo_box);

  auto& theme = Theme::current();

  auto fitPara = [&transcript](std::shared_ptr<Paragraph> p, int w = -1) {
    // 2026-10-10: NO scrollbar reserve — the vendored ScrollableVertical
    // now reserves the column ONLY when the scrollbar is painted (it is
    // invisible in this app), so measure width == paint width exactly.
    // The old unconditional sb=1 double-reserved: lines wrapped one cell
    // narrower than they painted = the asymmetric left-more/right-more
    // margins the operator reported.
    fitParagraph(p, w > 0 ? w : transcript->width);
    // Pin the LAYOUT width to the measure width: the paint re-wraps at
    // the para's realized width, so any drift re-wraps mid-stream and
    // the measured height lies. max_width caps the layout clamp —
    // measure width == paint width for every caller.
    p->max_width = w > 0 ? w : transcript->width;
  };
  // Horizontal gutter row (claudex Box pattern): [gutter Label][body
  // Paragraph]. Multibyte glyphs (●, ∴, ↳) live in the gutter widget, ISOLATED
  // from colored body spans — Paragraph's span-boundary math stays simple and
  // the glyph never sits inside a styled span. The row is one transcript
  // child; its fixed_height mirrors the body's wrapped line count.
  struct GutterRow {
    std::shared_ptr<Horizontal> row;
    std::shared_ptr<Label> gutter;
    std::shared_ptr<Paragraph> body;
  };
  auto makeGutterRow = [&](const std::string& glyph, Color glyphColor,
                           int gutterWidth, const StyledText& bodyText,
                           bool clickableBody = false) {
    auto g = std::make_shared<Label>(StyledText(glyph));
    g->fg_color = glyphColor;
    g->fixed_width = gutterWidth;
    g->fixed_height = 1;
    g->focusable = false;  // chrome only; rows must not enter the Tab cycle
    g->tab_stop = false;
    g->selectable = false;
    std::shared_ptr<Paragraph> p =
        clickableBody ? std::make_shared<ClickableParagraph>(bodyText)
                      : std::make_shared<Paragraph>(bodyText);
    p->tab_stop = false;
    p->focusable = false;   // never steals App-level focus
    p->selectable = false;   // nor WIDGET-level (Paragraph mouse-press
                             // set_focus steal — see appendPara note)
    // Preserve whitespace: agent replies embed fenced code and tool results
    // carry indented output — the default wrap mode normalizes both into
    // flush-left soup. Safe since the vendored char-count span fix.
    p->preserve_whitespace = true;
    // Fit against the post-gutter width (fallback before first layout).
    auto row = std::make_shared<Horizontal>();
    row->add(g);
    row->add(p);
    row->tab_stop = false;
    row->focusable = false;
    return GutterRow{row, g, p};
  };
  // Follow tail: ScrollableVertical NEVER clamps scroll_offset itself, so the
  // viewport must be pinned to (content_height - height). Setting it to the
  // bare content_height overshoots past the last line → blank transcript.
  // content_height is only meaningful post-layout, so the flush timer (which
  // runs between frames) calls this after every layout; here it also does a
  // best-effort immediate clamp.
  //
  // `followTail` implements scrollback: if the user scrolls up (keys/wheel),
  // we stop pinning and DON'T yank them to the bottom every 80ms (that was
  // the "can't scroll" bug). Any movement to the bottom re-arms the pin.
  // (TailScroll re-pins exactly at layout time; this lambda is the
  // best-effort immediate pin for mid-callback appends.)
  auto scrollTail = [&]() {
    // NO immediate pin: content_height is only refreshed at layout(), so
    // pinning from callbacks used stale geometry — the pin landed 1-2 rows
    // short, then layout re-pinned: visible jitter and inconsistent bottom
    // padding. TailScroll::layout() (runs on EVERY render) is the single
    // authoritative pin.
  };
  // Add a fixed-height styled paragraph + follow tail. Returns it (live rows).
  // Reflow rows when the transcript's real width changes (resize /
  // soft-keyboard pop). Rows are fitted at add time; a resize re-fits every
  // row once — on the next paint after the width actually changed.
  int seenWidth = 0;          // last refitted transcript width
  int seenHeight = 0;         // last seen viewport height (KB pop/hide)
  auto refitOnResize = [&]() {
    if (transcript->width <= 0 || transcript->width == seenWidth) return;
    seenWidth = transcript->width;
    for (const auto& ch : curTarget->rows) {
      if (auto p = std::dynamic_pointer_cast<Paragraph>(ch)) {
        fitPara(p);
      } else if (auto row = std::dynamic_pointer_cast<Horizontal>(ch)) {
        const auto& kids = row->get_children();
        if (kids.size() == 2) {
          if (auto bp = std::dynamic_pointer_cast<Paragraph>(kids[1])) {
            const int gw = kids[0]->fixed_width;
            fitPara(bp, transcript->width - gw);
            row->fixed_height = bp->fixed_height;
          }
        }
      }
    }
    // THE COMPACTION BANNERS (opencode parity): the rule's LENGTH is the
    // row's width — a resize must redraw it (a stale rule leaves the
    // banner short of the new width ✓).
    for (auto& entry : curTarget->compactionBanners) {
      const auto& row = entry.first;
      const auto parts = nexus::buildCompactionBannerParts(
          entry.second.first, entry.second.second, transcript->width);
      const auto& kids = row->get_children();
      if (kids.size() == 3) {
        auto setKid = [&](std::size_t i, const std::string& text, int cells) {
          auto lbl = std::dynamic_pointer_cast<Label>(kids[i]);
          if (!lbl) return;
          lbl->set_text(StyledText(text));
          lbl->fixed_width = cells;
        };
        setKid(0, parts.leftRule, parts.leftCells);
        setKid(1, parts.label, parts.labelCells);
        setKid(2, parts.rightRule, parts.rightCells);
      }
      curTarget->markDirty(row);
    }
    scrollTail();
  };

  auto appendPara = [&](const StyledText& st,
                        bool clickable = false) -> std::shared_ptr<Paragraph> {
    refitOnResize();  // rows added before first layout / after a resize
    // THE CLICKABLE VARIANT (the parked thought rows ✓): a
    // ClickableParagraph fires `on_activate` on a tap ✓ and handles the
    // mouse events entirely (no focus steal, no IME — the tool-result
    // rows' contract ✓).
    std::shared_ptr<Paragraph> p;
    if (clickable)
      p = std::make_shared<ClickableParagraph>(st);
    else
      p = std::make_shared<Paragraph>(st);
    p->tab_stop = false;
    p->focusable = false;  // never steals App-level focus
    p->selectable = false;  // never steals WIDGET-level focus either:
                            // Paragraph's mouse-press path set_focus()es
                            // itself whenever selectable — the static
                            // focused_widget_ swap that killed typing
    fitPara(p);
    curTarget->addRow(p);
    // MBUF fidelity step 2: the part's ENGINE is the widget itself (the
    // Paragraph renders into the part's buffer at wrapAt; spans feed it).
    {
      auto& part = curTarget->parts.part(curTarget->appendPart(p));
      part.spans = st;
      part.widget = p;
    }
    scrollTail();
    return p;
  };
  // Add a gutter row to the transcript: fits the body, pins the row height,
  // appends, follows tail. Glyph convention (claudex):
  //   "● "   — agent text / tool calls (dot color = state)
  //   "  ↳  " — tool result (dim; indented continuation)
  //   "✻ "   — system/info note (dim)
  // The glyph lives in its own Label widget, so the gap between glyph and
  // text is a widget boundary — it can never collapse or be eaten by
  // wrapping/whitespace normalization the way a leading multibyte span can.
  // One blank row before block-ish rows (opencode's alwaysSeparate):
  // agent text, tool-call starts, system notes, user rows, thinking
  // headers. Tool RESULT rows (↳) skip it — they hug their call row.
  auto gapBeforeBlockRow = [&]() {
    if (curTarget->rows.empty()) return;
    auto blank = std::make_shared<Paragraph>(StyledText());
    blank->tab_stop = false;
    blank->focusable = false;
    blank->selectable = false;
    blank->fixed_height = 1;
    curTarget->addRow(blank);
    // MBUF step 2: the blank Paragraph is the gap part's engine.
    curTarget->parts.part(curTarget->appendPart(blank)).widget = blank;
  };

  auto addGutterRow = [&](const std::string& glyph, Color glyphColor,
                          const StyledText& bodyText, bool clickableBody = false,
                          bool blockGap = true) {
    if (blockGap) gapBeforeBlockRow();
    // Gutter width in CELLS (glyph strings are UTF-8: bytes != cells).
    int gw = 0;
    for (const auto& ci : prepare_text_for_render(glyph))
      gw += std::max(1, ci.display_width);
    auto gr = makeGutterRow(glyph, glyphColor, gw > 0 ? gw : 2, bodyText,
                            clickableBody);
    int rowW = transcript->width > 0
                   ? transcript->width - gr.gutter->fixed_width
                   : transcript->width;
    fitPara(gr.body, rowW);
    gr.row->fixed_height = gr.body->fixed_height;
    curTarget->addRow(gr.row);
    // MBUF fidelity step 2: the compound row IS the part's engine — the
    // [gutter Label][body Paragraph] Horizontal renders the glyph + the
    // wrapped body itself (the deleted hangIndent span-assembly was the
    // parallel reimplementation). The body child carries content; live
    // appends go set_styled(body) + part.markDirty() (see the reply tail).
    curTarget->parts.part(curTarget->appendPart(gr.row)).widget = gr.row;
    scrollTail();
    return gr;
  };
  // MiniHighlight theme (opencode palette) — shared by reasoning (0.6
  // alpha "subtle" mode) and reply markdown (full alpha).
  auto miniTheme = []() { return nexus::MiniTheme{}; };

  /// Plan C transcript-event recorder (resume replay): a UI-thread-only
  /// writer feeding ContextManager::recordTranscriptEvent
  /// (plans/2026-10-21-plan-c-resume-replay.md). Best-effort by contract:
  /// a failed write must never break a paint that already succeeded —
  /// replay fidelity degrades, the live session does not.
  /// `replayingTranscript` is flipped by the replay path so restoring a
  /// session never re-records its own rows.
  std::unique_ptr<nexus::ContextManager> transcriptRec;
  bool replayingTranscript = false;
  auto recordTranscript = [&](const std::string& kind,
                              const rapidjson::Value& payload) {
    if (replayingTranscript) return;
    try {
      if (!transcriptRec)
        transcriptRec = std::make_unique<nexus::ContextManager>(cfg.dbPath);
      transcriptRec->recordTranscriptEvent(agent.sessionName(), kind,
                                           nexus::serializeJson(payload));
    } catch (...) {
      // Best-effort (contract above): swallow, keep painting.
    }
  };

  // Agent prose row: white dot + body text.
  auto addAgentRow = [&](const std::string& text) {
    // EMPTY replies paint nothing (operator ruling 2026-10-24: the
    // "[tool-call turn — no prose reply]" placeholder is DEAD — a
    // tool-only round's rows carry the turn; an empty final reply
    // paints no row and records no event).
    bool blank = true;
    for (char ch : text)
      if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
        blank = false;
        break;
      }
    if (blank) return GutterRow{};
    // Assistant prose is markdown — headings/fences/inline code all render
    // through MiniHighlight at full alpha (opencode's message look).
    StyledText body;
    nexus::appendSpans(body, nexus::renderMarkdown(text, miniTheme(),
                                        theme.foreground, nullptr, 1.0));
    auto gr = addGutterRow("● ", theme.foreground, body);
    /// Plan-C record (see recordTranscript): the reply row is painted —
    /// persist its twin as a plain "line" {who:"agent"} so replay walks
    /// the SAME appendLine path.
    rapidjson::Document payload;
    payload.SetObject();
    {
      auto& a = payload.GetAllocator();
      payload.AddMember("who", nexus::makeString("agent", a), a);
      payload.AddMember("text", nexus::makeString(text, a), a);
    }
    curTarget->record("line", payload);
    return gr;
  };

  // THE COMPACTION SUMMARY'S ROW (the 2026-12-12 B1 ruling): the summary
  // is CONTENT, not a status note — it renders through the SAME markdown
  // renderer the agent replies use ✓ (a heading and a bold run read as
  // markdown ✓; the dim plain-text Info line did not ✓ — the live report:
  // the summary was in the log but nothing readable painted it ✓).
  //
  // THE BANNER (opencode parity — the 2026-12-13 live audit): the
  // compaction is ONE banner row — a hairline rule on each side of the
  // label "Compaction · 183.3K in · 3.2K out", the row faint — then a
  // blank line, then the summary body as COLORED MARKDOWN, indented three
  // columns (opencode's `paddingLeft={3}` ✓).
  //
  // NO gutter glyph: the "✻ compacted N message(s)…" Info row above carries
  // the marker ✓ (this row is the content that follows it ✓).
  //
  // THE ROW'S OWN TRANSCRIPT KIND ("compaction_summary" ✓): the replay
  // walks the SAME painter ✓ (a "line" {who:"agent"} twin would lose the
  // markdown treatment ✓). The recorder is silent during a replay ✓ (the
  // replay never re-records itself ✓).
  auto appendCompactionSummary = [&](const std::string& text,
                                      long long inTokens = 0,
                                      long long outTokens = 0) {
    bool blank = true;
    for (char ch : text)
      if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
        blank = false;
        break;
      }
    if (blank) return;  // an empty summary paints nothing ✓
    // THE BANNER ROW (opencode parity): a rule, the label, a rule — three
    // Labels in a Horizontal row ✓.
    //
    // WHY LABELS AND NOT ONE PARAGRAPH (the 2026-12-13 live capture): the
    // vendored `Paragraph`'s wrap counts BYTES, not cells — the rule's
    // 3-byte "─" counts as 3 cells and the banner WRAPPED onto three rows
    // (the live capture: the rule, the label, the rule ✓). The Labels
    // render cell-accurately ✓ and never wrap ✓.
    gapBeforeBlockRow();  // a block-ish row ✓
    const auto bannerParts = nexus::buildCompactionBannerParts(
        inTokens, outTokens, transcript->width);
    auto makeBannerLabel = [](const std::string& text, int cells,
                               Color color) {
      auto lbl = std::make_shared<Label>(StyledText(text));
      lbl->fg_color = color;
      lbl->fixed_width = cells;
      lbl->fixed_height = 1;
      lbl->focusable = false;  // chrome only ✓
      lbl->tab_stop = false;
      lbl->selectable = false;
      return lbl;
    };
    auto bannerRow = std::make_shared<Horizontal>();
    bannerRow->add(makeBannerLabel(bannerParts.leftRule,
                                   bannerParts.leftCells,
                                   theme.input_placeholder));
    bannerRow->add(makeBannerLabel(bannerParts.label, bannerParts.labelCells,
                                   theme.secondary));
    bannerRow->add(makeBannerLabel(bannerParts.rightRule,
                                   bannerParts.rightCells,
                                   theme.input_placeholder));
    bannerRow->fixed_height = 1;
    bannerRow->tab_stop = false;
    bannerRow->focusable = false;
    curTarget->addRow(bannerRow);
    curTarget->parts.part(curTarget->appendPart(bannerRow)).widget =
        bannerRow;
    curTarget->compactionBanners.push_back(
        {bannerRow, {inTokens, outTokens}});
    // THE BODY: a blank line, then the summary as markdown, indented three
    // columns (opencode's markdown box: `paddingTop={1} paddingLeft={3}` ✓).
    StyledText body;
    nexus::appendSpans(body, nexus::renderMarkdown(text, miniTheme(),
                                        theme.foreground, nullptr, 1.0));
    gapBeforeBlockRow();  // the blank line between the banner and the body ✓
    addGutterRow("   ", theme.foreground, body, /*clickableBody=*/false,
                 /*blockGap=*/false);
    rapidjson::Document payload;
    payload.SetObject();
    {
      auto& a = payload.GetAllocator();
      payload.AddMember("text", nexus::makeString(text, a), a);
      payload.AddMember("inTokens", nexus::makeInt64(inTokens), a);
      payload.AddMember("outTokens", nexus::makeInt64(outTokens), a);
    }
    curTarget->record("compaction_summary", payload);
  };

  // Styled transcript line (claudex roles, no "role: " labels):
  //   "you"    — grey background band, bare text (claudex user row)
  //   "agent"  — plain body via the ● gutter row
  //   "!error" — red "✗ " gutter row
  //   "·info"  — dim "✻ " gutter system-note row
  //   "·cmd"   — amber "[cmd] " (operator-visible command feedback)
  //   "·help"  — dim operator dump
  auto appendLineInner = [&](const std::string& who, const std::string& text) {
    if (who == "you" || who == "·cmd" || who == "·help" || who == "agent")
      gapBeforeBlockRow();
    if (who == "·info")
      return addGutterRow("✻ ", theme.secondary,
                          StyledText().colored(text, theme.secondary)).body;
    if (who == "!error")
      return addGutterRow("✗ ", theme.error,
                          StyledText().colored(text, theme.error)).body;
    StyledText st;
    if (who == "you") {
      // Operator rows: plain band + leading space. No glyph — the ❯ was
      // East-Asian-AMBIGUOUS width: nexustui painted it 2-cell (skip cell eats
      // the following space) while fonts render it narrow, which showed as
      // "❯w" with color bleeding into the text. The input rail is the
      // affordance now.
      st.colored(" " + text, theme.foreground);
    } else if (who == "agent") {
      st.colored(text, theme.foreground);
    } else if (who == "·cmd") {
      st.colored_bold("[cmd] ", theme.warning).add(text);
    } else if (who == "·help") {
      // Help/usage dump: dim but not italic (it's operator-facing, not noise).
      st = dimStyled(text);
    } else {
      st = dimStyled("- " + text);
    }
    auto p = appendPara(st);
    if (who == "you") {
      // Grey background band for operator input — claudex's
      // userMessageBackground rgb(55,55,55). Paragraph fills the whole row bg
      // when bg_color is non-default, so our message reads as a raised grey
      // slab against the pure-black transcript, exactly like Claude Code.
      p->bg_color = Color(55, 55, 55);
      // PRESERVE the leading pad (and any exact spacing the operator typed):
      // the default wrap mode normalizes whitespace, which ate the leading
      // space entirely. Safe since the vendored char-count span fix — the
      // old "bleed" artifact was the byte-offset bug, not preserve mode.
      // Refit after the flag flip so the height matches the new wrapping.
      p->preserve_whitespace = true;
      // EVERY line padded off the band's left edge, not just the first —
      // hanging_indent shifts wrapped + subsequent lines one cell in.
      p->hanging_indent = 1;
      fitPara(p);
    }
    return p;
  };

  /// appendLine — plan-C recording wrapper (resume replay, see
  /// plans/2026-10-21-plan-c-resume-replay.md). Paints via appendLineInner
  /// FIRST, then records the "line" event — the paint precedes the write
  /// so a failed write can never leave a recorded row with no painted
  /// twin (a ghost on replay). Suppressed while replayingTranscript is
  /// set: a replay must not re-record itself.
  auto appendLine = [&](const std::string& who, const std::string& text) {
    auto p = appendLineInner(who, text);
    rapidjson::Document payload;
    payload.SetObject();
    {
      auto& a = payload.GetAllocator();
      payload.AddMember("who", nexus::makeString(who, a), a);
      payload.AddMember("text", nexus::makeString(text, a), a);
    }
    curTarget->record("line", payload);
    return p;
  };

  /// appendChromeLine — paints WITHOUT recording (plan C). App-boot and
  /// dialog chrome (the ready banner, the ctrl+p palette help) is live-only
  /// UI state, never transcript content — the claude-code contract
  /// ("Progress messages are NOT transcript messages… must not be
  /// persisted") and opencode's (`session.created` projects NOTHING). A
  /// resumed boot repaints the chrome fresh at the top, exactly like a
  /// live session, so the replay never needs it and repeated boots can
  /// never grow the event stream.
  auto appendChromeLine = [&](const std::string& who, const std::string& text) {
    return appendLineInner(who, text);
  };


  // Prompt row inside a rounded frame: NO glyph (the ❯ was East-Asian-width
  // ambiguous — nexustui measured "❯ " as 2 cells but painted it wide, which
  // collided with the Input's first cells and read as "text writing behind
  // the cursor"). The frame + a one-cell pad is the structure instead.
  //
  // The pad keeps typed text one cell off the frame edge; the placeholder
  // keeps its own LEADING SPACE for the same reason — nexustui paints the
  // solid cursor block at the Input's x+0 when empty, and the pad does NOT
  // shield that cell (the leading space does).
  // Prompt row: a colored LEFT RAIL (1-cell strip) instead of a frame —
  // matching rails on the input row and the status bar read as one
  // connected bottom panel. The rail brightens violet while the input is
  // focused, dims to the hairline grey otherwise (reflectFocus below).
  // No pad glyph: typed text starts one cell in, behind the rail.
  auto prompt_rail = std::make_shared<Label>(StyledText(" "));
  prompt_rail->selectable = false;  // non-interactive chrome
  prompt_rail->focusable = false;   // MUST NOT grab focus (see gutter note:
                                    // collect_focusables order would steal it)
  // 2-cell rail (operator ruling 2026-10-24: the main spinner must align
  // with the thinking header's glyph): the status spinner paints at the
  // SAME column 2 as every transcript row lead — the whole app shares
  // one 2-cell left edge (rails, transcript inset, typed input).
  prompt_rail->fixed_width = 2;
  auto input = std::make_shared<Input>();
  input->placeholder = " Message the agent…";
  input->cursor_color = theme.foreground;  // white cursor, not the orange accent
  // THE PROMPT HISTORY (opencode's ✓ — the 2026-11-22 bundle, Task 6 ✓):
  // the submitted prompts ✓ — the up/down arrows recall them ✓ — seeded
  // on resume ✓ (the session's own prompts ✓). The seam is PURE ✓
  // (src/tui/prompt_history.h ✓ — unit-pinned ✓ —
  // tests/test_prompt_history.cpp ✓); the app owns the wiring ✓.
  nexus::PromptHistory promptHistory;
  // Word-wrap the input (2026-10-11 engine re-implementation): wraps at
  // word boundaries at the input's realized width; the model is cached
  // and is the SINGLE source for the row count the render paints.
  input->multiline = true;
  auto prompt_box = std::make_shared<Horizontal>();
  auto prompt_right_pad = std::make_shared<Label>(StyledText(" "));
  // Operator spec (2026-10-11): the input wraps at 64 columns on a
  // 67-col screen — text spans cols 1..64, the rail owns col 0, and
  // TWO columns stay clear at the right edge (padding you can see,
  // and nothing can read as touching the edge).
  prompt_right_pad->fixed_width = 2;
  prompt_right_pad->selectable = false;
  prompt_right_pad->focusable = false;
  prompt_box->fixed_height = 1;
  prompt_box->add(prompt_rail);
  prompt_box->add(input);
  prompt_box->add(prompt_right_pad);

  input->on_change = [&, input, prompt_box](const std::string& v) {
    // Row count from the ENGINE (word-wrap, cached model) — the same
    // number the render paints, never a second opinion. Rail AND pad
    // track it too: their flex share is ZERO once the input's
    // fixed_height consumes the box (distribute_flex), which left the
    // wrapped rows' pad columns unpainted — the "black bar at the
    // right edge of the wrapped line" (operator report).
    input->fixed_height = std::max(1, input->wrapped_line_count());
    prompt_rail->fixed_height = input->fixed_height;
    prompt_right_pad->fixed_height = input->fixed_height;
    prompt_box->fixed_height = input->fixed_height;
  };

  // Focus affordance: BOTH rails (input + status) follow input focus — the
  // connected-rail panel glows violet while typing, dims in dialogs.
  auto status_rail = std::make_shared<Label>(StyledText(" "));
  status_rail->selectable = false;
  status_rail->focusable = false;
  // ONE leading cell before the status spinner (operator ruling
  // 2026-12-02): the status row's left inset matches the one-cell right
  // inset after either hint form. The input row's rail is unchanged.
  status_rail->fixed_width = 1;
  auto reflectFocus = [&]() {
    const Color rail =
        input->has_focus() ? Theme::current().border_focus : Theme::current().border;
    prompt_rail->bg_color = rail;
    status_rail->bg_color = rail;
    // Operator ruling: the input ROW renders edge-to-edge in the input
    // panel background; only the TEXT is inset (wraps at 64). The pad
    // columns carry input_bg — NOT the terminal black (black bar) and
    // NOT the rail tint (the row must read as one grey panel).
    prompt_right_pad->bg_color = Theme::current().input_bg;
  };
  bool lastFocused = true;  // cache so we only repaint on a real transition

  // === The input line's MODE (the operator's 2026-11-22 ruling) ==========
  // The input line is READ-ONLY while a child lane is focused — we cannot
  // prompt a subagent directly. The mode + the parent's draft live here;
  // the ONE focus-change point (applyFocus) drives them.
  nexus::InputDraft inputDraft;
  nexus::InputMode currentInputMode = nexus::InputMode::Editable;

  // THE INPUT'S FOCUS POLICY (the 2026-11-22 ruling): the composer is
  // focused ONLY when no child lane is focused and no dialog owns the
  // keyboard. EVERY focus request routes through here — the tool-result
  // toggle, the picker closes, the terminal focus-in, the startup — so a
  // lane's composer can never take the focus back (the builder check's
  // finding 2: the old guard inventory missed half the call sites).
  //
  // `afterDialogClose`: the picker's on_close hook can run while the
  // dialog is still on the app's stack (the library fires the hook before
  // it closes the dialog), so the picker close passes true — the dialog
  // is going away anyway. The LANE check always applies.
  auto requestInputFocus = [&](bool afterDialogClose = false) {
    if (!focusedSession.empty()) return;  // a lane is focused: the line is a notice
    if (!afterDialogClose && !app.dialog_stack.empty()) return;
    input->set_focus(true);
  };

  // The mode hook (assigned once the input widget exists): the focus
  // change drives the placeholder, the read-only flag, the focusability,
  // and the parent's draft (stashed on the way into a lane, restored on
  // the way back — the draft is NEVER lost).
  applyInputMode = [&]() {
    const nexus::InputMode mode =
        nexus::inputModeFor(!focusedSession.empty());
    if (mode != currentInputMode) {
      if (mode == nexus::InputMode::ReadOnly) {
        // Into a lane: the parent's half-typed prompt is STASHED (the
        // lane's line shows ITS notice, not the parent's text).
        inputDraft.stash(input->get_value());
        input->set_value("");
      } else {
        // Back to the parent: the draft returns.
        input->set_value(inputDraft.saved());
        inputDraft.clear();
      }
      currentInputMode = mode;
    }
    input->placeholder = nexus::inputPlaceholder(mode);
    input->read_only = (mode == nexus::InputMode::ReadOnly);
    input->focusable = (mode == nexus::InputMode::Editable);
    // The lane's line cannot take the focus (the fork's read_only also
    // refuses the mouse-press focus — the widget's own path).
    if (mode == nexus::InputMode::ReadOnly) {
      input->set_focus(false);
    } else {
      // Back in the main: the composer takes the focus back THROUGH THE
      // FOCUS POLICY ✓ (it refuses while a dialog owns the keyboard ✓).
      requestInputFocus();
    }
    reflectFocus();
  };

  main_row->add(main_area);
  root->add(main_row);
  // Bottom panel: input row + status row, both full width, both carrying
  // the rail at the far left.
  root->add(prompt_box);
  // THE PAD UNDER THE INPUT (the operator's 2026-11-22 ruling): bottom-up
  // the panel is PADDING · STATUS · PADDING · INPUT — exactly ONE padding
  // row between the status bar and the input line ✓ (the transparent pad
  // is air, not a band: it carries the terminal's own background ✓).
  auto input_pad = std::make_shared<Label>(StyledText(" "));
  input_pad->fixed_height = 1;
  input_pad->selectable = false;
  input_pad->focusable = false;
  root->add(input_pad);

  // === status bar: spinner · model · <gap> · tokens · hint =================
  // Layout: left cluster (spinner, model+effort) hugs the left edge; a
  // flexible filler section fills the middle (PinnedStatusBar subclass —
  // width self-syncs at render time, no library patch); the right cluster
  // (token meter, ctrl+p hint) pins to the right edge, with the filler's
  // own "│" separators framing the gap.
  auto status = std::make_shared<PinnedStatusBar>();
  // THE TRANSPARENT STATUS BAR (the operator's 2026-11-22 ruling: "THE
  // STATUS BAR SHOULD NOT BE COLORED"): the bar paints on the TERMINAL's
  // own background — no panel_bg band ✓ (the fork's opt-in capability,
  // third_party/nexus-tui/nexus_tui.hpp — the default is unchanged ✓).
  // The status row's LEFT INSET is one cell (the operator's 2026-12-02
  // ruling: one blank before the spinner, matching the one-cell right
  // inset after the hint).
  status->transparent_background = true;
  // Bare pipe separator: spacing is baked into each section's content so the
  // spinner cell is symmetric instead of inheriting a leading space.
  status->separator = "│";
  // [0] spinner: width 1, LEFT — the status row's one-cell rail leaves
  // exactly one blank before the icon (the operator's 2026-12-02 ruling).
  // The old 3-wide centered cell added its own pad and misaligned the
  // spinner (operator capture 2026-10-18: ' yo' vs '  ● │').
  status->add_section({}, 1, Alignment::Left);  // [0] spinner
  status->add_section({}, 0, Alignment::Left);    // [1] model · effort
  status->add_section({}, 0, Alignment::Left);    // [2] FLEX FILLER (pinned)
  status->fillIdx = 2;
  status->add_section({}, 0, Alignment::Center);  // [3] context gauge (right)
  status->add_section({}, 0, Alignment::Right);   // [4] subagents / focused lane
  status->add_section({}, 0, Alignment::Right);   // [5] hint (right edge)
  const char* kBrailleFrames[] = {"⠋", "⠙", "⠹", "⠸", "⠼",
                                  "⠴", "⠦", "⠧", "⠇", "⠏"};
  const int kBrailleN = 10;
  int spinPos = 0;
  std::atomic<bool> busyNow{false};   // tracking busy for the flush timer
  std::atomic<bool> pendingAsk{false}; // set when a question is pending user
                                       // input (from AgentEvent::AskQuestion)

  // Full " title " text for the model section (untruncated). beforeRender
  // re-fits it to the bar width each frame; the title is the only shrinkable
  // section so the gauge and key hint are never pushed offscreen.
  std::string liveTitle = " ";

  // Render the spinner + counters. Called on state changes (BusyChanged) and
  // from the flush timer (every ~80ms while busy) to advance the spinner.
  // `tickSpinner=true` advances the braille frame; we tick only when the flush
  // timer is refreshing mid-turn, not when BusyChanged transitions the state.
  /// THE SPINNER'S STATE IS LANE-AWARE (2026-11-14 — the operator's
  /// report): the status bar's spinner showed the MAIN's turn state ✓ —
  /// so focusing a still-running child lane showed the calm green "turn
  /// over" dot ✓ with no running indicator ✓. The focused lane's OWN
  /// state drives the spinner ✓ (the lane's `settled` flag ✓).
  auto laneBusyState = [&]() -> bool {
    if (focusedSession.empty()) return busyNow.load();
    auto it = childLanes.find(focusedSession);
    if (it == childLanes.end()) return busyNow.load();
    return !it->second.settled;
  };

    auto setStatus = [&status, &cfg, &spinPos, &kBrailleFrames, &busyNow,
                    &agent, &liveTitle, &laneBusyState, &focusedSession,
                    &childLanes](bool busy, bool tickSpinner) {
    auto& th = Theme::current();
    busyNow.store(busy);
    // THE LANE-AWARE SPINNER ✓ (2026-11-14): a focused lane's OWN state
    // drives the spinner ✓ (the parent's turn may be over ✓ while the
    // child still runs ✓).
    const bool showBusy = laneBusyState();
    std::string icon = showBusy ? kBrailleFrames[spinPos % kBrailleN]
                                 : "●";  // filled circle when idle
    // Busy spinner is the one place motion + the signature violet accent
    // meet; idle settles to a calm green dot. The glyph lands at the
    // rail column — the exact lead every transcript row uses.
    status->sections[0].styled_content =
        StyledText().colored_bold(icon, showBusy ? th.primary : th.success);
    if (showBusy && tickSpinner) spinPos++;

    // Provider/vendor + model, humanized ("deepseek-ai/deepseek-v4-pro-0813"
    // -> "DeepSeek V4 Pro 0813"). No path prefix, no full provider name.
    auto humanize = [](std::string s) {
      auto slash = s.find_last_of('/');
      if (slash != std::string::npos) s = s.substr(slash + 1);
      bool capNext = true;
      for (auto& c : s) {
        if (c == '-' || c == '_') { c = ' '; capNext = true; }
        else if (capNext) { c = (char)toupper((unsigned char)c); capNext = false; }
      }
      return s;
    };
    std::string modelName = humanize(cfg.llama.model);

    // The status bar reflects the CHAT pool — the GENERAL pool (the providers
    // the chat rotation rides), NEVER providers[0] by array position (the
    // operator, 2026-12-24: "we should not be relying on array position,
    // first provider could be distill"). providers[0] is very often the
    // role-reserved distiller (thinking disabled), which would hide the chat
    // model's real thinking state.
    const std::vector<nexus::Provider> general =
        nexus::generalProviderPool(cfg.llama.providers);

    // Reasoning effort label (free-form passthrough; show only when set).
    std::string effort =
        general.empty() ? std::string() : general[0].reasoningEffort;

    // THINKING-ENABLED indicator (the operator, 2026-12-23: "show that
    // thinking is enabled — it should show something"). The thinking state
    // lives on the provider (enableThinking default true / disableThinking);
    // surface it in the status bar so the operator sees reasoning is live.
    // OpenCode parity: thinking is on/off (no effort level) — the effort
    // label above shows ONLY when a per-provider reasoning_effort is set
    // (a capability some models accept, some do not).
    const bool thinkingOn =
        !general.empty() && general[0].enableThinking &&
        !general[0].disableThinking;

    std::string title = modelName;
    if (thinkingOn) title += " · thinking";
    if (!effort.empty()) title += " · " + effort;
    liveTitle = " " + title + " ";
    // Model identity reads in bold foreground — the brightest non-accent
    // element in the bar so the name stands out against the dim grind of
    // counters and hints.
    status->sections[1].styled_content =
        StyledText().colored_bold(liveTitle, th.foreground);

    // Context gauge = the LAST response's full occupancy / model context
    // window — OPENCODE PARITY (`contextUsage()`): input + output + reasoning
    // + cache read + cache write of the most recent assistant message, i.e.
    // prompt + completion for OpenAI-shaped usage. Every response replaces the
    // number, so it moves during a long turn and drops as soon as the first
    // post-compaction response reports the smaller prompt (the 2026-12-03
    // freeze: the old monotonic prompt-only peak stuck at 68%). Compact form
    // only: "44.5K/1M 22%" — in/out breakdown lives in logs, not chrome.
    // Window unresolved (0) shows "?" instead of a fake %.
    //
    // THE FOCUSED VIEW'S OWN NUMBERS (the 2026-11-20 lane view): a focused
    // CHILD LANE shows ITS occupancy + ITS window ✓ (the lane's structured
    // usage snapshot ✓ — never the parent's ✓).
    //
    // The SELECTION is the pure helper `formatFocusedGauge` ✓ — unit-pinned
    // ✓ (tests/test_child_usage.cpp): a focused lane NEVER shows the
    // parent's occupancy ✓.
    nexus::GaugeNumbers parentN;
    parentN.used = agent.usageTotals().lastContextTokens;
    parentN.maxContextTokens = agent.maxContextTokens();
    nexus::GaugeNumbers laneN;
    bool laneFocused = false;
    if (!focusedSession.empty()) {
      auto laneIt = childLanes.find(focusedSession);
      if (laneIt != childLanes.end()) {
        laneFocused = true;
        laneN.used = laneIt->second.usage.lastContextTokens;
        laneN.maxContextTokens = laneIt->second.usage.maxContextTokens;
      }
    }
    const nexus::ContextGauge gaugeText =
        nexus::formatFocusedGauge(laneFocused, parentN, laneN);
    const int pct = gaugeText.percent;
    // Context gauge color-codes the pressure level: green (roomy) → amber
    // (creeping up) → red (near the window). The gradient is the one
    // non-accent use of color in the bar, reserved for genuine risk signal.
    Color gauge = pct >= 80 ? th.error
                   : pct >= 50 ? th.warning
                               : th.success;
    // Dim the gauge color slightly so it reads as a meter, not an alert,
    // except when it actually crosses into error territory (full saturation).
    if (pct < 80) gauge = Color((gauge.r + th.foreground.r) / 2,
                                (gauge.g + th.foreground.g) / 2,
                                (gauge.b + th.foreground.b) / 2);
    status->sections[3].styled_content = StyledText().colored(gaugeText.text, gauge);

    // [5] is owned by beforeRender: the bar is width-fitted there (the
    // model title truncates before any right-pinned section). (The [2]
    // filler width self-syncs at render time — PinnedStatusBar.)
  };
  // WIRE THE REFRESH HOOK (the 2026-11-20 lane view): `applyFocus` calls it
  // on every focus change ✓ — the gauge then shows the NEW view's numbers
  // ✓ (the live proof's finding: a focused lane kept the parent's
  // occupancy until an unrelated event repainted the bar ✓).
  refreshStatus = [&]() { setStatus(busyNow.load(), /*tickSpinner=*/false); };
  /// The nav segment (the 2026-10-26 plan, Task 4): the focused lane's
  /// identity, or the lane count. ONLY event-driven state lives here: the
  /// old leader tree was removed because a TIME-based segment cannot be
  /// rendered by an event-driven TUI — it froze on screen at the last paint,
  /// outliving the leader window. Navigation is taught by the picker (Down)
  /// and by this lane segment (src/tui/lane_status.h ✓ — the affordance
  /// counts EVERY lane ✓, so it survives the children settling ✓).
  status->beforeRender = [&](StatusBar& bar) {
    int running = 0;
    int settled = 0;
    for (const auto& [sid, lane] : childLanes) {
      if (lane.settled) ++settled;
      else ++running;
    }
    // THE LANE SEGMENT (src/tui/lane_status.h ✓ — unit-pinned ✓): the
    // focused lane's marker ✓ OR the picker's affordance ✓.
    //
    // THE AFFORDANCE COUNTS EVERY LANE ✓ (the 2026-12-02 fix ✓): the old
    // shape counted only the RUNNING children ✓, so the "↓ N subagents"
    // hint — the ONLY thing that teaches the picker key ✓ — VANISHED when
    // the children settled ✓, even though the lanes are never freed ✓ and
    // stay navigable ✓.
    //
    // THE LANE'S SEGMENT TEACHES THE NEW KEY ✓ (opencode's session.parent ✓
    // — the 2026-11-22 bundle, Task 6 ✓): "↑ to return" ✓ (Esc still
    // returns ✓ — the lane's own placeholder says so ✓ — but the SESSION
    // key is the one we advertise ✓).
    std::string label;
    if (!focusedSession.empty()) {
      auto it = childLanes.find(focusedSession);
      label = (it != childLanes.end() && !it->second.description.empty())
                  ? it->second.description
                  : focusedSession;
    }
    const auto laneSeg = nexus::tui::laneStatus(!focusedSession.empty(),
                                                label, running, settled);
    const std::string text = nexus::tui::laneStatusText(laneSeg);
    bar.sections[4].styled_content =
        text.empty() ? StyledText() : dimStyled(text);

    // Fit the bar to the terminal: the model title is the ONLY shrinkable
    // section, so it truncates BEFORE anything right-pinned (the context
    // gauge, the lane marker, the key hint) is clipped or degraded. The
    // ladder is recomputed from scratch every frame — the old one compared
    // the spare width against the FULL title and degraded the hint first,
    // which chopped "ctrl+p commands" to "ctrl+p" even when the title could
    // have lost a single cell instead (and the degradation never recovered:
    // the ladder only ever degraded).
    auto dispText = [](const std::string& s) {
      int w = 0;
      for (const auto& ci : TextHelper::prepare_text_for_render(s))
        w += std::max(1, ci.display_width);
      return w;
    };
    auto truncCells = [&](const std::string& s, int maxW) {
      if (maxW <= 0) return std::string();
      if (dispText(s) <= maxW) return s;
      std::string out;
      int w = 0;
      for (const auto& ci : TextHelper::prepare_text_for_render(s)) {
        const int cw = std::max(1, ci.display_width);
        if (w + cw > maxW - 1) break;
        out += ci.content;
        w += cw;
      }
      out += "\u2026";  // …
      return out;
    };
    int sepW = 0;
    for (const auto& ci : TextHelper::prepare_text_for_render(bar.separator))
      sepW += ci.display_width;
    const int sepTotal = (int)(bar.sections.size() - 1) * sepW;
    const int w0 = dispText(bar.sections[0].styled_content.plain_text());
    const int w3 = dispText(bar.sections[3].styled_content.plain_text());
    const int w4 = dispText(bar.sections[4].styled_content.plain_text());
    // The bar teaches ONE binding (the opencode contract: the bar carries
    // "ctrl+p commands"; the lane navigation hint lives in the TRANSCRIPT,
    // right under the subagent launch — see the child affordance row).
    const std::string hintFull = nexus::tui::statusHintFull();
    const std::string hintCompact = nexus::tui::statusHintCompact();
    const int w5Full = dispText(hintFull);
    const int w5Compact = dispText(hintCompact);
    const int titleW = dispText(liveTitle);
    const auto fit = nexus::tui::fitStatusBar(bar.width, w0 + w3, w4, titleW,
                                               w5Full, w5Compact, sepTotal);
    const std::string hintText =
        fit.hintWidth >= w5Full ? hintFull
                                 : (fit.hintWidth > 0 ? hintCompact : std::string());
    bar.sections[5].styled_content =
        hintText.empty() ? StyledText() : dimStyled(hintText);
    if (fit.navWidth != w4) {
      const std::string nav =
          truncCells(bar.sections[4].styled_content.plain_text(), fit.navWidth);
      bar.sections[4].styled_content =
          nav.empty() ? StyledText() : dimStyled(nav);
    }
    bar.sections[1].styled_content =
        StyledText().colored_bold(truncCells(liveTitle, fit.titleAllow),
                                  Theme::current().foreground);
  };
  status->tab_stop = false;
  // Status row: rail + bar (bar flexes the remaining width). The rail
  // matches the input row's — one connected bottom panel.
  auto status_row = std::make_shared<Horizontal>();
  status_row->fixed_height = 1;
  status_row->add(status_rail);
  status_row->add(status);
  root->add(status_row);
  // THE BOTTOM PAD (the operator's 2026-11-21 ruling): the status bar must
  // NOT hug the terminal's last row — when the soft keyboard hides, the
  // BOTTOM row is the one the IME inset obscures ✓ (the gauge and the key
  // hint would be unreadable exactly when the operator needs them ✓).
  // One blank row under the bar ✓ (transparent: the terminal's own bg ✓ —
  // the pad is air, not a band ✓).
  auto bottom_pad = std::make_shared<Label>(StyledText(" "));
  bottom_pad->fixed_height = 1;
  bottom_pad->selectable = false;
  bottom_pad->focusable = false;
  root->add(bottom_pad);
  setStatus(false, /*tickSpinner=*/false);

  // === per-turn live widgets + stream buffers ================================
  TurnFeed feed;
  std::chrono::steady_clock::time_point turnStart;
  // The main transcript's paint target: its parts buffer (the render truth),
  // its widget to part map, its ROW ORDER, its live rows, its expandable
  // results, its job rows, its recorder and its live state (the thinking
  // trio, the reply row, the collapsed blocks, the markdown amortization
  // cache, the segment clock). The painters read it through curTarget; a
  // child lane owns its own target (the 2026-11-15 parity plan, step 1).
  PaintTarget mainTarget;
  // Collapsible thinking blocks (claudex pattern): while the model thinks the
  // block is a live header only; on turn end it collapses to a one-line
  // MessageBuffer pattern (qt-irc-test): raw deltas append to the feed,
  // `dirty` gates rendering to once-per-change, and the vendored Paragraph
  // caches stream+wrap per content version — repaints cost zero. The
  // settled block parks as "+ Thought: <title> · <duration>" (opencode
  // ReasoningHeader); the keybind/command expand to the full body.
  // the italic rendering is the only thing that marks the body as thought
  // output, since the header and body share the dim placeholder tint).
  bool showThinking = false;
  // The mode PERSISTS across restarts and --resume ✓ (the agent's global
  // KV; the toggle writes it back on every flip ✓).
  {
    nexus::ContextManager::MemoryEntry thEntry;
    if (agent.memoryStore()->getMemory("main", "ui.show_thinking",
                                       &thEntry) &&
        thEntry.value == "1")
      showThinking = true;
  }

  // Mid-turn Info/tool events are DEFERRED here instead of appended
  // (The old pendingRows deferral queue is GONE: event-driven painting via
  // App::post means the thinking header paints on the first reasoning
  // delta, so tool/Info rows that arrive later always land below it —
  // deterministic order with zero queuing.)

  // UI-side prompt queue (kimi-code queue semantics): Enter while a turn is
  // busy parks the text here — NOT on the worker mailbox, so Ctrl+S can
  // scoop it up into a steer. Turn-end (BusyChanged "0") dispatches the FIFO
  // head as a fresh prompt automatically. UI-thread only.
  std::deque<std::string> queuedPrompts;

  // The main target's wiring: the transcript widget POINTS at the main's
  // parts buffer (the buffer is the single source of truth for the rows —
  // the widget tree's child list is the duplication this removes), the
  // recorder (the main's session), and the painters' current target.
  transcript->setMainParts(&mainTarget.parts);
  // THE MAIN'S VIEW STORES (the result toggle anchors against them ✓).
  mainTarget.scrollOffset = &transcript->scroll_offset;
  mainTarget.follow = &followTail;
  mainTarget.record = [&](const std::string& kind,
                          const rapidjson::Value& payload) {
    recordTranscript(kind, payload);
  };
  curTarget = &mainTarget;

  // ---- tool marquee + result formatting (claudex per-tool style) ---------
  // Args arrive as compact JSON; reduce to the ONE identifying field per
  // tool (shell → command line, read/write/edit → path, glob/grep →
  // pattern, …). Unknown tools / unparseable args (truncated write_file
  // blobs) fall back to a single-line capped dump.

  // Compact token counter display ("1.2K" for >=1000, plain otherwise).
  // opencode reasoning-summary split (context/thinking.ts): a leading
  // bolded title block "**Title**\n\n" is disclosure metadata styled in
  // the header; the rest is the markdown body.
  auto reasoningSummary = [](const std::string& text) {
    // THE SPLIT IS PURE (src/tui/think_block.h ✓ — unit-pinned ✓): the
    // title/body split of the reasoning text (opencode's reasoning-summary
    // split, context/thinking.ts): a leading bolded title block
    // "**Title**\n\n" is disclosure metadata; the rest is the body.
    return nexus::splitThinkTitle(text);
  };

  // REBUILD a parked thought block's row (the settled header + the body
  // when the block is expanded) — the ONE builder (the park ✓, the replay
  // ✓, the per-block click ✓ and the /thinking master ✓ all use it ✓).
  //
  // The BODY is the title-stripped split of the raw text (the canonical
  // form ✓): the header carries the title, the body carries the rest — the
  // title is never painted twice ✓.
  auto rebuildThinkBlock = [&](PaintTarget& T, nexus::ThinkBlock& blk) {
    if (!blk.para) return;
    const auto split = nexus::splitThinkTitle(blk.full);
    const std::string title = blk.title.empty() ? split.first : blk.title;
    const std::string body = split.second;
    blk.summary = nexus::buildThinkHeaderDone(title, blk.dur, blk.expanded);
    StyledText st = nexus::buildThinkBlockText(
        title, blk.dur, body, blk.expanded, miniTheme(),
        theme.input_placeholder, &theme.background);
    blk.para->set_styled(st);
    // The parked block is NEVER empty (the header always carries the
    // "∴ ± Thought" line) — force visible. The creation-time
    // visible=false would otherwise swallow the parked header AND body
    // at settle: the whole block vanished from the transcript.
    blk.para->visible = true;
    // Parked para line 0 = the "∴ ± Thought" HEADER: indent resets to
    // flush (the live header's position). The BODY lines below it carry
    // the same 2-cell indent as the agent reply beneath (operator ruling
    // 2026-10-24: reasoning body/tail padded and wrapped identically to
    // the reply; header stays flush).
    blk.para->first_line_indent = 0;
    blk.para->hanging_indent = 2;
    fitPara(blk.para);
    // Buffer path: the settled header+body must re-render through the part
    // (without this the ∴ ± Thought row never painted — the live-session
    // "no thinking header" report, 2026-10-16).
    T.markDirty(blk.para);
  };

  // THE VIEWPORT CLAMP (the shared arithmetic — the tool-result toggle ✓,
  // the /thinking master ✓ and the live block's click ✓ all use it):
  // a collapse shrinks the content while the offset still points into the
  // pre-shrink tail — the "scrolled to empty bottom" failure (everything
  // vanishes; the stale pin keeps re-arming).
  //
  // The clamp runs against the FRESH row sum (content_height is stale
  // until the next layout) and the PIN's own target (nexus::clampOffset
  // — the old clamp stopped one row short, a visible snap).
  auto clampTargetOffset = [&](PaintTarget* T, int& offset) {
    if (!T) return;
    int content = 0;
    for (const auto& ch : T->rows)
      content += ch->fixed_height > 0 ? ch->fixed_height : ch->height;
    offset = nexus::clampOffset(offset, content, transcript->height);
  };

  // THE ROW-TOP ANCHOR (the shared arithmetic — the tool-result toggle ✓
  // and the parked-thought toggle ✓): a row that GROWS must open FROM ITS
  // TOP ✓.
  //
  // WHY (the 2026-11-24 live proof): a parked thought block's body is the
  // whole reasoning — expanding it adds hundreds of rows ✓; the tail pin
  // then yanks the view to the NEW end ✓ and the block's HEADER scrolls out
  // of sight ✓ (the operator cannot collapse it again without scrolling
  // back ✓). The tool-result toggle already anchors for exactly this
  // reason ("open blocks from their TOP instead" ✓).
  //
  /// @param T the OWNING target (the main's or a lane's ✓).
  /// @param row the row to bring to the top (the toggled row ✓).
  auto anchorRowTop = [&](PaintTarget* T,
                          const std::shared_ptr<Widget>& row) {
    if (!T || !row) return;
    // THE ROW'S IDENTITY (the part id ✓ — the paragraph/row widget is
    // registered as a part ✓ — the mouse walk resolves rows the same way
    // ✓).
    const int targetId = T->partOf(row);
    if (targetId < 0) return;
    // THE SAME ROWS THE WINDOW READ WALKS (the ONE truth ✓): the parts
    // registry in PAINT order ✓ — the HIDDEN parts contribute NOTHING ✓
    // (the window read's rule ✓).
    //
    // WHY (the 2026-11-24 live proof's SECOND finding): the old walk
    // counted every row widget — including the HIDDEN ones (the live
    // thinking paragraph + the live reply row ✓) — so the anchor landed
    // ONE row too far ✓ and the toggled block's HEADER sat exactly one
    // row ABOVE the viewport ✓ (the operator could not see it ✓ and not
    // click it back ✓).
    std::vector<nexus::RowSpan> spans;
    spans.reserve(T->rows.size());
    for (int id : T->parts.paintOrder()) {
      auto& p = T->parts.part(id);
      nexus::RowSpan s;
      s.id = id;
      s.visible = p.effectiveVisible();
      s.height = p.visibleHeight();
      // THE FRESH HEIGHT: the toggled part's widget was just re-styled ✓
      // — its CACHED row count is stale until the next wrapAt ✓ — so the
      // content height would count the collapsed body ✓ (the clamp would
      // be wrong ✓). The widget's REQUESTED height wins (the compound
      // rows carry their body height in `fixed_height` ✓ — their measured
      // height is stale with them ✓).
      if (id == targetId && p.widget) {
        const int fresh = p.widget->fixed_height > 0 ? p.widget->fixed_height
                                                     : p.widget->height;
        if (fresh > 0) s.height = fresh;
      }
      spans.push_back(s);
    }
    const nexus::RowAnchor a = nexus::anchorFor(spans, targetId);
    if (!a.found) return;  // the row is not in the registry (defensive ✓)
    // THE PIN'S OWN CLAMP (the ONE formula ✓ — src/tui/viewport_geometry.h
    // ✓): the anchor must not land past the tail ✓.
    const int maxScroll = nexus::tailOffsetFor(a.content, transcript->height);
    // THE OWNER'S VIEW (the lane's own offset + follow ✓): the main's
    // scroll/follow must not move when a LANE's row is toggled ✓.
    if (T->scrollOffset) *T->scrollOffset = std::min(a.rowTop, maxScroll);
    if (T->follow) *T->follow = false;  // deliberate anchor; submit re-arms
    // THE DELIBERATE ANCHOR HOLDS THE FOLLOW (the 2026-11-25 live proof):
    // the main's sticky hold suppresses the position-based re-derivation
    // ✓ — that re-derivation runs in the LIVE-PAINT path ✓, where the
    // content height (and with it the tail) is STALE until the next layout
    // ✓ — a stale tail reads "at the bottom" ✓ → the follow comes back ✓
    // → the pin yanks the view to the new end ✓ and the row the operator
    // just expanded leaves the screen ✓.
    //
    // The MAIN only ✓: a LANE's anchor must not touch the main's hold ✓
    // (the main view must return EXACTLY as it was ✓ — the review's M8 ✓).
    if (T == &mainTarget) manualHold = true;
  };

  // THE BLOCK'S OWN TOGGLE (the 2026-11-20 lane view): clicking a parked
  // row opens/closes THAT block's body.
  //
  // THE OWNING TARGET (the lane's rows are clicked long after the lane's
  // event, when `curTarget` is the MAIN): the handler carries the owner's
  // pointer ✓ (the lane map is node-based and lanes are never erased, so
  // the address is stable ✓) and resolves the block by its PARAGRAPH
  // pointer ✓ (the row's identity ✓).
  auto toggleThinkBlock = [&](PaintTarget* owner,
                              const std::shared_ptr<Paragraph>& para) {
    if (!owner || !para) return;
    // THE PURE HELPER (the 2026-11-22 bundle, Task 5): the paragraph
    // identity resolves the block ✓ and ONLY that block's flag flips ✓ —
    // the helper is unit-pinned ✓ (tests/test_think_disclosure.cpp ✓).
    const int idx = nexus::toggleThinkBlock(owner->live.collapsedThink, para);
    if (idx < 0) return;
    nexus::ThinkBlock& blk = owner->live.collapsedThink[(std::size_t)idx];
    rebuildThinkBlock(*owner, blk);
    // THE ANCHOR (the live proof's finding ✓): the expanded block grows by
    // its whole body ✓ — open it FROM ITS TOP ✓ (the header stays visible
    // ✓ and the block stays collapsible ✓).
    anchorRowTop(owner, blk.para);
  };

  // Attach the per-block toggle to a parked row (the click handler is
  // attached AT THE PARK — the live body paragraph is clickable from birth
  // (it becomes the parked row), but it has no block to toggle until the
  // park ✓).
  //
  // The handler resolves its OWN paragraph at click time, and it does NOT
  // retain it: `attachSelfClick` holds a weak_ptr, so the paragraph ↔
  // callback cycle cannot keep the row (and its expanded body) alive after
  // the transcript drops it.
  auto attachThinkToggle = [&](PaintTarget* owner,
                               const std::shared_ptr<Paragraph>& para) {
    auto cp = std::dynamic_pointer_cast<ClickableParagraph>(para);
    if (!cp) return;
    nexustui::attachSelfClick(
        cp, [owner, &toggleThinkBlock](
                const std::shared_ptr<ClickableParagraph>& self) {
          toggleThinkBlock(owner, self);
        });
  };

  // THE LIVE BLOCK'S TOGGLE (the operator's 2026-11-22 ruling): the
  // ACTIVE reasoning block toggles on click — the header collapses the
  // body under it, the header (or the body) brings it back.
  //
  // THE OWNER (the same rule as the parked toggle ✓): a lane's live
  // header is clicked LONG after the lane's event, when `curTarget` is
  // the MAIN — so the handler carries the owner's pointer ✓ (the lane's
  // target address is stable ✓).
  //
  // THE REPAINT is a std::function ASSIGNED after paintLiveBlocks exists
  // (the toggle lives before it — the birth attaches the handler ✓).
  std::function<void(PaintTarget*)> repaintLiveThinking;
  auto toggleLiveThinking = [&](PaintTarget* owner) {
    if (!owner) return;
    owner->live.disclosure.toggle();
    if (owner->live.disclosure.expanded) {
      // THE RESTORE: the closed-block cache re-sets its styled text ✓ (the
      // cache stays warm — the restore costs no whole-body re-render ✓).
      owner->live.reasonClosedDirty = true;
    } else {
      // THE COLLAPSE: the body goes under the header — BOTH paragraphs
      // (the closed blocks + the active tail ✓) are cleared and hidden ✓.
      if (owner->live.thinkTailPara) {
        owner->live.thinkTailPara->set_styled(StyledText());
        owner->live.thinkTailPara->visible = false;
      }
      if (owner->live.thinkingPara) {
        owner->live.thinkingPara->set_styled(StyledText());
        owner->live.thinkingPara->visible = false;
      }
    }
    if (repaintLiveThinking) repaintLiveThinking(owner);
    // THE VIEWPORT (the builder check's finding 5): a collapse shrinks the
    // content while the offset still points into the pre-shrink tail — the
    // clamp runs against the NEW height ✓ (the shared arithmetic ✓).
    if (owner->scrollOffset) clampTargetOffset(owner, *owner->scrollOffset);
  };

  // Attach the live toggle to the live block's header or body paragraph.
  //
  // The PARKED toggle replaces this handler at the park (attachSelfClick
  // sets the paragraph's on_activate ✓ — the same paragraph becomes the
  // settled row ✓), so a parked row toggles ITSELF and a live row toggles
  // the live block ✓.
  auto attachLiveToggle = [&](PaintTarget* owner,
                               const std::shared_ptr<Paragraph>& para) {
    auto cp = std::dynamic_pointer_cast<ClickableParagraph>(para);
    if (!cp) return;
    nexustui::attachSelfClick(
        cp, [owner, &toggleLiveThinking](
                const std::shared_ptr<ClickableParagraph>&) {
          toggleLiveThinking(owner);
        });
  };

  // opencode duration (util/locale.ts): 999ms -> "999ms", 61_000 ->
  // "1.0m"? no — "1m 1s". Exact thresholds below.

  // Header line for the live/collapsed thinking block — opencode's
  // ReasoningHeader: streaming -> "Thinking"/"Thinking: <title>"; settled ->
  // "+ Thought: <title> · <duration>" (collapsed) or "- Thought: ..."
  // (expanded). One nexus deviation per user request: the LIVE header
  // carries a token gauge ("· 1.2K tok", bytes/4 estimate — the same
  // heuristic opencode/kimi use before usage data lands).
  // Parts: the animated icon (status-spinner braille frame) and the static
  // label. paintLiveBlocks styles them separately: icon = colored_bold
  // th.primary (same accent as the busy spinner), label = dim.

  // Finalize ("park") the live thinking block — opencode's
  // `reasoning-end`: the header settles to "∴ ± Thought: <title> · <dur>"
  // and the part keeps its POSITION and BODY (index.tsx:1633 renders the
  // body whenever the mode isn't hide). In show mode the parked block
  // keeps its full markdown body; in hide mode it folds to the header
  // line only. Called at turn end AND at tool boundaries — opencode's
  // part flow: reasoning that streams after a tool batch is a NEW part
  // rendering below the tool rows (think → act → think → act). The
  // reasoning buffer is CONSUMED here (cleared under the lock) and
  // curTarget->live.thinkingPara reset, so the next ReasonChunk opens a FRESH block.
  // MessageBuffer incremental render state (2026-09-28, the 27% CPU
  // incident): per-delta + per-tick full-body markdown passes on a 300KB
  // reasoning stream burned the UI thread. Each CLOSED markdown block
  // (blank-line separated) renders EXACTLY ONCE into cached spans; only
  // the active tail block re-renders per paint. Reset at segment/turn
  // boundaries (collapseThinking).
  // Live reasoning renders across THREE paragraphs (2026-10-10 CPU fix):
  // header (1 line, re-rendered per tick for the spinner — O(1)), closed
  // blocks (set_styled ONLY when a block closes — amortized, the wrap
  // cache survives between closes), active tail (per delta — O(block)).
  // The previous single-paragraph layout did set_styled(header+cache+
  // tail) per paint: the content-version bump re-wrapped the WHOLE
  // body every 250ms tick + every delta — O(n²) across the stream, the
  // operator's climbing-CPU report.
  auto collapseThinking = [&]() {
    if (!curTarget->live.thinkingPara) return;
    // Phase 0: parks are the LEGAL shrink events (plan carve-out) — mark
    // them so height deltas at parks read as by-design in the trace.
    traceScroll("park: segment parks (legal shrink; body merges)");
    // THE TARGET'S SEGMENT TEXT ✓ (the target owns it ✓ — the main's is
    // copied from the feed ✓, a lane's is its own buffer ✓ — the helper
    // is the header's ✓ so the contract is unit-pinned ✓).
    std::string rt = nexus::takeSegmentText(curTarget->live);
    if (curTarget == &mainTarget) {
      std::lock_guard<std::mutex> lk(feed.m);
      feed.reasoning.clear();
    }
    float sec = std::chrono::duration<float>(
                    std::chrono::steady_clock::now() - curTarget->live.segmentStart)
                    .count();
    // opencode done-header: "+ Thought: <title> · <duration>" (collapsed)
    // / "- Thought: ..." (expanded). Title from the leading bold block;
    // duration via the locale formatter. No token count, no binding hint.
    // The BODY is the title-stripped split of the raw text (the builder
    // computes it — the canonical form, the title is never painted twice).
    const std::string title = reasoningSummary(rt).first;
    // Park: header settles; the body STAYS rendered in show mode (opencode
    // renders a finalized part's body whenever the mode isn't hide). Hide
    // mode folds to the header line only.
    //
    // THE BLOCK IS THE ROW'S OWN STATE (the 2026-11-20 lane view): the
    // title, the duration and the EXPANDED flag live in the block - the
    // row's click toggles THAT block (not the global mode).
    nexus::ThinkBlock blk;
    blk.para = curTarget->live.thinkingPara;
    blk.full = rt;          // the RAW text (the body is its split)
    blk.title = title;
    blk.dur = sec;
    // The settled row starts collapsed IFF the live body was collapsed ✓
    // (the block's OWN state — the operator's 2026-11-22 ruling ✓ — not
    // the global master ✓).
    blk.expanded = curTarget->live.disclosure.expanded;
    // THE ONE BUILDER (the header + the body + the geometry + the dirty
    // flag): the park, the replay, the per-block click and the /thinking
    // master all paint through it.
    rebuildThinkBlock(*curTarget, blk);
    // The live trio merges into the settled single para; the aux paras
    // (header + active tail) hide - layout skips invisible children.
    if (curTarget->live.thinkHeaderPara) { curTarget->live.thinkHeaderPara->visible = false; curTarget->live.thinkHeaderPara.reset(); }
    if (curTarget->live.thinkTailPara) { curTarget->live.thinkTailPara->visible = false; curTarget->live.thinkTailPara.reset(); }
    curTarget->live.collapsedThink.push_back(blk);
    // THE ROW'S OWN TOGGLE (the click handler): the OWNER is this target
    // (the lane's target address is stable - the lane map is node-based
    // and lanes are never erased).
    attachThinkToggle(curTarget, blk.para);
    curTarget->live.thinkingPara.reset();
    /// Plan-C record (see recordTranscript): the settled thought block is
    /// painted — persist its twin. Body = the FULL raw reasoning, capped
    /// at kThoughtBodyCap (64 KiB, the subagent-result bound class) with a
    /// loud truncation marker; replay re-renders it through this same
    /// parked-block path.
    {
      static constexpr size_t kThoughtBodyCap = 64 * 1024;
      rapidjson::Document payload;
      payload.SetObject();
      auto& a = payload.GetAllocator();
      payload.AddMember("title", nexus::makeString(title, a), a);
      // replay rebuilds the same settled header
      payload.AddMember("dur", nexus::makeDouble(sec), a);
      std::string bodyCapped = rt;
      if (bodyCapped.size() > kThoughtBodyCap)
        bodyCapped = bodyCapped.substr(0, kThoughtBodyCap) +
                     "\n… [thought body capped at 64 KiB for replay]";
      payload.AddMember("body", nexus::makeString(bodyCapped, a), a);
      curTarget->record("thought_settled", payload);
    }
    // Segment closed: the live-render cache is for the LIVE block only.
    curTarget->live.reasonSpansCache = StyledText();
    curTarget->live.reasonRenderedUpTo.clear();
    // Next segment (post-tool reasoning) counts from NOW.
    curTarget->live.segmentStart = std::chrono::steady_clock::now();
  };

  // Result-body renderer, shared by the initial collapsed paint
// and the click-to-expand toggle. MUST live at main scope: the
// click lambda captures it by reference and fires long after
// renderToolEvent returned (the pre-fix local capture dangled).

  // Expand/collapse a tool-result row (shared by the click handler and
  // the Ctrl+O key binding — Claude Code's binding; on touchscreens the
  // keyboard path is the reliable one).
  // Repaint ONE result row's body at the given expansion state (shared by
  // the click toggle and the group's expand ✓ — the one-click parity fix:
  // the group toggle brings its collapsed children to the FULL body, so
  // no result inside a group ever needs its own click).
  auto repaintResultBody = [&](PaintTarget& T, ExpandableResult& r,
                               bool expanded) {
    r.expanded = expanded;
    r.body->set_styled(nexus::buildResultBody(r.ev.toolName, r.ev.toolResult,
                                              r.ev.isError, expanded,
                                              r.settledLine,
                                              transcript->width));
    fitPara(r.body, transcript->width - r.gutterWidth);
    if (r.row) {
      r.row->fixed_height = r.body->fixed_height;
      // MBUF: the compound row IS the result part's engine — the body
      // must re-render through it (markDirty; the render loop wraps).
      T.parts.part(T.partOf(r.row)).markDirty();
    }
  };

  auto toggleResult = [&](size_t idx, PaintTarget* owner = nullptr) {
    // THE OWNER (the 2026-11-16 parity task 2): a lane's result row is
    // clicked LONG AFTER the lane's event finished — curTarget is the
    // MAIN's then ✓ — so the click must resolve against the target that
    // OWNS the row ✓ (the lane's expandables ✓).
    PaintTarget& T = owner ? *owner : *curTarget;
    if (idx >= T.expandables.size()) return;
    auto& r = T.expandables[idx];
    repaintResultBody(T, r, !r.expanded);
    // (1) Anchor the toggled row: an expanded 40-line block pushes its
    // "(click to collapse)" hint past the fold when the tail pin shows
    // the transcript's end — open blocks from their TOP instead
    // ("click to collapse not appearing").
    // THE OWNER'S ROWS (the review's I2 ✓): a lane's row is clicked LONG
    // after the lane's event ✓ — curTarget is the MAIN's then ✓ — so the
    // anchor walk must read the OWNER's rows ✓ (the main's rows would
    // never contain the lane's row ✓ → the anchor landed at the main's
    // bottom ✓ and the lane's expanded row never scrolled into view ✓).
    // THE SHARED ARITHMETIC ✓ (the 2026-11-22 bundle, Task 5): the row-top
    // anchor is one helper ✓ — the paint-ordered walk ✓ + the fresh content
    // sum ✓ + the owner's view ✓.
    anchorRowTop(&T, r.row);
    // (2) The Input is the app's ONLY keyboard consumer; the global
    // click-to-focus walk can hand focus to chrome widgets (sidebar,
    // status row), after which typed text vanishes. Re-focus after
    // every toggle ("input line not consistently getting focus") —
    // THROUGH THE FOCUS POLICY ✓ (a lane's composer must never take
    // the focus back ✓ — the builder check's finding 2 ✓).
    requestInputFocus();
  };

  // --- TOOL GROUPING (opencode-style folding) — the header repaint +
  // the fold toggle (plans/2026-12-28-tool-grouping-plan.md). Main scope
  // like toggleResult ✓ (the click lambda fires long after the paint).
  auto updateGroupHeader = [&](PaintTarget& T, ToolGroup& G) {
    if (!G.headerBody || G.headerRowPart < 0) return;
    StyledText st;
    if (G.kind == nexus::ToolGroupKind::Exploration) {
      // The label renders at ANY count ✓ — per-tool counts, pluralized
      // ✓ ("search"/"fetch" take -es ✓); while a result is pending:
      // "Exploring: …", else "Explored: …" ✓. No path ✓.
      st.colored(G.pendingResults > 0 ? "Exploring: " : "Explored: ",
                 theme.input_placeholder);
      for (std::size_t ci = 0; ci < G.toolCounts.size(); ++ci) {
        if (ci) st.add(", ");
        const std::string& tn = G.toolCounts[ci].first;
        const int cn = G.toolCounts[ci].second;
        const std::string base = tn == "read_file"
                                     ? "read"
                                     : (tn == "web_fetch" ? "fetch" : "search");
        st.add(std::to_string(cn) + " " + base +
               (cn == 1 ? ""
                        : (base == "search" || base == "fetch") ? "es"
                                                                : "s"));
      }
    } else {
      st.bold(G.toolName);
    }
    if (G.kind == nexus::ToolGroupKind::Mutation && !G.path.empty())
      st.colored(" (" + G.path + ")", theme.secondary);
    // The glyph: an exploration group folds at ANY count ✓; a mutation
    // group folds from two ✓.
    if (G.kind == nexus::ToolGroupKind::Exploration || G.count >= 2)
      st.colored(G.expanded ? "  ▾" : "  ▸", theme.input_placeholder);
    G.headerBody->set_styled(st);
    fitPara(G.headerBody, transcript->width - G.gutterWidth);
    if (G.headerRow) G.headerRow->fixed_height = G.headerBody->fixed_height;
    T.parts.part(G.headerRowPart).markDirty();
  };

  /// THE SAME-FILE FOLD's line growth ✓ — the member line IS the call ✓:
  /// its label rebuilds with the ×N count (successive same-file actions
  /// fold into ONE line ✓). The row's height follows the body ✓.
  auto growMemberLine = [&](PaintTarget& T, ToolGroup::MemberLine& ml) {
    if (!ml.body || ml.part < 0) return;
    StyledText st;
    st.bold(ml.name);
    if (!ml.marquee.empty())
      st.colored("(" + ml.marquee + ")", theme.secondary);
    st.colored(" ×" + std::to_string(ml.count), theme.secondary);
    ml.body->set_styled(st);
    fitPara(ml.body, transcript->width - ml.gutterWidth);
    if (ml.row) ml.row->fixed_height = ml.body->fixed_height;
    T.parts.part(ml.part).markDirty();
  };

  auto toggleToolGroup = [&](const std::shared_ptr<ToolGroup>& g,
                             PaintTarget* owner) {
    if (!g) return;
    if (g->kind != nexus::ToolGroupKind::Exploration && g->count < 2)
      return;  // a lone mutation call has nothing to fold ✓ — an
               // exploration group folds even at ONE ✓.
    PaintTarget& T = owner ? *owner : *curTarget;
    g->expanded = !g->expanded;
    for (int pid : g->childPartIds) {
      if (pid < 0 || pid >= T.parts.parts()) continue;
      if (g->expanded) T.parts.show(pid);
      else T.parts.hide(pid);
    }
    updateGroupHeader(T, *g);
    requestInputFocus();
  };

  // Render a structured tool event into transcript rows (claudex tool style):
  //   start  → "● name(args-preview)"   — dim dot (pending)
  //   end    → matching row's dot turns green (red on error), plus the
  //            child result row "  ↳  <first 3 lines> … +N more lines"
  auto renderToolEvent = [&](const agent::AgentEvent& ev) {
    if (ev.type == agent::AgentEvent::ToolCallStart) {
      // opencode part flow: reasoning ends BEFORE the tool call runs
      // (processor.ts: reasoning-end → tool-call). Park the live segment
      // — the body stays rendered in show mode, the header settles —
      // then tool rows append BELOW it and post-tool reasoning opens a
      // FRESH block below those (think → act → think → act). No-op when
      // no thinking block is live (collapseThinking early-returns).
      collapseThinking();
      // ROUND BOUNDARY: clear the streamed-envelope buffer. THE
      // duplicate-reply root cause (live-proven 2026-10-12): feed.content
      // accumulated across rounds, and the reply extractor anchors the FIRST
      // message in the buffer, so every later round's fresh live row
      // re-extracted and repainted round-1's message verbatim (the log
      // showed the text in ONE envelope only — our accumulation, not a
      // model re-emit). Each round's stream must anchor its OWN envelope.
      // THE FEED IS THE MAIN'S (the parent streams into it): a LANE's tool
      // event must NOT clear the parent's accumulated content ✓ (the lane
      // has no feed — its events carry their own text ✓).
      if (ev.childSession.empty()) {
        std::lock_guard<std::mutex> lk(feed.m);
        feed.content.clear();
      }
      // SETTLE the live reply row: its streamed content is final for
      // this envelope (already processed by the operator). Consumed +
      // handle-dropped so the turn's FINAL ReplyChunk never overwrites
      // it and the NEXT envelope's stream opens a FRESH row — the settled
      // row stays painted where it streamed (above the tool rows).
       if (curTarget->live.liveReplyPara) {
         curTarget->live.liveConsumed = true;
         curTarget->live.replyParkArmed = true;  // fresh round: re-arm the once-per-reply park
         traceScroll("park: armed (round boundary)");
         curTarget->live.liveReplyPara.reset();
         curTarget->live.liveReplyRow.reset();
       }
      // --- TOOL GROUPING (opencode-style folding, the 2026-12-28 plan) ---
      // The group class decides: a compatible open group ABSORBS this
      // call (its rows paint then HIDE while collapsed; the header grows
      // ×N); a fresh class OPENS a group on this row (the header — its
      // click toggles the fold once a joiner arrives); incompatible or
      // None CLOSES the open group. Adjacency is proven by part-id
      // contiguity (the registry is append-only ⇒ the group's last
      // painted part must STILL be the newest) + no steer pin.
      const nexus::ToolGroupKind gKind = nexus::toolGroupKind(ev.toolName);
      const std::string gPath = nexus::toolGroupPath(ev.toolArg);
      if (curTarget->openGroup) {
        const auto& G0 = *curTarget->openGroup;
        if (G0.lastPaintPart != curTarget->parts.parts() - 1 ||
            curTarget->parts.hasPendingSteerPins() ||
            !nexus::toolGroupCompatible(G0.kind, G0.path, gKind, gPath))
          curTarget->openGroup.reset();
      }
      const bool joining = curTarget->openGroup != nullptr;
      // A mutation joiner paints no row ✓ — the fold is the header +
      // the single body ✓. The bookkeeping still runs ✓ (the count,
      // the label, the membership — the -1 sentinel needs no rebase ✓).
      const bool mutationJoiner =
          joining &&
          curTarget->openGroup->kind == nexus::ToolGroupKind::Mutation;
      if (mutationJoiner) {
        auto& G = *curTarget->openGroup;
        G.count++;
        bool counted = false;
        for (auto& tc : G.toolCounts)
          if (tc.first == ev.toolName) {
            tc.second++;
            counted = true;
            break;
          }
        if (!counted) G.toolCounts.push_back({ev.toolName, 1});
        G.pendingResults++;
        if (!ev.toolCallId.empty()) G.callRowParts[ev.toolCallId] = -1;
        updateGroupHeader(*curTarget, G);
      } else {
      // The exploration label row — drawn ABOVE the call line when a
      // fresh exploration group opens ✓ (every call line, the first one
      // included, is a child ✓). The body is a placeholder; the creation
      // branch fills it through updateGroupHeader ✓.
      std::shared_ptr<Horizontal> labelRow;
      std::shared_ptr<ClickableParagraph> labelBody;
      int labelGutterWidth = 2;
      if (gKind == nexus::ToolGroupKind::Exploration && !joining) {
        StyledText placeholder;
        placeholder.add(" ");
        auto lgr = addGutterRow("● ", theme.secondary, placeholder,
                                /*clickableBody=*/true);
        labelRow = lgr.row;
        labelBody = std::static_pointer_cast<ClickableParagraph>(lgr.body);
        labelGutterWidth = lgr.gutter->fixed_width;
      }
      // The GAP part (the blank line addGutterRow lays BEFORE the row —
      // the per-call spacing the operator expects ✓): its id is captured
      // by the part-count delta ✓ (robust to gapBeforeBlockRow's
      // first-row guard ✓). The joiner's gap FOLDS with the group (a
      // child part ✓ — hidden while collapsed, shown while expanded);
      // the header's gap stays visible (it precedes the group ✓).
      const int partsBefore = curTarget->parts.parts();
      // THE SAME-FILE FOLD ✓ — an exploration joiner reading the SAME
      // path as an existing member line GROWS that line (×N) instead of
      // painting a new one ✓: successive same-file actions fold into ONE
      // line ✓. The decision precedes the paint ✓ (the fold paints no
      // row — like the mutation joiner ✓).
      int foldLinePart = -1;
      if (joining &&
          curTarget->openGroup->kind == nexus::ToolGroupKind::Exploration &&
          gKind == nexus::ToolGroupKind::Exploration &&
          ev.toolName == "read_file" && !gPath.empty()) {
        auto it = curTarget->openGroup->memberLines.find(gPath);
        if (it != curTarget->openGroup->memberLines.end()) {
          it->second.count++;
          foldLinePart = it->second.part;
        }
      }
      // The call row — the fold paints none ✓ (the existing line grows;
      // its widgets are already known ✓).
      std::shared_ptr<Horizontal> callRow;
      std::shared_ptr<ClickableParagraph> callBody;
      int callGutterWidth = 2;
      int rowPart = -1;
      bool gapAdded = false;
      if (foldLinePart < 0) {
        // The call line's display name — "patch" paints as "edit"; every
        // model-facing surface keeps the real name ✓.
        const std::string displayName =
            ev.toolName == "patch" ? "edit" : ev.toolName;
        StyledText st;
        st.bold(displayName);
        const std::string marquee =
            nexus::toolArgMarquee(ev.toolName, ev.toolArg);
        if (!marquee.empty())
          st.colored("(" + marquee + ")", theme.secondary);
        auto gr = addGutterRow(
            "● ", theme.secondary, st,
            /*clickableBody=*/gKind != nexus::ToolGroupKind::None);
        callRow = gr.row;
        callBody = std::dynamic_pointer_cast<ClickableParagraph>(gr.body);
        callGutterWidth = gr.gutter->fixed_width;
        const std::string rowLabel =
            ev.toolName + (marquee.empty() ? "" : " (" + marquee + ")");
        curTarget->liveRows.push_back(
            {gr.gutter, ev.toolName, rowLabel, gr.body, false, gr.row,
             ev.toolCallId});
        // THE CALL-ID KEY (the 2026-11-22 bundle, Task 4): the call row's
        // part id is remembered under the NATIVE call id ✓ — the end event
        // anchors ITS result under ITS OWN call row through it ✓ (FIFO per
        // id ✓ — a repeated id still pairs in order ✓).
        if (!ev.toolCallId.empty()) {
          const int callPartId = curTarget->partOf(gr.row);
          if (callPartId >= 0)
            curTarget->callParts[ev.toolCallId].push_back(callPartId);
        }
        rowPart = curTarget->partOf(gr.row);
        gapAdded = rowPart > partsBefore;  // a gap part precedes the row
      }
      if (joining) {
        auto& G = *curTarget->openGroup;
        G.count++;
        // The per-tool counts + the pending tally ✓ (the label ✓).
        bool counted = false;
        for (auto& tc : G.toolCounts)
          if (tc.first == ev.toolName) {
            tc.second++;
            counted = true;
            break;
          }
        if (!counted) G.toolCounts.push_back({ev.toolName, 1});
        G.pendingResults++;
        if (foldLinePart >= 0) {
          // THE FOLD ✓ — the call joins the existing line ✓: no row, no
          // gap, no hide ✓ (the line rides the group's visibility ✓);
          // the call id rides the membership ✓ (the -1 sentinel: no own
          // row ✓); the line GROWS (×N ✓).
          if (!ev.toolCallId.empty()) G.callRowParts[ev.toolCallId] = -1;
          auto it = G.memberLines.find(gPath);
          if (it != G.memberLines.end())
            growMemberLine(*curTarget, it->second);
        } else {
          if (gapAdded) G.childPartIds.push_back(partsBefore);  // the gap folds ✓
          G.childPartIds.push_back(rowPart);
          if (!ev.toolCallId.empty()) G.callRowParts[ev.toolCallId] = rowPart;
          G.lastPaintPart = rowPart;
          if (!G.expanded) {
            if (gapAdded) curTarget->parts.hide(partsBefore);
            curTarget->parts.hide(rowPart);
          }
          // THE SAME-FILE FOLD's registration ✓ — a read line painted in
          // an exploration group owns its path ✓ (a later same-path join
          // folds into it ✓).
          if (gKind == nexus::ToolGroupKind::Exploration &&
              ev.toolName == "read_file" && !gPath.empty() && callRow) {
            ToolGroup::MemberLine ml;
            ml.part = rowPart;
            ml.count = 1;
            ml.row = callRow;
            ml.body = callBody;
            ml.gutterWidth = callGutterWidth;
            ml.name = ev.toolName;
            ml.marquee = nexus::toolArgMarquee(ev.toolName, ev.toolArg);
            G.memberLines[gPath] = std::move(ml);
          }
          // The joiner's row clicks toggle the group too ✓ (any row of the
          // fold is a handle). The weak_ptr + owner ride BY VALUE (the
          // lambda outlives the paint ✓); toggleToolGroup rides by
          // reference — main scope, alive for every click ✓ (the
          // toggleResult pattern ✓).
          if (callBody) {
            std::weak_ptr<ToolGroup> wg = curTarget->openGroup;
            PaintTarget* owner = curTarget;
            callBody->on_activate = [wg, owner, &toggleToolGroup]() {
              toggleToolGroup(wg.lock(), owner);
            };
          }
        }
        updateGroupHeader(*curTarget, G);
      } else if (gKind == nexus::ToolGroupKind::Exploration) {
        // The label row is the header; EVERY call line — the first one
        // included — is a child ✓. Born COLLAPSED ✓: this call's own row
        // (+ its gap) is the first child and hides now ✓; the label row
        // stays visible ✓.
        auto g = std::make_shared<ToolGroup>();
        g->kind = gKind;
        g->expanded = false;
        g->path = gPath;
        g->toolName = ev.toolName;
        g->toolCounts.push_back({ev.toolName, 1});
        g->pendingResults = 1;
        g->headerRow = labelRow;
        g->headerBody = labelBody;
        g->headerRowPart = curTarget->partOf(labelRow);
        g->gutterWidth = labelGutterWidth;
        if (!ev.toolCallId.empty()) g->callRowParts[ev.toolCallId] = rowPart;
        if (gapAdded) g->childPartIds.push_back(partsBefore);
        g->childPartIds.push_back(rowPart);
        g->lastPaintPart = rowPart;
        // THE SAME-FILE FOLD's seed ✓ — the first read of a path owns
        // its line ✓; same-path joiners grow it ✓.
        if (ev.toolName == "read_file" && !gPath.empty() && callRow) {
          ToolGroup::MemberLine ml;
          ml.part = rowPart;
          ml.count = 1;
          ml.row = callRow;
          ml.body = callBody;
          ml.gutterWidth = callGutterWidth;
          ml.name = ev.toolName;
          ml.marquee = nexus::toolArgMarquee(ev.toolName, ev.toolArg);
          g->memberLines[gPath] = std::move(ml);
        }
        curTarget->groups.push_back(g);
        curTarget->openGroup = g;
        updateGroupHeader(*curTarget, *g);
        if (gapAdded) curTarget->parts.hide(partsBefore);
        curTarget->parts.hide(rowPart);
        std::weak_ptr<ToolGroup> wg = g;
        PaintTarget* owner = curTarget;
        if (g->headerBody)
          g->headerBody->on_activate = [wg, owner, &toggleToolGroup]() {
            toggleToolGroup(wg.lock(), owner);
          };
      } else if (gKind == nexus::ToolGroupKind::Mutation) {
        auto g = std::make_shared<ToolGroup>();
        g->kind = gKind;
        // Born EXPANDED ✓ — the single accumulated body is visible
        // without a click ✓; the header is the first call's own row +
        // the path (the count lives in the body's diff sections ✓);
        // joiners paint no line ✓.
        g->expanded = true;
        g->path = gPath;
        g->toolName = ev.toolName;
        g->headerRowPart = rowPart;
        g->headerRow = callRow;
        g->headerBody = callBody;
        g->gutterWidth = callGutterWidth;
        if (!ev.toolCallId.empty()) g->callRowParts[ev.toolCallId] = rowPart;
        g->lastPaintPart = rowPart;
        g->toolCounts.push_back({ev.toolName, 1});
        g->pendingResults = 1;
        curTarget->groups.push_back(g);
        curTarget->openGroup = g;
        std::weak_ptr<ToolGroup> wg = g;
        PaintTarget* owner = curTarget;
        if (g->headerBody)
          g->headerBody->on_activate = [wg, owner, &toggleToolGroup]() {
            toggleToolGroup(wg.lock(), owner);
          };
      }
      }  // the mutationJoiner guard ✓ — the record below runs for ALL
         // starts ✓ (joiners included ✓).
      /// Plan-C record (see recordTranscript): the start row is painted —
      /// persist its twin. `arg` holds the ENGINE's arg preview (not the
      /// marquee): replay re-runs toolArgMarquee on it so the painted row
      /// is rebuilt through the same renderer, not from a frozen string.
      {
        rapidjson::Document payload;
        payload.SetObject();
        auto& a = payload.GetAllocator();
        payload.AddMember("name", nexus::makeString(ev.toolName, a), a);
        payload.AddMember("arg", nexus::makeString(ev.toolArg, a), a);
        // THE CALL ID (the 2026-11-22 bundle, Task 4): it rides the record
        // ✓ so the replay anchors the result under ITS OWN call row ✓.
        if (!ev.toolCallId.empty())
          payload.AddMember("call_id", nexus::makeString(ev.toolCallId, a),
                            a);
        curTarget->record("tool_start", payload);
      }
    } else if (ev.type == agent::AgentEvent::ToolCallEnd) {
      // Resolve the matching start row (FIFO by name: the tool loop is
      // strictly sequential on the worker thread).
      const nexus::ResultPreview pvR =
          nexus::toolResultPreview(ev.toolResult, ev.isError);
      const std::string& preview = pvR.text;
      const int hidden = pvR.hidden;
      const std::string& note = pvR.note;
      const bool isErr = pvR.error;
      bool matched = false;
      // THE CALL-ID PAIRING (the 2026-11-22 bundle, Task 4): the end
      // event resolves ITS OWN call row through the NATIVE call id ✓ —
      // two same-round calls of the SAME name no longer race for the
      // first unresolved row ✓. The FIFO-by-name pairing stays the
      // fallback for an id-less call ✓ (a malformed entry ✓).
      if (!ev.toolCallId.empty()) {
        for (auto& tr : curTarget->liveRows) {
          if (tr.resolved || tr.callId != ev.toolCallId) continue;
          tr.resolved = true;
          tr.dot->fg_color = isErr ? theme.error : theme.success;
          curTarget->markDirty(tr.row);
          matched = true;
          break;
        }
      }
      if (!matched) {
        for (auto& tr : curTarget->liveRows) {
          if (tr.resolved || tr.name != ev.toolName) continue;
          tr.resolved = true;
          tr.dot->fg_color = isErr ? theme.error : theme.success;
          // Buffer path: the dot recolor is a WIDGET mutation — the row's
          // part must re-render or the cached cells keep the pending color
          // forever (the operator's "dots never turn green/red" report:
          // the stock walk repainted this for free; parts need the mark).
          curTarget->markDirty(tr.row);
          matched = true;
          break;
        }
      }
      // Result body renderer, shared by the initial collapsed paint and
      // the click-to-expand toggle. Collapsed: 3-line fold + "… +N (click
      // to expand)". Expanded: the full payload (bounded by the engine's
      // preview cap) + "(click to collapse)". edit_file diffs color
      // through MiniHighlight's diff roles in BOTH states.
      if (matched || !curTarget->liveRows.empty()) {
        // Normal case: hang under its call row via the ↳ gutter, with a
        // CLICKABLE body that toggles collapsed/expanded.
        // --- TOOL GROUPING (the 2026-12-29 OPENCODE-PARITY ruling): a
        // grouped call's result body is NEVER drawn — opencode's group
        // is the summary header + the bare call lines and NOTHING else
        // ✓ (the per-call ↳ bodies were the operator's "multiple tool
        // calls in the grouping" report ✓). The member's result still
        // RECORDS below ✓ (replay consistency ✓) and steps the label's
        // pending tally ✓ — handled BEFORE this gate so no body paints.
        const bool inGroup =
            curTarget->openGroup && !ev.toolCallId.empty() &&
            curTarget->openGroup->callRowParts.count(ev.toolCallId) > 0;
        if (inGroup) {
          auto& G = *curTarget->openGroup;
          if (G.pendingResults > 0) --G.pendingResults;
          // The label updates at ANY exploration count ✓ (a lone group's
          // label flips Exploring → Explored on its result ✓); a mutation
          // group's header relabels from two ✓.
          if (G.count >= 2 || G.kind == nexus::ToolGroupKind::Exploration)
            updateGroupHeader(*curTarget, G);
          if (G.kind == nexus::ToolGroupKind::Mutation) {
            // THE FOLD'S SINGLE BODY ✓ — rebuilt from the member
            // results on EVERY arrival: at count 1 the body IS the
            // member's own result ✓; from two on, ONE synthesized
            // summary heads the joined diff portions ✓ (each member's
            // summary line — the first line ✓ the renderer's own
            // convention — is stripped ✓; a single-line result (an
            // error ✓) stays whole ✓).
            G.memberResults.push_back(ev.toolResult);
            G.resultText.clear();
            if (G.count <= 1) {
              G.resultText = G.memberResults.front();
            } else {
              // The summary carries NO count ✓ — the body's diff
              // sections denote it ✓ (the operator's ruling).
              G.resultText = "Edited " + G.path + "\n";
              for (const auto& mr : G.memberResults) {
                const std::size_t nl = mr.find('\n');
                G.resultText += (nl == std::string::npos)
                                    ? mr
                                    : mr.substr(nl + 1);
              }
            }
            if (G.bodyPart < 0) {
              auto gr = addGutterRow(
                  "  ↳  ", theme.input_placeholder,
                  nexus::buildResultBody(G.toolName, G.resultText, false, true,
                                         std::string(), transcript->width),
                  /*clickableBody=*/true, /*blockGap=*/false);
              const int bodyPart = curTarget->partOf(gr.row);
              if (bodyPart >= 0 && G.headerRowPart >= 0)
                curTarget->parts.anchorResultAfter(G.headerRowPart, bodyPart);
              G.bodyPart = bodyPart;
              // The body IS the group's newest painted part — the next
              // joiner's contiguity check keys off it ✓.
              G.lastPaintPart = bodyPart;
              G.childPartIds.push_back(bodyPart);
              if (!G.expanded) curTarget->parts.hide(bodyPart);
              curTarget->expandables.push_back(
                  {gr.row, gr.body, ev, true, gr.gutter->fixed_width,
                   std::string(), std::string()});
              G.bodyExpandIdx = (int)curTarget->expandables.size() - 1;
              std::static_pointer_cast<ClickableParagraph>(gr.body)
                  ->on_activate =
                      [&, idx = G.bodyExpandIdx, owner = curTarget]() {
                        toggleResult(idx, owner);
                      };
            } else if (G.bodyExpandIdx >= 0 &&
                       G.bodyExpandIdx < (int)curTarget->expandables.size()) {
              auto& r = curTarget->expandables[G.bodyExpandIdx];
              r.ev.toolResult = G.resultText;
              repaintResultBody(*curTarget, r, r.expanded);
            }
          }
          // Exploration members paint NOTHING ✓ — the bare call lines
          // ARE the group's expanded content ✓.
        } else {
        auto gr = addGutterRow("  ↳  ", theme.input_placeholder,
                               nexus::buildResultBody(ev.toolName, ev.toolResult, ev.isError, false, std::string(), transcript->width),
                               /*clickableBody=*/true, /*blockGap=*/false);
        // THE ANCHOR (the 2026-11-22 bundle, Task 4): the result row
        // paints DIRECTLY UNDER ITS OWN call row ✓ (the paint order moves
        // it there ✓ — the registry stays append-only ✓). The call id is
        // the NATIVE one ✓ (FIFO per id ✓ — a repeated id still pairs in
        // order ✓).
        if (!ev.toolCallId.empty()) {
          auto it = curTarget->callParts.find(ev.toolCallId);
          if (it != curTarget->callParts.end() && !it->second.empty()) {
            const int callPartId = it->second.front();
            it->second.pop_front();
            const int resultPartId = curTarget->partOf(gr.row);
            if (resultPartId >= 0)
              curTarget->parts.anchorResultAfter(callPartId, resultPartId);
          }
        }
        curTarget->expandables.push_back({gr.row, gr.body, ev, false,
                                     gr.gutter->fixed_width, ev.jobId,
                                     std::string()});
        const size_t idx = curTarget->expandables.size() - 1;
        // THE JOB KEY (structured ✓): the launch row is keyed by the job
        // id the tool event carried ✓ — the settle event flips THAT row
        // ✓ (no text matching ✓).
        if (!ev.jobId.empty()) curTarget->jobRows[ev.jobId] = idx;
        std::static_pointer_cast<ClickableParagraph>(gr.body)->on_activate =
            [&, idx, owner = curTarget]() { toggleResult(idx, owner); };
        }  // the group member's result painted NOTHING ✓ — the tally and
           // the label stepped in the branch above ✓.
      } else {
        // Orphan finish (start event missed, e.g. mid-turn collapse): show
        // the result with the tool name so it isn't free-floating.
        StyledText named;
        named.bold(ev.toolName).add(": ");
        named.colored(preview, isErr ? theme.error : theme.secondary);
        addGutterRow("● ", isErr ? theme.error : theme.success, named);
      }
      /// Plan-C record: the end row is painted — persist its twin. The
      /// payload carries the engine-capped result preview (never the full
      /// tool output) plus the display fields replay needs to rebuild the
      /// collapsed/expandable row through this same renderer.
      {
        rapidjson::Document payload;
        payload.SetObject();
        auto& a = payload.GetAllocator();
        payload.AddMember("name", nexus::makeString(ev.toolName, a), a);
        payload.AddMember("preview", nexus::makeString(ev.toolResult, a), a);
        payload.AddMember(
            "bytes",
            nexus::makeInt64(static_cast<int64_t>(ev.resultBytes)), a);
        payload.AddMember("more_lines", nexus::makeInt(ev.resultMoreLines), a);
        payload.AddMember("is_error", nexus::makeBool(ev.isError), a);
        // THE JOB KEY (structured ✓): the launch row's job id rides in the
        // record ✓ — the replay keys the row by it ✓ (the settle twin
        // flips it ✓).
        if (!ev.jobId.empty())
          payload.AddMember("job_id", nexus::makeString(ev.jobId, a), a);
        // THE CALL ID (the 2026-11-22 bundle, Task 4): it rides the record
        // ✓ so the replay anchors the result under ITS OWN call row ✓.
        if (!ev.toolCallId.empty())
          payload.AddMember("call_id", nexus::makeString(ev.toolCallId, a),
                            a);
        curTarget->record("tool_end", payload);
      }
    }
  };

  /// Plan C replay (resume / session switch): rebuild the transcript for
  /// `sid` from its recorded events by streaming them through the SAME
  /// painters, with `replayingTranscript` set so the record hooks stay
  /// silent (a replay must not re-record itself). `clearFirst` resets
  /// rows + part registry + per-turn live state — REQUIRED on a mid-run
  /// session switch (the buffer holds the previous session's rows);
  /// SKIPPED at process boot (the buffer is empty and the ready banner
  /// already painted at the top: the replay APPENDS below it — the
  /// claude-code shape, live LogoHeader above restored history). Corrupt
  /// payloads are SKIPPED — a broken row never breaks a resume. Sessions
  /// with NO events fall back to coarse reconstruction from
  /// conversation_history (user/assistant rows only) + one honest info
  /// row; a session with neither paints nothing. UI-thread only (same
  /// contract as its painters).
  auto replayInto = [&](const std::string& sid, bool clearFirst,
                         PaintTarget* target) {
    replayingTranscript = true;
    // THE REPLAY TARGET (the 2026-11-16 parity task 4 — the operator's
    // ruling: "we need subagent replay also" ✓): the MAIN's replay paints
    // into the main's target ✓ (byte-identical ✓); a CHILD session ALSO
    // replays into its LANE ✓ (the lane is the child's view ✓ — 1:1 with
    // the main ✓). The swap is SCOPED ✓.
    PaintTarget* savedReplayTarget = curTarget;
    if (target) curTarget = target;
    struct ReplayTargetRestore {
      PaintTarget** slot;
      PaintTarget* saved;
      ~ReplayTargetRestore() { *slot = saved; }
    } replayRestore{&curTarget, savedReplayTarget};

    if (clearFirst) {
      // THE PROMPT HISTORY (opencode's ✓ — the 2026-11-22 bundle, Task 6
      // ✓): a session switch RESEEDS the history from the session's own
      // prompts ✓ (the replay's you-rows ✓ — the same set the live path
      // records ✓). The MAIN's target only ✓ — a LANE's replay must not
      // touch the operator's history ✓ (the lane's prompts are the
      // parent's ✓ — the child's composer is read-only ✓).
      if (curTarget == &mainTarget) promptHistory.reset();
      // Clear what the transcript owns: rows, parts, the widget→part map,
      // and every per-turn live structure (a stale curTarget->live.liveReplyPara would make
      // the next real reply overwrite a replayed row).
      curTarget->clearRows();
      curTarget->parts.clearParts();
      curTarget->widgetToPart.clear();
      transcript->drag_anchor_y_ = -1;
      curTarget->liveRows.clear();
      curTarget->expandables.clear();
      curTarget->jobRows.clear();  // the job-id keys belong to the OLD session's rows ✓
      curTarget->groups.clear();   // the groups belong to the OLD session's rows ✓
      curTarget->openGroup.reset();
      curTarget->live.collapsedThink.clear();
      curTarget->live.liveReplyPara.reset();
      curTarget->live.liveReplyRow.reset();
      curTarget->live.liveConsumed = false;
      curTarget->live.replyParkArmed = true;  // re-armed park = normal first-reply behavior
      curTarget->live.thinkingPara.reset();
      curTarget->live.thinkHeaderPara.reset();
      curTarget->live.thinkTailPara.reset();
      curTarget->live.reasonSpansCache = StyledText();
      curTarget->live.reasonRenderedUpTo.clear();
      curTarget->live.reasonClosedDirty = false;
      // THE FEED IS THE MAIN'S ✓ — a LANE's replay must not clear the
      // parent's live stream ✓.
      if (curTarget == &mainTarget) {
        std::lock_guard<std::mutex> lk(feed.m);
        feed.reasoning.clear();
        feed.content.clear();
        feed.dirty = false;
      }
      // THE MAIN'S TAIL-FOLLOW (the main's view only ✓): a LANE's replay
      // must not clear the operator's manual hold ✓ nor re-arm the main's
      // follow ✓ (the review's M8 ✓).
      if (curTarget == &mainTarget)
        rearmFollow();  // the rebuilt transcript tail-follows by default
    }

    std::vector<nexus::ContextManager::TranscriptEvent> events;
    {
      nexus::ContextManager reader(cfg.dbPath);
      events = reader.getTranscriptEvents(sid);
    }
    // Pathological guard (design): keep the MOST RECENT events only.
    constexpr size_t kReplayEventCap = 5000;
    if (events.size() > kReplayEventCap)
      events.erase(events.begin(),
                   events.end() - static_cast<std::ptrdiff_t>(kReplayEventCap));

    if (events.empty()) {
      // Pre-table session: coarse engine rows (never full fidelity — the
      // honest info row says so). A fresh session has neither and paints
      // nothing.
      std::vector<nexus::Message> hist;
      {
        nexus::ContextManager reader(cfg.dbPath);
        hist = reader.getHistory(sid, 200);
      }
      if (!hist.empty()) {
        appendLine("·info",
                   "[replay: session predates transcript events — showing "
                   "engine rows only]");
        for (const auto& m : hist) {
          if (m.role == "user" && m.content.rfind("Tool results:", 0) != 0) {
            appendLine("you", m.content);
            // THE PROMPT HISTORY's SEED (the legacy pre-table path ✓ — the
            // main's target only ✓).
            if (curTarget == &mainTarget) promptHistory.append(m.content);
          } else if (m.role == "assistant" && !m.content.empty())
            addAgentRow(m.content);  // empty tool-round rows paint nothing
        }
      }
      replayingTranscript = false;
      return;
    }

    /// The anchored open-thought block (the two-event protocol): live
    /// opens ONE thinking block at a time, so a single slot suffices —
    /// thought_open reserves it, the next thought_settled fills it. A
    /// second open without a settle between drops the orphan (the
    /// session died before its body was recorded).
    std::shared_ptr<Paragraph> replayOpenThought;
    for (const auto& e : events) {
      rapidjson::Document payload;
      if (!nexus::parseJson(e.payload, payload) || !payload.IsObject())
        continue;  // corrupt row: skip, never break the resume
      if (e.kind == "line") {
        const std::string who = nexus::getString(payload, "who");
        const std::string text = nexus::getString(payload, "text");
        if (who == "agent")
          addAgentRow(text);  // markdown + ● gutter, same as live replies
        else {
          appendLine(who, text);
          // THE PROMPT HISTORY's SEED (the 2026-11-22 bundle, Task 6 ✓):
          // the replayed you-rows ARE the submitted prompts ✓ (the main's
          // target only ✓ — a lane's replay must not touch it ✓).
          if (who == "you" && curTarget == &mainTarget)
            promptHistory.append(text);
        }
      } else if (e.kind == "tool_start") {
        agent::AgentEvent ev;
        ev.type = agent::AgentEvent::ToolCallStart;
        ev.toolName = nexus::getString(payload, "name");
        ev.toolArg = nexus::getString(payload, "arg");
        // THE CALL ID (the 2026-11-22 bundle, Task 4): the replayed rows
        // anchor the result under ITS OWN call row through it ✓ — without
        // it a resumed session would lose the anchor ✓.
        ev.toolCallId = nexus::getString(payload, "call_id");
        renderToolEvent(ev);
      } else if (e.kind == "tool_end") {
        agent::AgentEvent ev;
        ev.type = agent::AgentEvent::ToolCallEnd;
        ev.toolName = nexus::getString(payload, "name");
        ev.toolResult = nexus::getString(payload, "preview");
        ev.resultBytes = static_cast<std::size_t>(
            nexus::getInt64(payload, "bytes"));
        ev.resultMoreLines = nexus::getInt(payload, "more_lines");
        ev.isError = nexus::getBool(payload, "is_error");
        ev.jobId = nexus::getString(payload, "job_id");
        ev.toolCallId = nexus::getString(payload, "call_id");
        renderToolEvent(ev);
      } else if (e.kind == "job_settled") {
        // THE FLIP TWIN (replay ✓): the row that launched the job flips to
        // its settled line ✓ — the replay shows "completed", not "started"
        // ✓. The lookup is BY ID ✓ (the recorded job_id ✓).
        const std::string jobId = nexus::getString(payload, "id");
        auto it = curTarget->jobRows.find(jobId);
        if (it != curTarget->jobRows.end()) {
          auto& r = curTarget->expandables[it->second];
          const std::string status = nexus::getString(payload, "status");
          const std::string detail = nexus::getString(payload, "detail");
          r.settledLine =
              nexus::jobSettledLine(jobId, status, detail);
          r.body->set_styled(
              nexus::buildResultBody(r.ev.toolName, r.ev.toolResult, r.ev.isError, r.expanded, r.settledLine, transcript->width));
          fitPara(r.body, transcript->width - r.gutterWidth);
          if (r.row) r.row->fixed_height = r.body->fixed_height;
          curTarget->markDirty(r.row);
        }
      } else if (e.kind == "compaction_summary") {
        // THE COMPACTION SUMMARY'S ROW (replay ✓): the SAME painter as the
        // live path ✓ (the banner + the markdown body ✓ — byte-identical to
        // the live row ✓). The recorder is silent during the replay ✓ (the
        // replay never re-records itself ✓).
        //
        // THE BANNER'S COUNTS: the recorded payload carries them ✓ (a row
        // recorded before the banner existed has none → the banner drops
        // the usage suffix ✓).
        appendCompactionSummary(nexus::getString(payload, "text"),
                                nexus::getInt64(payload, "inTokens"),
                                nexus::getInt64(payload, "outTokens"));
      } else if (e.kind == "thought_open") {
        /// Position anchor (the two-event protocol): the block opened
        /// HERE live — above the tool rows that stream after it. Reserve
        /// the live position with the same gap + hidden para the live
        /// open paints; the settle fills it IN PLACE. A block whose
        /// settle never arrived (crash mid-thought) paints nothing —
        /// the body was never recorded.
        gapBeforeBlockRow();
        auto para = appendPara(StyledText(), /*clickable=*/true);
        para->visible = false;  // hidden until the settle fills it
        replayOpenThought = para;
      } else if (e.kind == "thought_settled") {
        // Rebuild the parked block exactly like collapseThinking's settle:
        // the done-header + the body markdown in ONE paragraph, forced
        // visible, through the SAME builder (the park and the replay paint
        // identically).
        // dur: absent in rows recorded before the hook persisted it -
        // pass the UNKNOWN sentinel so the header omits the timer
        // instead of painting a fake 0ms.
        const std::string title = nexus::getString(payload, "title");
        const float dur = payload.HasMember("dur")
                              ? static_cast<float>(
                                    nexus::getDouble(payload, "dur"))
                              : -1.0f;
        // The recorded body is the RAW reasoning text (capped) - the
        // builder splits it (the title is never painted twice).
        const std::string rawBody = nexus::getString(payload, "body");
        std::shared_ptr<Paragraph> para;
        if (replayOpenThought) {
          // Fill the anchored block at its live position.
          para = replayOpenThought;
          replayOpenThought.reset();
        } else {
          // Legacy rows (recorded before the two-event protocol): the
          // block paints at the settle event's position - with the
          // same single-blank segment gap every live block row gets
          // ("consistent single space between segments", operator
          // ruling 2026-10-23; the live open's gapBeforeBlockRow).
          gapBeforeBlockRow();
          para = appendPara(StyledText(), /*clickable=*/true);
        }
        nexus::ThinkBlock blk;
        blk.para = para;
        blk.full = rawBody;
        blk.title = title;
        blk.dur = dur;
        // THE MASTER MODE AT REPLAY TIME (the per-block state is UI state -
        // it is not persisted: a replayed block starts expanded iff the
        // master is on).
        blk.expanded = showThinking;
        rebuildThinkBlock(*curTarget, blk);
        curTarget->live.collapsedThink.push_back(blk);
        // THE ROW'S OWN TOGGLE (the click handler - the owner is this
        // target; the lane's target address is stable).
        attachThinkToggle(curTarget, blk.para);
      }
    }
    // The replayed tool rows are settled history — drop the live per-turn
    // tracker (curTarget->expandables SURVIVES: click-to-expand handlers index
    // it; every replayed entry is resolved=true so a stale row can never
    // match a future ToolCallEnd anyway — this is hygiene, not a fix).
    curTarget->liveRows.clear();

    replayingTranscript = false;
  };
  // THE SESSION REPLAY (the 2026-11-16 parity task 4 — the operator's
  // ruling: "we need subagent replay also" ✓): the MAIN's view replays the
  // session ✓ (byte-identical ✓) AND, when the session has a LANE ✓, the
  // lane replays it too ✓ — the lane is that session's view ✓ (1:1 with
  // the main ✓: both views show the same transcript ✓).
  auto replayTranscriptForSession = [&](const std::string& sid, bool clearFirst) {
    replayInto(sid, clearFirst, /*target=*/nullptr);
    auto laneIt = childLanes.find(sid);
    if (laneIt != childLanes.end())
      replayInto(sid, clearFirst, &laneIt->second.target);
  };

  /// Child lanes (the 2026-10-26 plan, Task 3): ChildActivity events
  /// arrive via the same App::post marshaling as every other agent
  /// event; each routes to the child's OWN lane — the main transcript
  /// only gains the background affordance row. Rows record under the
  /// CHILD session so `--session <child>` replays them through the
  /// standard machinery.
  /// THE LIVE PAINT (the 2026-11-16 parity task 3) — declared here, defined
  /// below (the lane's painter calls it ✓). One painter, many targets ✓: the
  /// TEXT comes from the caller (the main's feed or a lane's own buffer ✓)
  /// and the paragraphs live in the CURRENT target's live state ✓.
  std::function<void(const std::string&, const std::string&)> paintLiveBlocks;

  auto laneFor = [&](const std::string& session) -> ChildLane& {
    auto it = childLanes.find(session);
    if (it != childLanes.end()) return it->second;
    ChildLane lane;
    lane.session = session;
    lane.description = session;
    // THE LANE'S RECORDER (the parity task 2): the lane's rows record
    // under the CHILD's session ✓ — the same recorder shape the main's
    // target carries (the replay reads both the same way ✓).
    // The session id BY VALUE — the lane is MOVED into the map right
    // after this ✓ (a capture of the local would dangle ✗ and the lane's
    // rows would record under an empty session ✗).
    const std::string sess = session;
    lane.target.record =
        [sess, &transcriptRec, &replayingTranscript](
            const std::string& kind, const rapidjson::Value& payload) {
          // A REPLAY MUST NOT RE-RECORD ITSELF ✓ (the main's rule ✓ — the
          // review's I3 ✓): without it, replaying a child session into its
          // lane appended the child's history AGAIN ✓ (the child's log grew
          // without bound ✓).
          if (replayingTranscript || !transcriptRec) return;
          transcriptRec->recordTranscriptEvent(sess, kind,
                                               nexus::serializeJson(payload));
        };
    auto ins = childLanes.emplace(session, std::move(lane));
    ChildLane& created = ins.first->second;
    // THE BUFFERED USAGE (the snapshot that arrived before the lane ✓):
    // apply it now ✓ — the gauge fills in from the child's FIRST request ✓
    // (no phantom lane was created for it ✓).
    auto pending = pendingUsage.find(session);
    if (pending != pendingUsage.end()) {
      created.usage = pending->second;
      pendingUsage.erase(pending);
    }
    // THE LANE'S VIEW STORES (the lane's own offset + follow ✓ — the
    // result toggle anchors against the OWNER's ✓).
    created.target.scrollOffset = &created.scrollOffset;
    created.target.follow = &created.follow;
    // THE LANE'S REPLAY (the parity task 4 — the operator's ruling ✓):
    // the lane opens with the child's RECORDED history ✓ — the same
    // painter path as the main's replay ✓ (1:1 ✓). The lane is empty ✓,
    // so the clear is a no-op ✓; the live events paint on top ✓.
    // (The replay runs on the lane's FINAL home ✓ — the map's entry ✓.)
    replayInto(session, /*clearFirst=*/true, &created.target);
    // A NEW LANE IS A RUNNING LANE (the 2026-11-20 lane view): the tick
    // must be ARMED ✓ — the lane's spinner has frames to advance ✓ (the
    // parent's turn may already be over ✓ — the background child ✓).
    if (syncTick) syncTick();
    return created;
  };
  auto childPaint = [&](const agent::AgentEvent& ev) {
    ChildLane& lane = laneFor(ev.childSession);
    // THE LANE'S TARGET (the parity task 2): the shared painters write
    // through curTarget ✓ — the lane's rows land in the LANE's buffer, its
    // map and its live rows ✓ (the main's rows stay in the main's ✓).
    // The swap is SCOPED (the lane's event only) ✓ — the parent's rows
    // never land in a lane's buffer ✓.
    PaintTarget* savedTarget = curTarget;
    curTarget = &lane.target;
    struct TargetRestore {
      PaintTarget** slot;
      PaintTarget* saved;
      ~TargetRestore() { *slot = saved; }
    } targetRestore{&curTarget, savedTarget};
    const auto& th = Theme::current();
    // THE LANE'S LIVE BODY IS THE MAIN'S BODY (the 2026-11-19 parity fix ✓):
    // the FULL buffer ✓ — no window ✓ — no "…[earlier text hidden]" marker ✓
    // (the main's body never carries one ✓).
    //
    // WHY THE WINDOW IS GONE: it was added in the child-lane plan's Task 6
    // optimization phase ✓ (the operator's probe: the lane's live body
    // re-wrapped per layout ✓ — 16 KiB is ~400 lines ✓ → 7.9 ms per layout
    // ✓ → 427 s over 54191 layouts ✓). But ONE renderer, MANY targets means
    // the same INPUT ✓ — a window on the INPUT is a DIFFERENT input ✓ → a
    // different OUTPUT ✓ (not 1:1 with the main ✓). It also broke the
    // shared painter's amortization cache ✓ (the cut point moves ✓ → the
    // body freezes or garbles ✓). The amortization is the PAINTER's job ✓
    // (the lane's target carries its own cache ✓) → the full body costs
    // O(new bytes) per delta ✓ — exactly like the main's ✓.
    // The lane's label: the delegated task's description (the events
    // carry it; the session id is the fallback).
    if (!ev.childDescription.empty()) lane.description = ev.childDescription;
    // The MAIN transcript's affordance row for a BACKGROUND child: the
    // parent's transcript shows "● ↳ subagent(desc) — running" until the
    // child settles (the plan's Task 3 contract). A FOREGROUND child
    // keeps today's inline rows (the parent's own ● subagent(desc) tool
    // row) — no second row.
    if (ev.childBackground && !lane.hasMainRow) {
      lane.hasMainRow = true;
      // THE MAIN'S AFFORDANCE ROW: it belongs to the MAIN's transcript ✓ —
      // the lane's target is the active one here ✓ — so the main's target
      // paints it ✓ (the lane's rows stay in the lane ✓).
      PaintTarget* mainSaved = curTarget;
      curTarget = &mainTarget;
      auto gr = addGutterRow("● ↳ ", th.secondary,
                             StyledText().colored(lane.description +
                                                       " — running",
                                                   th.secondary));
      curTarget = mainSaved;
      lane.mainRowBody = gr.body;
      // NO HINT ROW (opencode parity, 2026-11-14 — the operator's ruling):
      // opencode teaches the subagent affordance with its composer tab ✓,
      // not with a transcript row ✓ — and our affordance is the ↓ arrow
      // ✓ (the subagent picker ✓). The status bar stays one line ✓.
    }
    switch (ev.childKind) {
      case 0: {  // Reason: the child's thinking block — the MAIN's trio
        lane.reasonBuf += ev.text;
        // THE LANE'S THINKING IS THE MAIN'S THINKING (the parity task 3):
        // the live header, the closed blocks, the active tail, the
        // amortization cache and the segment clock ✓ — painted into the
        // LANE's target ✓ (the main's paintLiveBlocks ✓, the lane's text ✓).
        // THE BODY IS THE MAIN'S BODY ✓ — the FULL buffer ✓ (the 2026-11-19
        // parity fix ✓ — the window is gone ✓: the marker ✓ and the cut ✓
        // were the lane's divergence ✓).
        if (!curTarget->live.thinkingPara)
          curTarget->live.segmentStart = std::chrono::steady_clock::now();
        {
          cpu_probe::ScopeProbe p("lane_think_render");
          // THE SEGMENT TEXT (the park settles IT ✓ — the live proof's
          // finding: the lane ASSIGNED the FULL reasoning buffer here ✓,
          // so every park after the first re-parked the WHOLE reasoning ✓
          // — three thought rows for two reasoning segments ✓, each with
          // the FIRST title ✓ ("Lane thought" instead of "Lane thought 2"
          // ✓) and the earlier segment's body glued on ✓.
          //
          // THE MAIN'S RULE (the parity ✓): the segment text accumulates
          // the DELTAS ✓ and the park takes + clears it ✓ (the main's feed
          // is cleared at its park ✓ — the lane's segment must mirror that
          // ✓). The FULL buffer stays in `lane.reasonBuf` ✓ (the live BODY
          // is the full buffer ✓ — the parity's rule ✓).
          curTarget->live.reasoning += ev.text;
          paintLiveBlocks(nexus::laneLiveBody(lane.reasonBuf),
                          std::string());
        }
        break;
      }
      case 1: {  // Text: the streaming reply — the MAIN's live reply row
        if (lane.settled) break;
        lane.replyBuf += ev.text;
        // THE LANE'S REPLY IS THE MAIN'S REPLY (the parity task 3): the
        // same "● " gutter row, the same markdown ✓ — painted into the
        // LANE's target ✓ (the live row is created on the first delta ✓
        // and re-rendered per delta ✓).
        // THE DECODED TEXT WINS (child_lane_text.h): the manual-envelope
        // transport's RAW envelope never reaches the pane ✓ — and the
        // envelope-shape check now sees the FULL stream ✓ (a windowed tail
        // could start mid-envelope ✓ and let a raw envelope through ✓).
        {
          cpu_probe::ScopeProbe p("lane_reply_render");
          // THE SEGMENT TEXT IS NOT TOUCHED HERE ✓ (the reasoning deltas
          // already accumulated it ✓ — the main's rule ✓: the reply row
          // does not feed the thinking segment ✓). Assigning the FULL
          // buffer here re-armed the duplicate-park defect ✓.
          paintLiveBlocks(nexus::laneLiveBody(lane.reasonBuf),
                          nexus::childSettledBody(std::string(), lane.replyBuf));
        }
        break;
      }
      case 2: {  // ToolStart: the ● row — the MAIN's tool-row painter
        // (the parity task 2: the lane's tool rows ARE the main's rows —
        // the same marquee, the same gutter, the same dot).
        agent::AgentEvent tev;
        tev.type = agent::AgentEvent::ToolCallStart;
        tev.toolName = ev.toolName;
        tev.toolArg = ev.toolArg;
        tev.childSession = ev.childSession;
        tev.toolCallId = ev.toolCallId;  // the lane's own call id ✓
        renderToolEvent(tev);
        break;
      }
      case 3: {  // ToolEnd: the ↳ result row — the MAIN's tool-row painter
        // (the parity task 2: the parsed preview, the click-to-expand
        // body, the dot recolor — the main's contract, the lane's rows).
        agent::AgentEvent tev;
        tev.type = agent::AgentEvent::ToolCallEnd;
        tev.toolName = ev.toolName;
        tev.toolResult = ev.toolResult;
        tev.resultBytes = ev.resultBytes;
        tev.resultMoreLines = ev.resultMoreLines;
        tev.isError = ev.isError;
        tev.jobId = ev.jobId;         // the lane's job row is keyed by it ✓
        tev.childSession = ev.childSession;
        tev.toolCallId = ev.toolCallId;  // the lane's own call id ✓
        renderToolEvent(tev);
        break;
      }
      case 4: {  // Settled: park the reply + the reasoning as settled
        lane.settled = true;
        // THE LANE STOPPED RUNNING (the 2026-11-20 lane view): the tick
        // re-syncs ✓ — the last running lane's end disarms it ✓ (the
        // parent's turn may be over already ✓).
        if (syncTick) syncTick();
        // THE LANE-AWARE SPINNER ✓ (2026-11-14): the focused lane just
        // settled ✓ — the spinner flips from the live frame to the calm
        // dot ✓ (the lane's state drives it ✓).
        setStatus(busyNow.load(), /*tickSpinner=*/false);
        // The main transcript's affordance row flips to the settled state
        // (the row stays — the operator sees the child finished).
        if (lane.mainRowBody) {
          lane.mainRowBody->set_styled(
              StyledText().colored(lane.description + " — done",
                                    th.foreground));
          // THE MAIN'S AFFORDANCE ROW (the MAIN's map owns it ✓ — the
          // lane's target is the active one here ✓).
          mainTarget.markDirty(lane.mainRowBody);
        }
        // THE LANE'S THINKING PARKS LIKE THE MAIN'S (the parity task 3):
        // the same done-header ("∴ ± Thought: <title> · <duration>") ✓ —
        // and the duration is REAL ✓ (the child's first reasoning delta →
        // its settle ✓ — the legacy dur = -1 goes away ✓).
        if (!lane.reasonBuf.empty()) {
          collapseThinking();
          lane.reasonBuf.clear();
        }
        gapBeforeBlockRow();
        // The settled body: the engine's DECODED text wins. The lane's
        // streamed accumulation is the manual-envelope transport's RAW
        // envelope JSON (one envelope per round), so using it here
        // painted the envelope pair instead of the child's answer (the
        // live lane battery, 2026-10-30) and RECORDED that self-seeding
        // shape into the child's transcript.
        const std::string body =
            nexus::childSettledBody(ev.text, lane.replyBuf);
        // THE LIVE PARAGRAPH CARRIES THE FINAL TEXT ✓ (2026-11-14): the
        // lane painted the reply live ✓ — so the settle REPLACES that
        // paragraph's text ✓ (no second row with the same words ✓).
        // THE LANE'S FINAL REPLY (the main's contract ✓): the LIVE row
        // carries the final text ✓ (no second row with the same words ✓).
        if (curTarget->live.liveReplyPara) {
          StyledText st;
          nexus::appendSpans(
              st, nexus::renderMarkdown(body, miniTheme(), th.foreground,
                                        &th.background, 1.0));
          curTarget->live.liveReplyPara->set_styled(st);
          fitPara(curTarget->live.liveReplyPara, transcript->width - 2);
          if (curTarget->live.liveReplyRow)
            curTarget->live.liveReplyRow->fixed_height =
                curTarget->live.liveReplyPara->fixed_height;
          curTarget->markDirty(curTarget->live.liveReplyRow);
          curTarget->live.liveConsumed = true;
        } else {
          addGutterRow("● ", th.foreground,
                         StyledText().colored(body, th.foreground));
        }
        // The thinking block's record is the PARK's ✓ (the same
        // thought_settled payload the main writes ✓ — with the REAL
        // duration ✓; the legacy lane record with dur = -1 is gone ✓).
        rapidjson::Document lp;
        lp.SetObject();
        {
          auto& a = lp.GetAllocator();
          lp.AddMember("who", nexus::makeString("agent", a), a);
          lp.AddMember("text", nexus::makeString(body, a), a);
        }
        curTarget->record("line", lp);
        break;
      }
      default:
        break;
    }
  };

  /// Event-driven painting (nexustui-native): worker events arrive via
  /// App::post, the loop drains
  // ALL queued callbacks and paints ONCE — coalescing is the framework's
  // job. There is NO content flush timer. The ONLY timer left is a 250ms
  // busy-tick that animates the spinner + the thinking-header's elapsed
  // seconds (the two things that move with no content arriving).



  // Paint the live blocks from the delta buffers. Runs ON THE UI THREAD via
  // App::post (one post per delta; the loop coalesces the REDRAWS — but it
  // still runs every queued callback). The app.post loop drains ALL queued
  // paints before one render: without a gate, a reasoning burst that queued
  // 50 posts runs 50 FULL renderMarkdown passes over the whole buffer —
  // O(n²) work per frame, the 30%-CPU stall/hang on expanded reasoning.
  // feed.dirty is set by the Reason/TextChunk sink and cleared by the LAST
  // paint below; a queued post that finds nothing new bails immediately.
  // THE LIVE PAINT (the 2026-11-16 parity task 3): the text comes from
  // the CALLER ✓ — the main's feed or a lane's own buffer ✓ — while the
  // paragraphs, the amortization and the clock live in the CURRENT
  // TARGET's live state ✓ (one painter, many targets ✓).
  paintLiveBlocks = [&](const std::string& reasoningText,
                             const std::string& replyText) {
    // NO dirty gate here ✓ — the gate is the MAIN's feed flag ✓ and the
    // main's CALLERS own it ✓ (a lane's paint has its own source ✓ and
    // must not consume the main's flag ✓).
    // Focus chrome: dialogs unfocus the Input; keep the rails honest.
    {
      bool focused = input->has_focus();
      if (focused != lastFocused) {
        lastFocused = focused;
        reflectFocus();
      }
    }
    refitOnResize();
    // Re-derive followTail (wheel/trackpad set scroll_offset directly) and
    // re-pin the tail: ScrollableVertical never clamps scroll_offset.
    // Re-derive from the PIN TARGET: the user is "following" while within
    // one row of it — EXCEPT across a viewport-height change (soft-keyboard
    // pop/hide resizes the terminal ~15 rows): that moves the pin by OUR
    // geometry, not the user scrolling away, and the old logic killed the
    // follow on every keyboard pop ("not scrolling to bottom when we
    // type"). Height change → follow survives; re-pin at the new bottom.
    if (transcript->height > 0 && transcript->height != seenHeight) {
      seenHeight = transcript->height;
      // Keep whatever follow state the user had; re-pin below.
      traceScroll("derive: HEIGHT CHANGE height=" +
                  std::to_string(transcript->height) + " follow kept=" +
                  (followTail ? std::string("true") : std::string("false")));
    } else {
      // Phase 1: position-based re-derivation is DEAD while the sticky hold
      // is set (phone trace 20:39:39: stale offset re-armed follow at
      // target<=0 and the pin annihilated the user's position 193->0).
      // No hold: legacy tolerance behavior stands (bottom-adjacent = follow).
      // While a CHILD lane is focused the main lane is untouched: the
      // re-derivation would move the main lane's follow state under the
      // operator's back (the main view must return EXACTLY as it was).
      //
      // THE PURE SEAM (the 2026-11-25 live proof's fix — src/tui/
      // viewport_geometry.h ✓ — unit-pinned ✓): the hold is a VETO ✓ —
      // `deriveFollow` returns NO DECISION ✓ (std::nullopt ✓) and the
      // follow keeps its value ✓. The deliberate anchor sets the hold ✓
      // (anchorRowTop ✓) — without it the re-derivation compared the
      // anchor's offset against a STALE tail ✓, read "at the bottom" ✓ and
      // re-armed the follow ✓ — and the pin yanked the expanded row out of
      // sight ✓ (the live proof's flake ✓).
      if (focusedSession.empty()) {
        const auto derived = nexus::deriveFollow(
            manualHold, transcript->scroll_offset, transcript->tailOffset());
        if (derived.has_value()) {
          if (*derived != followTail) {
            traceScroll("derive: follow " +
                        (followTail ? std::string("true") : std::string("false")) +
                        " -> " +
                        (*derived ? std::string("true") : std::string("false")) +
                        " offset=" + std::to_string(transcript->scroll_offset) +
                        " target-1=" +
                        std::to_string(transcript->tailOffset() - 1) +
                        " (stale-offset re-arm shows here)");
          }
          followTail = *derived;
        }
      }
    }
    scrollTail();

    const bool haveReasoning = !reasoningText.empty();
    const std::string& liveReply = replyText;
    // THE SEGMENT TEXT IS THE CALLER'S ✓ (the FULL text ✓ — the park
    // settles the whole segment ✓; the live WINDOW is a render window ✓
    // only — the caller passes the windowed text for the paint ✓ and
    // keeps the full text here ✓).
    if (haveReasoning) {
      if (!curTarget->live.thinkingPara) {
        gapBeforeBlockRow();
        /// Plan C position anchor: the block's POSITION is where it
        /// OPENS — ABOVE the tool rows that stream after it. Recording
        /// the open here lets replay anchor the parked block at its
        /// live position instead of below the tool rows (where the
        /// settle event lands). Payload is empty — the anchor IS the
        /// event.
        curTarget->record("thought_open",
                          rapidjson::Value(rapidjson::kObjectType));
        // The live trio: header (spinner line), closed blocks (amortized),
        // active tail (per delta). Contiguous paragraphs read as ONE
        // block visually.
        //
        // THE HEADER IS THE TOGGLE (the operator's 2026-11-22 ruling): the
        // ACTIVE reasoning block toggles on click — the header collapses
        // the body under it and brings it back ✓ — so it is born CLICKABLE
        // ✓ (the body's click does the same ✓ — both paragraphs are the
        // body ✓).
        curTarget->live.thinkHeaderPara = appendPara(StyledText(), /*clickable=*/true);
        // THE LIVE BODY IS THE PARKED ROW (the park reuses this very
        // paragraph - the live trio merges into the settled single para),
        // so it is born CLICKABLE: the tap handler is attached at the park
        // (there is no block to toggle before it) and the row then opens
        // ITS OWN body (the 2026-11-20 lane view).
        curTarget->live.thinkingPara = appendPara(StyledText(), /*clickable=*/true);
        curTarget->live.thinkTailPara = appendPara(StyledText(), /*clickable=*/true);
        // THE BLOCK'S OWN DISCLOSURE (the 2026-11-22 ruling): seeded from
        // the master at the birth ✓ — the click owns it from then on ✓.
        curTarget->live.disclosure.syncMaster(showThinking);
        // The click handlers are attached AT BIRTH ✓ (the live block has no
        // parked block to toggle yet ✓ — the park replaces them with the
        // parked toggle ✓).
        attachLiveToggle(curTarget, curTarget->live.thinkHeaderPara);
        attachLiveToggle(curTarget, curTarget->live.thinkingPara);
        attachLiveToggle(curTarget, curTarget->live.thinkTailPara);
        // Empty body/tail paras are INVISIBLE until they hold content —
        // an eagerly-created empty paragraph paints a BLANK ROW inside
        // the reasoning block (start of stream, /thinking hide mode,
        // between block closes): the operator's visual-artifact report
        // on soft-kb resize repaints. Visible flips on at first content.
        curTarget->live.thinkingPara->visible = false;
        curTarget->live.thinkTailPara->visible = false;
        // Preserve whitespace in the reasoning body: models embed code
        // blocks (fenced, indented) in their thinking. UNIFORM INDENT: the
        // body's first line AND its wrapped continuations both indent 2
        // (first_line_indent == hanging_indent == 2) — the first sentence
        // lines up with the rest of the body, and the live body matches the
        // settled block (whose body sits 2 below its header line). The
        // HEADER is its own para and stays flush.
        for (auto* p : {curTarget->live.thinkingPara.get(), curTarget->live.thinkTailPara.get()}) {
          p->preserve_whitespace = true;
          p->first_line_indent = 2;
          p->hanging_indent = 2;
        }
        curTarget->live.reasonClosedDirty = false;
        // Body geometry from birth; the frame's 2-col pads carry the
        // edge margin structurally — no per-row subtractions.
        fitPara(curTarget->live.thinkingPara);
      }
      const Color dimColor = theme.input_placeholder;
      const size_t rlen = reasoningText.size();
      std::string rt;
      // opencode parity: expanded mode renders the FULL markdown body as
      // it streams (title split into the header). Perf rests on the
      // Paragraph wrap cache (paint-side) + the dirty gate; the markdown
      // pass per delta is the same cost opencode pays.
      //
      // THE BLOCK'S OWN STATE (the 2026-11-22 ruling): the live body
      // follows the LIVE BLOCK's disclosure ✓ — NOT the global master ✓
      // (the master only seeds and re-syncs it ✓ — the click owns it
      // between those ✓).
      if (curTarget->live.disclosure.expanded) rt = reasoningText;
      // opencode live header: "Thinking" / "Thinking: <title>" — the title
      // is the leading bold block of the FULL reasoning; probe just the
      // head (constant work), never the whole buffer. The HEAD PROBE feeds
      // the title; the BODY is split from the head probe too (the title
      // can only live in the head — everything past 256 bytes is body by
      // construction, O(1) per paint instead of reasoningSummary's O(n)
      // full-buffer trim + compare).
      const std::string headProbe =
          reasoningText.substr(0, std::min<size_t>(reasoningText.size(), 256));
      std::string liveTitle, liveBody;
      {
        // Constant-work title probe: reasoningSummary over the head only.
        // If a title exists it starts at byte 0 and closes within the head;
        // bodyStart is found in the head and the body = remainder of rt
        // past that offset (O(head) + one substr).
        const auto [t, b] = reasoningSummary(headProbe);
        liveTitle = t;
        if (!t.empty()) {
          // The title consumed head bytes; recompute bodyStart on rt.
          const size_t titleLen = 2 + t.size() + 2;  // ** + title + **
          const size_t bodyStart = rt.find("\n\n", titleLen);
          liveBody = bodyStart == std::string::npos
                         ? std::string()
                         : rt.substr(bodyStart + 2);
        } else {
          liveBody = rt;
        }
      }
      // --- The live trio paint (2026-10-10 CPU fix) ----------------------
      // header: O(1) per paint (spinner/tokens/seconds)
      // closed: set_styled ONLY when a block closed (wrap cache survives)
      // tail:   O(active block) per paint
      StyledText hdr;
      const auto [hdrIcon, hdrLabel] = nexus::buildThinkHeaderLive(
          liveTitle, (long long)rlen / 4, spinPos,
          /*collapsed=*/!curTarget->live.disclosure.expanded);
      hdr.colored_bold(hdrIcon, theme.primary);
      hdr.colored(hdrLabel, dimColor);
      if (curTarget->live.thinkHeaderPara) {
        curTarget->live.thinkHeaderPara->set_styled(hdr);
        {
          cpu_probe::ScopeProbe p("fitPara_header");
          fitPara(curTarget->live.thinkHeaderPara);
        }
        // Buffer path: same — the live "∴ Thinking · N tok" header is
        // the ONLY visible streaming activity in hide-body mode
        // (default); unmarked it never painted at all.
        curTarget->markDirty(curTarget->live.thinkHeaderPara);
      }
      if (curTarget->live.disclosure.expanded && !liveBody.empty()) {
        // MessageBuffer model (qt-irc-test): invalidation is EVENT-DRIVEN
        // (collapseThinking / turn reset / toggleThinking clear the cache at
        // the event site) — never verified by re-comparing content per read.
        // The ONLY per-paint invariant: append-only streaming GROWS the
        // cached prefix; a SHRINK is the non-append signature (steer rewrite)
        // and rebuilds the cache from scratch.
        if (liveBody.size() < curTarget->live.reasonRenderedUpTo.size()) {
          curTarget->live.reasonSpansCache = StyledText();
          curTarget->live.reasonRenderedUpTo.clear();
          curTarget->live.reasonClosedDirty = true;
        }
        if ((std::size_t)liveBody.size() > curTarget->live.reasonRenderedUpTo.size()) {
          const std::string tail =
              liveBody.substr(curTarget->live.reasonRenderedUpTo.size());
          // Blocks close at the stream's NATURAL boundaries only (blank
          // lines) — the MessageBuffer's item boundaries. No synthetic
          // size-threshold cuts: a cut is not an item boundary and can split
          // a code fence/list mid-construct, breaking markdown state in both
          // halves (operator ruling: no cut-offs).
          const std::size_t cut = tail.rfind("\n\n");
          if (cut != std::string::npos && cut > 0) {
            // Close the finished block: render once, extend the cache.
            const std::string closed = tail.substr(0, cut + 2);
            // THE SEPARATOR AT THE JOIN (the 2026-12-13 live audit): the
            // blank line between two blocks is the EARLIER block's trailing
            // newline, and a trailing newline is DROPPED by the paragraph
            // layout — so the live body lost every blank line and read as
            // one blob (the settled body, one renderMarkdown pass, kept
            // them). The separator rides at the JOIN: the first block
            // carries none, every block after it carries one.
            if (!curTarget->live.reasonSpansCache.empty()) {
              nexus::appendSpans(curTarget->live.reasonSpansCache,
                                 nexus::thinkBlockSeparator());
            }
            nexus::appendSpans(curTarget->live.reasonSpansCache,
                nexus::renderMarkdown(closed, miniTheme(),
                                      theme.input_placeholder,
                                      &theme.background, 0.6));
            curTarget->live.reasonRenderedUpTo += closed;
            curTarget->live.reasonClosedDirty = true;  // body para must re-set_styled
          }
        }
        // Closed blocks: ONLY on cache growth (amortized) — this is
        // the whole point; per-paint set_styled re-wrapped the full body.
        if (curTarget->live.thinkingPara && curTarget->live.reasonClosedDirty) {
          StyledText closedSt;
          nexus::appendSpans(closedSt, curTarget->live.reasonSpansCache);
          curTarget->live.thinkingPara->set_styled(closedSt);
          // Visible iff it holds content: the paras are created hidden
          // (no blank rows at stream start); a closed block just landed.
          const bool closedVis = !closedSt.empty();
          if (closedVis != curTarget->live.thinkingPara->visible) {
            traceScroll("tail-para: closed-body visible " +
                        (closedVis ? std::string("true")
                                   : std::string("false")) +
                        " (content_height oscillation suspect)");
          }
          curTarget->live.thinkingPara->visible = closedVis;
          {
            cpu_probe::ScopeProbe p("fitPara_thinkBody");
            fitPara(curTarget->live.thinkingPara);
          }
          // Step 2: the widget IS the engine — both paths feed it above;
          // the part just needs the re-render signal (the render loop's
          // formatAll wraps; the deleted branch re-wrapped per paint AND
          // re-built the shadow spans).
          curTarget->markDirty(curTarget->live.thinkingPara);
          curTarget->live.reasonClosedDirty = false;
        }
        // Active tail (open block) renders fresh each paint — small.
        if (curTarget->live.thinkTailPara) {
          StyledText tailSt;
          if (liveBody.size() > curTarget->live.reasonRenderedUpTo.size()) {
            cpu_probe::ScopeProbe p("renderMarkdown_tail");
            StyledText tailMd;
            nexus::appendSpans(tailMd,
                nexus::renderMarkdown(liveBody.substr(curTarget->live.reasonRenderedUpTo.size()),
                                      miniTheme(), theme.input_placeholder,
                                      &theme.background, 0.6));
            if (!tailMd.empty()) {
              // THE SEPARATOR AT THE JOIN (the 2026-12-13 live audit): the
              // tail is its OWN paragraph, so the blank line that separates
              // it from the closed blocks must be carried HERE — the closed
              // paragraph's trailing newline is dropped by the layout.
              if (!curTarget->live.reasonSpansCache.empty()) {
                nexus::appendSpans(tailSt, nexus::thinkBlockSeparator());
              }
              nexus::appendSpans(tailSt, tailMd);
            }
          }
          curTarget->live.thinkTailPara->set_styled(tailSt);
          // Same rule: empty tail == hidden (the blank-row artifact the
          // creation-time visible=false guards against), content shows.
          const bool tailVis = !tailSt.empty();
          if (tailVis != curTarget->live.thinkTailPara->visible) {
            traceScroll("tail-para: active-tail visible " +
                        (tailVis ? std::string("true")
                                 : std::string("false")) +
                        " (Issue 2: hide-on-block-close oscillation)");
          }
          curTarget->live.thinkTailPara->visible = tailVis;
          // Tail IS active body: identical geometry to the closed blocks.
          {
            cpu_probe::ScopeProbe p("fitPara_thinkTail");
            fitPara(curTarget->live.thinkTailPara);
          }
          curTarget->markDirty(curTarget->live.thinkTailPara);
        }
      }
    }
    if (!liveReply.empty()) {
      // Operator rule (2026-10-12): NOTHING renders beneath an ACTIVE
      // thinking block — but the park fires ONCE PER REPLY ROW, not per
      // content delta: GLM interleaves reasoning/content at the delta
      // level and a per-delta park fragmented rounds into one ∴ header
      // per word (the 16-micro-block session). After the first park,
      // later reasoning bursts merge into ONE live segment below the
      // reply; the next round boundary (tool/turn settle) parks it.
      if (curTarget->live.thinkHeaderPara && curTarget->live.replyParkArmed) {
        traceScroll("park: content-arrival park fires (reply row below)");
        collapseThinking();
        curTarget->live.replyParkArmed = false;
      }
      if (!curTarget->live.liveReplyPara) {
        // Live reply stream paints inside a "● " gutter row; only the body
        // paragraph updates per delta. Markdown roles render live too —
        // partial text degrades gracefully (unparsed fences stay plain).
        auto gr = addGutterRow("● ", theme.foreground, StyledText());
        curTarget->live.liveReplyRow = gr.row;
        curTarget->live.liveReplyPara = gr.body;
        // Fresh envelope -> fresh live row: it re-earns overwrite rights.
        // The ToolCallStart settlement consumed the PREVIOUS row; without
        // this reset every round-2+ ReplyChunk took the addAgentRow path
        // and double-rendered each envelope's text (live row + emit row).
        curTarget->live.liveConsumed = false;
      }
      StyledText liveBody;
      {
        cpu_probe::ScopeProbe p("renderMarkdown_reply");
        nexus::appendSpans(liveBody, nexus::renderMarkdown(liveReply, miniTheme(),
                                              theme.foreground, nullptr, 1.0));
      }
      curTarget->live.liveReplyPara->set_styled(liveBody);
      // Measure at the PAINT width: the body lives in a "● " gutter row
      // (layout gives it width-2). The old full-width measure undercounted
      // wrapped lines and the render's `line_idx < height` clipped the
      // reply tail — the "-2" removed by the 2026-10-10 even-margins
      // change was (unknowingly) compensating for exactly this gutter.
      {
        cpu_probe::ScopeProbe p("fitPara_reply");
        fitPara(curTarget->live.liveReplyPara, transcript->width - 2);
      }
      if (curTarget->live.liveReplyRow) curTarget->live.liveReplyRow->fixed_height = curTarget->live.liveReplyPara->fixed_height;
      // Step 2: the compound row IS the reply part's engine — the body
      // child carries the content (fed above); the part just needs the
      // re-render signal. The deleted branch rebuilt the shadow spans
      // (glyph + full body) per delta — O(n) stores for a dead copy.
      if (curTarget->live.liveReplyRow) {
        cpu_probe::ScopeProbe p("mbufMarkDirty_reply");
        curTarget->markDirty(curTarget->live.liveReplyRow);
      }
    }
    // Periodic probe flush (2026-11-16): paintLiveBlocks is the per-delta
    // render path that actually runs (the uiTick timer may not fire
    // without user input), so flush here once per second of paint
    // activity. Zero-cost when probing is off.
    //
    // IT MUST NOT SIT INSIDE THE REASONING BLOCK (the 2026-11-16 fix ✓):
    // a turn that streams NO reasoning (the model answers with tool calls
    // directly ✓) never reached the flush ✓ → the probe reported NOTHING ✓
    // (the operator's "the probe doesn't show the lane" ✓ — the rig was
    // silently dead ✓). The flush is UNCONDITIONAL now ✓ — every paint
    // reports ✓.
    static cpu_probe::Clock::time_point plbLastFlush = cpu_probe::Clock::now();
    if (cpu_probe::enabled() &&
        std::chrono::duration_cast<std::chrono::milliseconds>(
            cpu_probe::Clock::now() - plbLastFlush).count() >= 1000) {
      // The part count travels with the timings: the window walk's
      // cost scales with it, so a per-call microsecond number is
      // meaningless without the denominator.
      cpu_probe::setGauge("parts", transcript->activeBuf().parts());
      cpu_probe::flushProbes();
      plbLastFlush = cpu_probe::Clock::now();
    }
  };

  // THE LIVE BLOCK'S REPAINT (assigned once paintLiveBlocks exists ✓):
  // the click toggles the OWNER's live block ✓ — the owner's OWN reasoning
  // text feeds the repaint ✓ (the main's feed / the lane's own buffer ✓ —
  // one renderer, many targets ✓).
  repaintLiveThinking = [&](PaintTarget* owner) {
    if (!owner) return;
    std::string reasoning;
    if (owner == &mainTarget) {
      std::lock_guard<std::mutex> lk(feed.m);
      reasoning = feed.reasoning;
    } else {
      for (auto& [laneSession, lane] : childLanes) {
        (void)laneSession;
        if (&lane.target == owner) {
          reasoning = lane.reasonBuf;
          break;
        }
      }
    }
    PaintTarget* savedTarget = curTarget;
    curTarget = owner;
    // The REPLY rides EMPTY on purpose ✓: the toggle concerns the
    // reasoning block only — the live reply row must not be disturbed ✓
    // (and the content-arrival park must not fire from a click ✓).
    paintLiveBlocks(reasoning, std::string());
    curTarget = savedTarget;
  };

  // Busy-tick: the only timer. Animates the spinner + refreshes the thinking
  // header's elapsed seconds between deltas. App::run marks needs_render
  // after every timer callback — no explicit app.update() needed here.
  //
  // MessageBuffer once-per-change contract (qt-irc-test): the tick is a
  // HEADER-ONLY event — it must NOT set feed.dirty (that forces the FULL
  // paint pass: closed-block rebuild + O(open-block) tail renderMarkdown,
  // 4x/sec with ZERO new bytes — the live expanded-reasoning CPU climb,
  // 7%->10%). Instead the tick repaints ONLY the header paragraph (spinner
  // frame, token gauge, elapsed seconds — all O(1)); body/tail paragraphs
  // render only when a delta actually arrived (the ReasonChunk path sets
  // feed.dirty, the delta-triggered paint consumes it).
  auto uiTick = [&]() {
    refitOnResize();
    // THE LANE-AWARE TICK (2026-11-14): the spinner ticks while the
    // FOCUSED LANE runs ✓ — the parent's turn may be over ✓ while the
    // child still works ✓ (the operator's report: the green "turn over"
    // dot with no running indicator ✓).
    if (laneBusyState())
      setStatus(busyNow.load(), /*tickSpinner=*/true);
    if (busyNow.load()) {
      if (curTarget->live.thinkHeaderPara) {
        // O(1) header repaint ONLY: spin frame + token gauge + seconds.
        // The header reads the CURRENT token count under the feed lock but
        // never marks the feed dirty — no body work, no tail re-render.
        size_t rlen = 0;
        std::string headProbe;
        {
          std::lock_guard<std::mutex> lk(feed.m);
          rlen = feed.reasoning.size();
          headProbe = feed.reasoning.substr(
              0, std::min<size_t>(feed.reasoning.size(), 256));
        }
        const Color dimColor = theme.input_placeholder;
        StyledText hdr;
        const auto [liveTitle, discardBody] = reasoningSummary(headProbe);
        const auto [hdrIcon, hdrLabel] = nexus::buildThinkHeaderLive(
            liveTitle, (long long)rlen / 4, spinPos,
            /*collapsed=*/!curTarget->live.disclosure.expanded);
        hdr.colored_bold(hdrIcon, theme.primary);
        hdr.colored(hdrLabel, dimColor);
        curTarget->live.thinkHeaderPara->set_styled(hdr);
        fitPara(curTarget->live.thinkHeaderPara);
        curTarget->markDirty(curTarget->live.thinkHeaderPara);
        // No feed.dirty = true. No paintLiveBlocks(). Body/tail repaint
        // stays delta-driven (once per CHANGE, the model's contract).
      }
    }
    // THE LANES' HEADERS TICK TOO (the 2026-11-16 parity ✓): the lane's
    // header is the main's ✓ — so the spinner must animate in the lane as
    // well ✓ (the review's M6 ✓). The lane's OWN text feeds its header ✓
    // (its reasoning ✓ — the main's feed is the main's ✓). NOT gated on
    // the MAIN's busy flag ✓ — a background child keeps working after the
    // parent's turn ends ✓.
    {
      for (auto& [laneSession, lane] : childLanes) {
        (void)laneSession;
        if (!lane.target.live.thinkHeaderPara) continue;
        size_t laneLen = lane.reasonBuf.size();
        const std::string laneHead = lane.reasonBuf.substr(
            0, std::min<size_t>(lane.reasonBuf.size(), 256));
        const auto [laneTitle, laneDiscard] = reasoningSummary(laneHead);
        (void)laneDiscard;
        const auto [laneIcon, laneLabel] = nexus::buildThinkHeaderLive(
            laneTitle, (long long)laneLen / 4, spinPos,
            /*collapsed=*/!lane.target.live.disclosure.expanded);
        StyledText laneHdr;
        laneHdr.colored_bold(laneIcon, theme.primary);
        laneHdr.colored(laneLabel, theme.input_placeholder);
        lane.target.live.thinkHeaderPara->set_styled(laneHdr);
        fitPara(lane.target.live.thinkHeaderPara);
        lane.target.markDirty(lane.target.live.thinkHeaderPara);
      }
    }
    // (the timer opt-out was inert in the fork — not re-applied; see the
    // vendored README's dropped-set)
  };
  TimerId tickTimer{};
  std::atomic<bool> tickAlive{false};
  auto startTick = [&]() {
    if (tickAlive.exchange(true)) return;  // already armed
    tickTimer = app.add_timer(250, uiTick);
  };
  auto stopTick = [&]() {
    if (!tickAlive.exchange(false)) return;
    app.remove_timer(tickTimer);
  };
  // THE TICK'S ARMING (the 2026-11-20 lane view): the tick advances the
  // SPINNER's frame ✓ — so it stays armed while ANY lane is still running
  // ✓ (the background-child case ✓: the parent's turn ended ✓, the child
  // works on ✓ → the focused lane's spinner must keep spinning ✓).
  //
  // WITHOUT THIS the spinner froze in a running lane ✓ (the live report:
  // "the spinner is not spinning in the child lane" ✓ — the tick was
  // disarmed by the parent's BusyChanged "0" ✓).
  auto anyLaneBusy = [&]() {
    for (const auto& [laneSession, lane] : childLanes) {
      (void)laneSession;
      if (!lane.settled) return true;
    }
    return false;
  };
  auto doSyncTick = [&]() {
    if (busyNow.load() || anyLaneBusy()) startTick();
    else stopTick();
  };
  syncTick = doSyncTick;

  // --- agent event wiring -----------------------------------------------------
  //
  // ONE POSTED CALLBACK PER EVENT ✓ (the pre-drain contract ✓): the sink
  // folds a delta on the worker and posts its paint ✓ (the feed's dirty
  // flag coalesces the paint work ✓); the other events post their handler
  // ✓. The post ORDER is the event order ✓ — a delta's paint precedes the
  // next event's handler ✓ (the tool row's position and the reasoning park
  // depend on the live rows existing ✓).

  // THE LIVE PAINT (the delta path's body — a named lambda ✓, called by the
  // sink's posted paint callback ✓).
  auto flushLivePaint = [&]() {
    cpu_probe::ScopeProbe p("PLB_total");
    std::string reasoning, reply;
    {
      std::lock_guard<std::mutex> lk(feed.m);
      // THE MAIN'S PAINT GATE (the feed's dirty flag ✓): a flush with
      // nothing new bails ✓.
      if (!feed.dirty) return;
      reasoning = feed.reasoning;
      reply = nexus::tui::liveReplyText(feed.content);
      // The flag is consumed WITH the snapshot ✓: a delta folded DURING
      // the paint stays dirty ✓ and the next flush paints it ✓.
      feed.dirty = false;
    }
    curTarget->live.reasoning = reasoning;  // the FULL segment ✓
    paintLiveBlocks(reasoning, reply);
  };

  // THE EVENT HANDLER (the UI-thread side ✓): the old per-event posted
  // lambda, now a named one the sink posts ✓ (the UI thread is where it
  // runs ✓ — AGENTS.md's marshal contract ✓).
  auto handleAgentEvent = [&](const agent::AgentEvent& ev) {
    switch (ev.type) {
        case agent::AgentEvent::ReplyChunk: {
          if (!curTarget->live.liveConsumed && curTarget->live.liveReplyPara) {
            // The live-streamed row already painted; the first final chunk
            // overwrites its body (accurate final text), the rest append as
            // new "● " rows. This gives unbroken stream→final.
            StyledText finalBody;
            nexus::appendSpans(finalBody,
                        nexus::renderMarkdown(ev.text, miniTheme(),
                                    theme.foreground, nullptr, 1.0));
            curTarget->live.liveReplyPara->set_styled(finalBody);
            // Measure at the row the PAINT uses: the reply body lives in
            // a "● " gutter row — the layout gives it width-2 while the
            // old full-width measure UNDERCOUNTED wrapped lines and the
            // render's `line_idx < height` clipped the reply tail
            // (operator: "we only saw to '+ NAVIGATOR'" — log had the
            // full envelope).
            fitPara(curTarget->live.liveReplyPara, transcript->width - 2);
            if (curTarget->live.liveReplyRow)
              curTarget->live.liveReplyRow->fixed_height = curTarget->live.liveReplyPara->fixed_height;
            // Buffer path: the settled final text must overwrite the
            // streamed body through the part (else the row keeps the
            // last streamed paint, missing the envelope's final text).
            curTarget->markDirty(curTarget->live.liveReplyRow);
            curTarget->live.liveConsumed = true;
            /// Plan-C record: the streamed row settled to its final text.
            /// This overwrite branch BYPASSES addAgentRow (which records its
            /// own twin) — record here or native-stream replies never
            /// persist and replay loses them.
            {
              rapidjson::Document payload;
              payload.SetObject();
              {
                auto& a = payload.GetAllocator();
                payload.AddMember("who", nexus::makeString("agent", a), a);
                payload.AddMember("text", nexus::makeString(ev.text, a), a);
              }
              curTarget->record("line", payload);
            }
          } else {
            addAgentRow(ev.text);
          }
          break;
        }
        case agent::AgentEvent::Error:
          appendLine("!error", ev.text);
          break;
        case agent::AgentEvent::Info:
          /// STEER DELIVERY (opencode's inbox.delivered twin): the drain
          // echo means the model has SEEN the steer. Park the pre-steer
          // reasoning block (it closes ABOVE the marker), reconcile the
          // pinned markers to the registry end — storage catches up with
          // the pinned visual, so post-delivery appends land BELOW the
          // steer, chronologically true — then paint the echo row.
          if (ev.text.rfind("steered into the turn: ", 0) == 0 &&
              curTarget->parts.hasPendingSteerPins()) {
            if (curTarget->live.thinkingPara) collapseThinking();
            curTarget->remapParts(
                curTarget->parts.deliverPendingSteers());
          }
          // Event-driven order: the thinking header paints on the FIRST
          // reasoning delta (posted), so by the time any tool/Info row
          // arrives the header already sits above — no deferral queue.
          appendLine("·info", ev.text);
          break;
        case agent::AgentEvent::ToolCallStart:
        case agent::AgentEvent::ToolCallEnd:
          renderToolEvent(ev);
          break;
        case agent::AgentEvent::CompactionSummary:
          // THE COMPACTION'S MARKDOWN ROW (the 2026-12-12 B1 ruling): the
          // summary is content ✓ — it renders as markdown and persists as
          // its own transcript row ✓ (the painter records it ✓). The
          // banner's usage counts ride with it ✓ (opencode parity, the
          // 2026-12-13 live audit ✓).
          appendCompactionSummary(ev.text, ev.compactionInTokens,
                                  ev.compactionOutTokens);
          break;
        case agent::AgentEvent::JobSettled: {
          // THE ROW FLIP (the operator's pick, 2026-11-13): the launch row
          // becomes "background job <id> — <status>" ✓ — the completion
          // stays attached to its OWN job ✓ (the live report: the notice
          // read as an operator steer, detached from its row ✓).
          // THE LOOKUP IS BY ID ✓ (the job id the tool event carried ✓ —
          // never by matching the row's text ✓).
          auto it = curTarget->jobRows.find(ev.jobId);
          if (it == curTarget->jobRows.end()) break;  // the row is not on screen (a
                                           // session switch dropped it ✓)
          auto& r = curTarget->expandables[it->second];
          r.settledLine = nexus::jobSettledLine(ev.jobId, ev.jobStatus,
                                                ev.jobDetail);
          r.body->set_styled(nexus::buildResultBody(r.ev.toolName, r.ev.toolResult, r.ev.isError, r.expanded, r.settledLine, transcript->width));
          fitPara(r.body, transcript->width - r.gutterWidth);
          if (r.row) r.row->fixed_height = r.body->fixed_height;
          curTarget->markDirty(r.row);
          // THE REPLAY TWIN: the flip is recorded so a resumed session
          // shows the completed row ✓ (not "started" ✓).
          {
            rapidjson::Document payload;
            payload.SetObject();
            {
              auto& a = payload.GetAllocator();
              payload.AddMember("id", nexus::makeString(ev.jobId, a), a);
              payload.AddMember("status",
                                nexus::makeString(ev.jobStatus, a), a);
              payload.AddMember("detail",
                                nexus::makeString(ev.jobDetail, a), a);
            }
            curTarget->record("job_settled", payload);
          }
          break;
        }
        case agent::AgentEvent::ChildActivity:
          childPaint(ev);
          break;
        case agent::AgentEvent::ChildUsage: {
          // THE PER-CHILD USAGE (the lane's own gauge ✓ — the 2026-11-20
          // lane view).
          //
          // THE UI THREAD ✓: this case lives INSIDE the sink's
          // `app.post(...)` (the sink fires on the WORKER thread ✓ and
          // this switch runs on the UI thread ✓ — AGENTS.md's marshal
          // contract ✓), so the lane map and the gauge are touched on the
          // UI thread ✓ — no second post is needed ✓ (and a second post
          // would only add a frame of lag ✓).
          auto it = childLanes.find(ev.childSession);
          if (it != childLanes.end()) {
            it->second.usage = ev.childUsage;
            // THE GAUGE REFRESHES ✓: the focused lane's occupancy changed ✓
            // — the 250 ms tick only refreshes the bar while something is
            // RUNNING ✓, so a settled child's last snapshot would sit
            // unpainted until the next unrelated event ✓.
            setStatus(busyNow.load(), /*tickSpinner=*/false);
            break;
          }
          // NO LANE YET ✓: buffer the snapshot ✓ (the lane is created by
          // the child's first ACTIVITY ✓ — a usage event must not create
          // a phantom lane in the picker ✓).
          pendingUsage[ev.childSession] = ev.childUsage;
          break;
        }
        case agent::AgentEvent::ChildPermissionPending: {
          // The blocked command turns the WARNING color (the 2026-10-28
          // opencode port): the child's call is waiting for the
          // operator's verdict in the PARENT session.
          auto it = childLanes.find(ev.childSession);
          if (it != childLanes.end()) {
            auto& lane = it->second;
            const auto& th = Theme::current();
            // THE LANE'S BLOCKED CALL: the lane's last live tool row turns
            // the warning color ✓ (the lane's own live rows ✓ — the parity
            // task 2: the lane's tool rows are the main's rows ✓).
            for (auto& tr : lane.target.liveRows) {
              if (tr.resolved || !tr.body) continue;
              tr.body->set_styled(
                  StyledText().colored_bold(tr.label, th.warning));
              lane.target.markDirty(tr.row);
              break;
            }
          }
          break;
        }
        case agent::AgentEvent::ChildPermissionResolved: {
          // The verdict landed — the tint clears (the tool result row
          // follows).
          auto it = childLanes.find(ev.childSession);
          if (it != childLanes.end()) {
            auto& lane = it->second;
            const auto& th = Theme::current();
            for (auto& tr : lane.target.liveRows) {
              if (tr.resolved || !tr.body) continue;
              tr.body->set_styled(
                  StyledText().colored_bold(tr.label, th.secondary));
              lane.target.markDirty(tr.row);
              break;
            }
          }
          break;
        }
        case agent::AgentEvent::ModelsFetched: {
          std::istringstream ss(ev.text);
          std::string line;
          std::vector<std::string> modelIds;
          while (std::getline(ss, line)) {
            if (!line.empty()) modelIds.push_back(line);
          }
          if (modelIds.empty()) {
            appendLine("!error", "no models reported by provider");
            break;
          }

          auto dlg = std::make_shared<PickerDialog>(&app);
          dlg->set_title(" pick a model: Up/Down, Enter selects, Esc closes ");
          std::weak_ptr<PickerDialog> dlg_weak = dlg;
          auto list = std::make_shared<ScrollableVertical>();

          for (const std::string& id : modelIds) {
            auto btn = std::make_shared<Button>(id);
            btn->fixed_height = 1;
            auto pick = [id, dlg_weak, &app, &cfg, &agent, &appendLine,
                         &setStatus, &busyNow, &pendingAsk]() {
              agent.setModel(id);
              cfg.llama.model = id;
              appendLine("·cmd", "model set to " + id);
              setStatus(busyNow.load(), /*tickSpinner=*/false);
              if (auto d = dlg_weak.lock()) d->dismiss();
            };
            btn->set_on_click(dlg->registerPick(pick));
            dlg->rows.push_back(btn);
            list->add(btn);
          }
          dlg->add(list);
          dlg->list = list;

          // Fit to terminal: capped so the picker never extends past the
          // visible screen. NOTE: Dialog does NOT map fixed_width/fixed_height
          // to width/height itself (MenuDialog does it in its show()); the
          // plain Dialog renders at 0x0 unless we set width/height directly.
          auto sz = Terminal::getSize();
          dlg->fixed_height = std::min((int)modelIds.size() + 2,
                                       std::max(4, sz.second - 6));
          dlg->fixed_width = std::min(72, sz.first - 4);
          dlg->height = std::max(4, dlg->fixed_height);
          dlg->width = std::max(20, dlg->fixed_width);
          dlg->open();
          dlg->select(0);  // after open() so list height is real

          // nexustui's App dispatches keys to its focused widget BEFORE dialogs,
          // and Input::on_event swallows every key it sees. Input only eats
          // keys while has_focus(), so: unfocus it while the picker is up,
          // restore when the picker closes.
          input->set_focus(false);
          dlg->on_close = [&requestInputFocus, &lastFocused, &reflectFocus]() {
            requestInputFocus(/*afterDialogClose=*/true);
            lastFocused = true;
            reflectFocus();
          };
          appendLine("·cmd", "Showing " + std::to_string(modelIds.size()) +
                                 " model");

          break;
        }
        case agent::AgentEvent::AskQuestion: {
          // Inline prompt: show the question and park input — the next Enter
          // is routed to the agent as the answer instead of a new prompt.
          appendLine("·cmd", "AGENT ASKS: " + ev.text);
          appendLine("·cmd", "your next message answers it; empty line passes");
          pendingAsk.store(true);
          // Also park the model-visible status (spinner does "thinking").
          setStatus(true, /*tickSpinner=*/false);
          break;
        }
        case agent::AgentEvent::BusyChanged: {
          bool nowBusy = ev.text == "1";
          busyNow.store(nowBusy);
          setStatus(nowBusy, /*tickSpinner=*/false);
          if (nowBusy) {
            // TURN START is an explicit re-arm (Phase 1): the operator
            // submitted something — "take me to the new turn".
            rearmFollow();
            // Arm the busy-tick (spinner + thinking-header seconds).
            syncTick();
            // New turn: reset live state. The FEED's reset rides in the
            // SINK (the worker thread, in the sink's event order ✓) —
            // clearing it here would race a delta that already folded ✗.
            curTarget->live.thinkingPara.reset();
            if (curTarget->live.thinkHeaderPara) { curTarget->live.thinkHeaderPara->visible = false; curTarget->live.thinkHeaderPara.reset(); }
            if (curTarget->live.thinkTailPara) { curTarget->live.thinkTailPara->visible = false; curTarget->live.thinkTailPara.reset(); }
            curTarget->live.liveReplyPara.reset();
            curTarget->live.liveReplyRow.reset();
            curTarget->liveRows.clear();
            curTarget->live.liveConsumed = false;
            curTarget->live.replyParkArmed = true;  // new turn: re-arm the once-per-reply park
            curTarget->live.reasonSpansCache = StyledText();
            curTarget->live.reasonRenderedUpTo.clear();
            turnStart = std::chrono::steady_clock::now();
            curTarget->live.segmentStart = turnStart;
          } else {
            // Turn complete: park the live reasoning segment (collapseThinking
            // settles it into a Thought block). The paras are reset below —
            // WITHOUT a park here the whole block is DROPPED (the operator's
            // "still not parking thinking block on interrupt with steer": the
            // steer+Esc race closes the turn while reasoning is live, and an
            // unparked reset loses it).
            collapseThinking();
            /// Steer-pin safety: the drain rules keep a steered turn OPEN
            // until the model answers, so pins reaching turn-end mean a
            // hard kill (second Esc) — reconcile the markers so storage
            // never disagrees with the painted order.
            if (curTarget->parts.hasPendingSteerPins())
              curTarget->remapParts(
                  curTarget->parts.deliverPendingSteers());
            // Turn finished -> disarm the busy-tick (unless a lane still
            // runs - the background-child case: the child's spinner must
            // keep spinning after the parent's turn ended).
            syncTick();
            if (cpu_probe::enabled()) {
              cpu_probe::setGauge("parts", transcript->activeBuf().parts());
              cpu_probe::flushProbes();  // final per-turn probe summary
            }
            // Dispatch the oldest queued prompt (if any): kimi's turn-ended
            // drain. The queue head was already painted as a "you" row when
            // it was queued — don't repaint it now.
            if (!queuedPrompts.empty()) {
              const std::string next = queuedPrompts.front();
              queuedPrompts.pop_front();
              agent.submit(next);
            }
          }
          break;
        }
        default:
          break;
      }
  };

  // THE SINK (the worker thread's side ✓): ONE posted callback per event ✓
  // — the delta case posts its own paint ✓ (the feed's dirty flag coalesces
  // the paint work ✓) and the other events post their handler ✓. The post
  // ORDER is the event order ✓ (the FIFO ✓), so a delta's paint precedes
  // the next event's handler ✓ (the tool row's position and the reasoning
  // park depend on the live rows existing ✓).
  agent.setEventSink([&](const agent::AgentEvent& ev) {
    if (ev.type == agent::AgentEvent::ReasonChunk ||
        ev.type == agent::AgentEvent::TextChunk) {
      // THE DELTA: fold it into the feed ON THE WORKER ✓ (the feed's mutex
      // ✓). O(new bytes) per delta — the accumulation is per-ROUND now (the
      // ToolCallStart boundary clears it), so no re-extraction of earlier
      // rounds' envelopes is possible ✓.
      {
        std::lock_guard<std::mutex> lk(feed.m);
        if (ev.type == agent::AgentEvent::ReasonChunk) {
          feed.reasoning += ev.text;
        } else {
          feed.content += ev.text;
        }
        feed.dirty = true;
      }
      app.post([&]() { flushLivePaint(); });
      return;
    }
    // THE TURN START: the FEED's reset rides HERE — on the worker, in the
    // sink's event order ✓. The turn-start event is emitted BEFORE the
    // turn's deltas ✓, so the reset can never wipe a delta that already
    // folded ✓ (an UI-side reset would race the fold ✗).
    if (ev.type == agent::AgentEvent::BusyChanged && ev.text == "1") {
      std::lock_guard<std::mutex> lk(feed.m);
      feed.reasoning.clear();
      feed.content.clear();
      feed.dirty = false;
    }
    // The event is captured BY VALUE ✓ — the posted callback runs AFTER
    // this sink call returns ✓, so a by-reference capture would dangle ✗.
    app.post([ev, &handleAgentEvent]() { handleAgentEvent(ev); });
  });

  // Enter submits (Input has no built-in submit callback; a global binding
  // keeps chat behavior uniform regardless of focus). Raw mode delivers CR.
  // Slash-command dispatch table (P1). One entry per command; handlers
  // receive the argument text after "<name> " ("" when the command was typed
  // bare). /help is GENERATED from this table so the help text can never
  // drift from behavior. Matching: exact name/alias, or name/alias followed
  // by a space (the rest of the line becomes the argument).
  struct SlashCommand {
    std::string name;    // e.g. "/model"
    std::string alias;   // optional second name, "" when none
    std::string usage;   // shown by /help
    std::function<void(const std::string&)> run;
  };
  // Toggle "show thinking" — /thinking IS the master (the per-block click
  // owns a single block between master syncs). Delegates to a parallel
  // lambda that redoes the same paragraphs — call it so we land on a
  // consistent state.
  auto toggleThinking = [&]() {
    showThinking = !showThinking;
    // Persist the mode ✓ (the agent's global KV — boot reads it back ✓).
    agent.memoryStore()->setMemory("main", "ui.show_thinking",
                                   showThinking ? "1" : "0");
    // EVERY TARGET'S PARKED BLOCKS (the parity - spec 4.3): the
    // main's AND every lane's - a SETTLED lane's body IS its parked
    // block (the review's I4: the lane's marker never flipped).
    //
    // /thinking IS THE MASTER (the 2026-11-20 lane view): it re-syncs
    // EVERY block in EVERY target to the mode - the blocks may diverge
    // afterwards (each row toggles only itself). The byte-flip hack (the
    // "hdr[4] = ..." line) is gone: the header is rebuilt from the
    // block's title + duration + expanded flag.
    auto flipParked = [&](PaintTarget& T) {
      for (auto& blk : T.live.collapsedThink) {
        if (!blk.para) continue;
        blk.expanded = showThinking;
        rebuildThinkBlock(T, blk);
      }
      // THE LIVE BLOCK FOLLOWS THE MASTER TOO ✓ (the 2026-11-22 ruling):
      // /thinking re-syncs the live block's own disclosure ✓ — the click
      // owns it between the master's syncs ✓.
      T.live.disclosure.syncMaster(showThinking);
    };
    flipParked(mainTarget);
    for (auto& [laneSession, lane] : childLanes) {
      (void)laneSession;
      flipParked(lane.target);
    }
    // Scroll discipline (mirror of the tool-row toggle, ~L1320):
    // content_height is stale until the next layout, and pinTail()
    // reads it — a COLLAPSE shrinks the content while scroll_offset
    // still points into the pre-shrink tail, so the viewport strands
    // in the blank region past the new content end ("scrolled to
    // empty bottom": everything vanishes, resize can't save it while
    // the stale pin keeps re-arming). Clamp against the fresh child
    // sum; the layout-time pin then lands inside real content.
    //
    // THE VIEW'S OWN STORE (the 2026-11-20 lane view): the toggle rebuilds
    // EVERY target's parked blocks, so EVERY view's content shrank — each
    // view's offset must be clamped against ITS OWN rows. The old code
    // clamped the MAIN's offset even when a lane was focused (the lane's
    // viewport stranded past its own content end).
    clampTargetOffset(&mainTarget, transcript->scroll_offset);
    for (auto& [laneSession, lane] : childLanes)
      clampTargetOffset(&lane.target, lane.scrollOffset);
    // The LIVE segment follows the new mode immediately (header-only vs
    // header+tail) instead of waiting for the next reasoning delta. Mark
    // dirty: the paint gate bails on a clean feed (no queued delta).
    // Scope the lock to the flag ONLY — paintLiveBlocks re-locks feed.m
    // (dirty check + buffer read), so holding it across the call is a
    // self-deadlock on the UI thread that also wedges the worker's next
    // ReasonChunk in the event sink (both threads queue on feed.m forever).
    if (curTarget->live.thinkHeaderPara) {
      {
        std::lock_guard<std::mutex> lk(feed.m);
        feed.dirty = true;
      }
      if (!showThinking) {
        // HIDE mid-stream: clear the live body paras NOW. Without this
        // the last show-mode paint lingers as a frozen block (hide mode
        // paints no body, so nothing ever replaces it). Hidden paras
        // are skipped by the layout — no blank rows; the show-mode paint
        // re-arms visible on the next delta. (The first attempt at this
        // fix "failed" only because the keystroke starved behind the
        // wake-pipe flood — fixed in the vendored readRawEvent.)
        if (curTarget->live.thinkTailPara) {
          curTarget->live.thinkTailPara->set_styled(StyledText());
          curTarget->live.thinkTailPara->visible = false;
        }
        if (curTarget->live.thinkingPara) {
          curTarget->live.thinkingPara->set_styled(StyledText());
          curTarget->live.thinkingPara->visible = false;
        }
        // Reset the render cache: re-expanding mid-stream rebuilds the
        // closed blocks from the full liveBody (one-time O(body) pass
        // on a user-triggered event — the per-delta contract resumes
        // immediately after).
        curTarget->live.reasonSpansCache = StyledText();
        curTarget->live.reasonRenderedUpTo.clear();
        curTarget->live.reasonClosedDirty = false;
      }
      {
        cpu_probe::ScopeProbe p("PLB_total");
        std::string reasoning, reply;
        {
          std::lock_guard<std::mutex> lk(feed.m);
          reasoning = feed.reasoning;
          reply = nexus::tui::liveReplyText(feed.content);
        }
        {
          std::lock_guard<std::mutex> lk(feed.m);
          feed.dirty = false;
        }
        curTarget->live.reasoning = reasoning;  // the FULL segment ✓
        paintLiveBlocks(reasoning, reply);
      }
    }
    // THE LANES FOLLOW THE TOGGLE (the parity task 3 — spec 4.3 ✓):
    // /thinking is GLOBAL ✓, so every LANE's body must repaint too ✓
    // (the lane's own text ✓ — 1:1 with the main ✓). NOT gated on the
    // main's live header ✓ — the main can be idle while a child still
    // streams ✓ (the review's I4 ✓).
    for (auto& [laneSession, lane] : childLanes) {
      (void)laneSession;
      PaintTarget* savedLaneTarget = curTarget;
      curTarget = &lane.target;
      paintLiveBlocks(lane.reasonBuf,
                      nexus::childSettledBody(std::string(),
                                              lane.replyBuf));
      curTarget = savedLaneTarget;
    }
  };


  // ==== The session actions (2026-11-13) ===================================
  //
  // rename / delete / export / backup — shared by the /sessions picker's
  // ROW KEYS and the slash commands ✓ (one implementation ✓ — the picker
  // and the command can never drift ✓).
  //
  // opencode parity: the title is a COLUMN (the id never changes ✓), the
  // delete is a TWO-PRESS confirm ✓ (no undo ✓), the export is markdown or
  // JSON ✓.

  /// The export: the session's markdown + JSON, written to the cwd ✓
  /// (opencode's `session-<uuid>.md|.json` naming ✓). Returns the two
  /// paths (empty = a write failed ✓).
  auto exportSessionTo = [&](const std::string& sid, std::string* mdPath,
                             std::string* jsonPath) {
    nexus::ContextManager reader(cfg.dbPath);
    const auto events = reader.getEvents(sid);
    const std::string title = reader.sessionTitle(sid);
    const std::string md = nexus::exportSessionMarkdown(events, title, sid);
    const std::string js = nexus::exportSessionJson(events, title, sid);
    const std::string mdName = "session-" + sid + ".md";
    const std::string jsName = "session-" + sid + ".json";
    bool ok = true;
    {
      std::ofstream f(mdName);
      if (!f) ok = false;
      else {
        f << md;
        ok = f.good();
      }
    }
    if (ok) {
      std::ofstream f(jsName);
      if (!f) ok = false;
      else {
        f << js;
        ok = f.good();
      }
    }
    if (!ok) {
      appendLine("!error", "the export failed to write " + mdName + " / " +
                                jsName);
      if (mdPath) mdPath->clear();
      if (jsonPath) jsonPath->clear();
      return;
    }
    if (mdPath) *mdPath = mdName;
    if (jsonPath) *jsonPath = jsName;
    appendLine("·cmd", "exported " + sid + " → " + mdName + " + " + jsName);
  };

  /// The rename prompt: the app's INPUT LINE is the field ✓ (2026-11-14).
  ///
  /// Why not a dialog: the app has ONE global picker slot ✓ (the
  /// collision-erase class ✓ — `g_activePicker` ✓) — a rename dialog
  /// opened from the picker's row key would STEAL that slot ✓ and the
  /// picker's keys would die with it ✓ (the live e2e ✓). The input line
  /// is the app's own text field ✓ — no nesting ✓.
  ///
  /// The flow: the picker closes ✓, the input takes the focus ✓ with a
  /// placeholder that says what is expected ✓, the next Enter commits ✓,
  /// Esc cancels ✓.
  std::string pendingRenameSession;  // the session awaiting its title ✓
  auto armRename = [&](const std::string& sid) {
    pendingRenameSession = sid;
    input->placeholder = "new title for " + sid +
                         " — Enter saves, Esc cancels";
    appendLine("·info",
               "renaming " + sid + " — type the new title and press Enter");
  };
  /// The commit (the input's Enter ✓) and the cancel (Esc ✓).
  auto commitPendingRename = [&](const std::string& title) -> bool {
    if (pendingRenameSession.empty()) return false;
    const std::string sid = pendingRenameSession;
    pendingRenameSession.clear();
    input->placeholder = " Message the agent…";
    nexus::ContextManager w(cfg.dbPath);
    const bool ok = w.renameSession(sid, title);
    appendLine(ok ? "·cmd" : "!error",
               ok ? "session renamed: " + sid : "session not found: " + sid);
    return true;
  };

  /// The rename prompt: the app's input line is the field ✓ (see
  /// armRename ✓).
  auto promptForSessionTitle = [&](const std::string& sid,
                                   const std::string& current) {
    (void)current;
    armRename(sid);
  };

  /// The delete: erase the session's rows ✓ (the typed log included ✓).
  /// The LIVE session is protected ✓ (eraseSession's own fence ✓).
  auto deleteSessionBy = [&](const std::string& sid) {
    nexus::ContextManager reader(cfg.dbPath, agent.sessionName());
    const bool ok = reader.eraseSession(sid);
    appendLine(ok ? "·cmd" : "!error",
               ok ? "session deleted: " + sid : "session not deleted: " + sid);
    return ok;
  };

  // ==== The /config browser (the config-interface pass, Task 7) =============
  //
  // The schema-driven browser + editor for the whole configuration surface
  // (plans/2026-12-22-config-interface-pass-design.md §"The full
  // configuration UI"): the SEAM (src/tui/config_browser.h ✓ — Task 6 ✓)
  // renders the rows from schemas/config.schema.json + the config file;
  // edits STAGE in memory (the file is untouched until save); /config save
  // validates the staged config against the schema (the same valijson gate
  // the loader runs — a failure NAMES the offending knob and blocks the
  // write) and writes through the atomic-swap writer (saveConfigKeys ✓).
  // Secret (api_key/key) rows are masked in the display and need a
  // two-press confirmation to edit (the operator's file, their keys).
  //
  // The browser edits the BASE config file (configPath — what the writer
  // writes); the .local.json overlay still wins at load (the design's N2 —
  // the load-time overlay-shadow warn names the shadowing).
  //
  // THE MODELS SURFACE lives in the browser (the design §6 + the
  // operator's per-role requirement): the chat row stages inference.model
  // (the save applies it LIVE through the pool-scoped setModel ✓ —
  // role-reserved providers keep their own models — NEVER providers[0] by
  // position); a role row stages inference.role_models.<role> by MANUAL
  // text entry (the operator's choice — reserved models are specific known
  // ids; no per-role catalog fetch) and applies at the next launch.

  nexus::ConfigEditStore configStore;  ///< the staged edits (survive close)
  rapidjson::Document configDoc;       ///< the config file's document (the
                                       ///< browser's value source; re-read
                                       ///< on every open/save)

  /// The inline-edit field state (the input line is the field ✓ — the
  /// rename-flow pattern ✓): the row awaiting its value + whether the
  /// browser reopens after the commit/cancel.
  struct PendingConfigEdit {
    bool active = false;
    bool reopenBrowser = false;
    nexus::ConfigBrowserRow row;
  };
  PendingConfigEdit pendingConfigEdit;

  /// The editor entry points + the browser opener (the row actions and the
  /// editors reference each other — std::function slots break the
  /// lambda-in-own-initializer cycle; every slot is assigned before any is
  /// called). UI-thread-only (the browser owns all of it).
  std::function<void(const nexus::ConfigBrowserRow&)> openConfigValueEditor;
  std::function<void(const nexus::ConfigBrowserRow&)> openConfigInlineEditor;
  std::function<void(const nexus::ConfigBrowserRow&)> openConfigSecretConfirm;
  std::function<void()> openConfigBrowser;

  /// The browser title — ONE source ✓ (openConfigBrowser sets it on open;
  /// the 'u' row key refreshes it after an unstage, so the staged count is
  /// never stale ✓).
  auto configTitle = [](std::size_t staged) -> std::string {
    return staged > 0
               ? " config — " + std::to_string(staged) +
                     " staged — Enter edits · u unstages · s saves · "
                     "Esc closes "
               : " config — Enter edits · u unstages · s saves · Esc closes ";
  };

  /// Re-read the config file into configDoc (the typed-parse gate ✓).
  auto loadConfigDoc = [&]() -> bool {
    std::ifstream f(configPath);
    if (!f.is_open()) {
      appendLine("!error", "cannot open " + configPath);
      return false;
    }
    const std::string text((std::istreambuf_iterator<char>(f)),
                           std::istreambuf_iterator<char>());
    rapidjson::Document doc;
    std::string err;
    if (!nexus::parseJsonObject(text, doc, &err)) {
      appendLine("!error", configPath + " is not a JSON object: " + err);
      return false;
    }
    configDoc = std::move(doc);
    return true;
  };

  /// THE SAVE (the /config save command + the browser's 's' key — ONE
  /// implementation ✓): validate the staged patches against the schema on
  /// a COPY of the file's document, then write through the atomic-swap
  /// writer. A failed validation NAMES the offending knob and blocks the
  /// write (the staged edits stay — fix or undo, then save again).
  /// @return true when the staged edits were WRITTEN to the file (the
  /// browser's 's' key reopens fresh on true ✓); false on no-edits, a
  /// validation block, or a write failure (the browser stays as-is ✓).
  auto saveStagedConfig = [&]() -> bool {
    auto patches = configStore.patches();
    if (patches.empty()) {
      appendLine("·info",
                 "no staged config edits — open /config to stage them");
      return false;
    }
    if (!loadConfigDoc()) return false;
    // The staged config = the file's document + the patches, validated
    // with the SAME gate the loader runs (a failed validation blocks the
    // save and names the knob).
    rapidjson::Document staged;
    staged.CopyFrom(configDoc, staged.GetAllocator());
    std::string err;
    if (!nexus::applyConfigPatches(staged, patches, err)) {
      appendLine("!error", "the staged edits could not be applied: " + err);
      return false;
    }
    std::string verr;
    if (!agent::validateAgainstSchema(staged, &verr)) {
      appendLine("!error",
                 "save blocked — the staged config is invalid: " + verr);
      return false;
    }
    // The chat model takes effect LIVE after the write (the pool-scoped
    // setModel ✓ — role-reserved providers keep their own models); a
    // role-model change applies at the next launch (the running engine
    // holds its loaded config).
    std::string newModel;
    bool roleTouched = false;
    for (const auto& p : patches) {
      if (p.remove) continue;
      if (p.path.size() == 2 && p.path[0] == "inference" &&
          p.path[1] == "model" && p.value.IsString()) {
        newModel = std::string(p.value.GetString(),
                               p.value.GetStringLength());
      }
      if (p.path.size() >= 2 && p.path[0] == "inference" &&
          p.path[1] == "role_models")
        roleTouched = true;
    }
    if (!nexus::saveConfigKeys(configPath, std::move(patches), err)) {
      // The operator must NEVER see a silent config loss (the design).
      Logger::log("config save failed: " + err, Logger::ERROR, "config");
      appendLine("!error", "the config write failed: " + err);
      return false;
    }
    configStore.clear();
    appendLine("·cmd",
               "config saved — staged edits written to " + configPath);
    if (roleTouched)
      appendLine("·info",
                 "role-model changes apply at the next launch (the running "
                 "engine keeps its loaded model)");
    if (!newModel.empty()) {
      agent.setModel(newModel);
      cfg.llama.model = newModel;
      setStatus(busyNow.load(), /*tickSpinner=*/false);
      appendLine("·cmd", "model set to " + newModel);
    }
    return true;
  };

  // The VALUE editor (enums + booleans): a PickerDialog of the choices ✓.
  // The browser was dismissed before this runs (the picker yields ✓ — the
  // app's ONE global picker slot ✓); the close hook reopens it ✓.
  openConfigValueEditor = [&](const nexus::ConfigBrowserRow& row) {
    std::vector<std::string> options;
    if (row.type == nexus::ConfigRowType::kBoolean) {
      options = {"true", "false"};
    } else {
      options = row.enumValues;
    }
    if (options.empty()) {
      appendLine("!error", row.pathText + " has no choices to pick from");
      openConfigBrowser();
      return;
    }
    auto dlg = std::make_shared<PickerDialog>(&app);
    dlg->set_title(" " + row.pathText + " — Up/Down, Enter picks, Esc ");
    std::weak_ptr<PickerDialog> dlg_weak = dlg;
    auto list = std::make_shared<ScrollableVertical>();
    for (const auto& opt : options) {
      std::string label = opt.empty() ? "(empty)" : opt;
      if (opt == row.rawText) label += "  (current)";
      auto btn = std::make_shared<Button>(label);
      btn->fixed_height = 1;
      btn->alignment = Alignment::Left;
      auto pick = [opt, row, dlg_weak, &configStore, &appendLine]() {
        std::string err;
        if (configStore.stage(row, opt, err)) {
          appendLine("·cmd",
                     "staged " + row.pathText + " = " +
                         (row.secret ? "<masked>" : opt) +
                         " — /config save writes it");
        } else {
          appendLine("!error", err);
        }
        if (auto d = dlg_weak.lock()) d->dismiss();
        // on_close reopens the browser ✓
      };
      btn->set_on_click(dlg->registerPick(pick));
      dlg->rows.push_back(btn);
      list->add(btn);
    }
    auto sz = Terminal::getSize();
    dlg->fixed_height =
        std::min((int)options.size() + 4, std::max(5, sz.second - 4));
    dlg->fixed_width = std::min(64, std::max(20, sz.first - 4));
    dlg->height = dlg->fixed_height;
    dlg->width = dlg->fixed_width;
    dlg->add(list);
    dlg->list = list;  // select() dereferences dlg->list->scroll_offset
    // NO armGhostEnter HERE ✓: this picker is opened from the POST queue
    // (a separate loop iteration from the triggering Enter ✓ — the action
    // that scheduled the post already returned), so NO Enter is in flight
    // when it opens. Arming the ghost would drop the operator's FIRST real
    // Enter (the pick) ✓ — the 2026-12-03 ghost class applies only to
    // pickers opened INSIDE an Enter dispatch (the /config browser itself ✓,
    // whose ghost lands on a header no-op ✓).
    input->set_focus(false);  // keep arrows/Enter off the input
    dlg->on_close = [&openConfigBrowser]() { openConfigBrowser(); };
    dlg->open();
    dlg->select(0);  // after open() so the list height is real
  };

  // The INLINE editor (strings + numbers + lists): the app's INPUT LINE is
  // the field ✓ (the rename-flow pattern ✓) — the next Enter stages, Esc
  // cancels (the submitInput / cancel handlers own those paths ✓).
  openConfigInlineEditor = [&](const nexus::ConfigBrowserRow& row) {
    pendingConfigEdit.active = true;
    pendingConfigEdit.reopenBrowser = true;
    pendingConfigEdit.row = row;
    input->placeholder =
        " " + row.pathText +
        (row.secret ? " (secret — the typed value stages as-is)" : "") +
        " — Enter stages, Esc cancels";
    appendLine("·info",
               "editing " + row.pathText +
                   " — type the new value and press Enter (Esc cancels)");
    requestInputFocus();
  };

  // The SECRET CONFIRM (the design §5: "editing one is allowed but
  // requires an explicit confirmation — the operator's file, their keys").
  // A two-row picker: "yes" opens the inline editor for the new value,
  // "no"/Esc cancels and reopens the browser. The browser was dismissed
  // before this runs (the post yielded it ✓), so the dialog stack is empty
  // here ✓. This dialog is opened from the POST queue (a separate loop
  // iteration from the triggering Enter ✓) — NO ghost Enter is in flight,
  // so armGhostEnter is NOT armed (it would drop the operator's first real
  // Enter ✓).
  openConfigSecretConfirm = [&](const nexus::ConfigBrowserRow& row) {
    auto dlg = std::make_shared<PickerDialog>(&app);
    dlg->set_title(" CONFIRM — edit the secret " + row.pathText + "? ");
    auto list = std::make_shared<ScrollableVertical>();
    std::weak_ptr<PickerDialog> dlg_weak = dlg;
    struct ConfirmState {
      bool confirmed = false;
    };
    auto conf = std::make_shared<ConfirmState>();
    auto addRow = [&](const std::string& label, bool isConfirm) {
      auto btn = std::make_shared<Button>(label);
      btn->fixed_height = 1;
      btn->alignment = Alignment::Left;
      auto pick = [isConfirm, conf, dlg_weak]() {
        conf->confirmed = isConfirm;
        if (auto d = dlg_weak.lock()) d->dismiss();
        // on_close routes on conf->confirmed ✓
      };
      btn->set_on_click(dlg->registerPick(pick));
      dlg->rows.push_back(btn);
      list->add(btn);
    };
    addRow("yes — type the new value (Enter)", true);
    addRow("no — cancel", false);
    auto sz = Terminal::getSize();
    dlg->fixed_height = std::min(6, std::max(5, sz.second - 4));
    dlg->fixed_width = std::min(64, std::max(20, sz.first - 4));
    dlg->height = dlg->fixed_height;
    dlg->width = dlg->fixed_width;
    dlg->add(list);
    dlg->list = list;  // select() dereferences dlg->list->scroll_offset
    input->set_focus(false);  // keep arrows/Enter off the input
    // on_close: confirm → the inline editor; cancel/Esc → reopen the
    // browser ✓. The hook is TAKEN OUT before the close (picker_close.h ✓),
    // so it survives the dialog's destruction ✓; its captures are by value
    // or main-scope references ✓.
    dlg->on_close =
        [conf, row, &openConfigInlineEditor, &openConfigBrowser]() {
          if (conf->confirmed)
            openConfigInlineEditor(row);
          else
            openConfigBrowser();
        };
    dlg->open();
    dlg->select(0);  // after open() so the list height is real
  };

  // THE BROWSER (the /config command + every editor's reopen path).
  openConfigBrowser = [&]() {
    if (!loadConfigDoc()) return;
    // The schema is the single source of the surface ✓.
    rapidjson::Document schema;
    {
      std::ifstream sf("schemas/config.schema.json");
      if (!sf.is_open()) {
        appendLine("!error",
                   "the config schema is missing "
                   "(schemas/config.schema.json) — /config renders its "
                   "surface from the schema");
        return;
      }
      const std::string stext((std::istreambuf_iterator<char>(sf)),
                              std::istreambuf_iterator<char>());
      std::string serr;
      if (!nexus::parseJsonObject(stext, schema, &serr)) {
        appendLine("!error", "the config schema does not parse: " + serr);
        return;
      }
    }
    const auto rows = nexus::buildConfigBrowserRows(schema, configDoc);
    if (rows.empty()) {
      appendLine("!error", "the config browser rendered no rows");
      return;
    }

    auto dlg = std::make_shared<PickerDialog>(&app);
    std::weak_ptr<PickerDialog> dlg_weak = dlg;
    dlg->set_title(configTitle(configStore.size()));
    auto list = std::make_shared<ScrollableVertical>();

    // THE ROW STATE IS OWNED (the sessions-picker pattern ✓): the row keys
    // and the actions run LONG AFTER this lambda returned — the state lives
    // in a shared struct, captured BY VALUE ✓.
    struct CfgBrowserRows {
      std::vector<nexus::ConfigBrowserRow> rows;     ///< the knob rows
      std::vector<std::shared_ptr<Button>> buttons;  ///< display rows
                                                     ///< (headers + knobs),
                                                     ///< parallel to the
                                                     ///< dialog's rows/actions
      std::vector<int> knobIndexOf;  ///< display row → rows index (-1: header)
    };
    auto state = std::make_shared<CfgBrowserRows>();
    state->rows = rows;

    // The row label: "label = value" (+ " *" when staged — the staged text
    // wins; secrets stay masked ✓).
    auto rowLabel = [&](const nexus::ConfigBrowserRow& row) -> StyledText {
      const auto& th = Theme::current();
      const bool staged = configStore.hasStaged(row.path);
      std::string val = row.valueText;
      if (staged) {
        const std::string st = configStore.stagedTextOf(row.path);
        val = row.secret ? nexus::maskSecretValue(st) : st;
      }
      const std::string text =
          " " + row.label + " = " + val + (staged ? "  *" : "");
      if (row.secret) return StyledText().colored(text, th.warning);
      return StyledText().add(text);
    };

    std::string lastSection;
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto& row = rows[i];
      if (row.section != lastSection) {
        lastSection = row.section;
        const auto& th = Theme::current();
        auto hdr = std::make_shared<Button>(StyledText().colored_bold(
            "\u2500\u2500 " + row.section + " \u2500\u2500", th.secondary));
        hdr->fixed_height = 1;
        hdr->alignment = Alignment::Left;
        state->buttons.push_back(hdr);
        state->knobIndexOf.push_back(-1);
        dlg->rows.push_back(hdr);
        list->add(hdr);
        dlg->actions.push_back([]() {});  // the header is a no-op row
      }
      auto btn = std::make_shared<Button>(rowLabel(row));
      btn->fixed_height = 1;
      btn->alignment = Alignment::Left;
      const int knobIdx = (int)state->rows.size();
      state->rows.push_back(row);
      state->buttons.push_back(btn);
      state->knobIndexOf.push_back(knobIdx);
      dlg->rows.push_back(btn);
      list->add(btn);
      // THE EDIT ACTION — wrapped in the ONE-SHOT CLAIM ✓
      // (PickerActivation::wrap via wrapAction): nexustui dispatches Enter
      // TWICE (the app's registered key → routeEnter, AND the dialog's own
      // on_event — the focused-row Button does NOT consume, because the
      // dispatch target App::focused_widget_ is only refreshed by the focus
      // WALK, never by select()'s set_focus — the live probe's finding).
      // The claim lets the action run EXACTLY ONCE per opening ✓ — the
      // repo's canonical dedup (every existing picker relies on it ✓).
      // One-shot is correct HERE: the action yields the browser (the post
      // below dismisses it), so each opening carries one edit; the browser
      // REOPENS after the editor with a FRESH claim ✓. The Button's own
      // on_click stays EMPTY (the claim is the only gate ✓), and the ghost
      // Enter (the one that typed /config) lands on a HEADER row (a raw
      // no-op, never claimed ✓) — harmless ✓.
      //
      // THE PICKER YIELDS — DEFERRED (the 2026-11-23 picker segfault class
      // ✓ — picker_close.h's banner): dismiss() drops the dialog's last
      // references, so the dialog — and the actions vector HOLDING THIS
      // VERY std::function — is destroyed inside the dismiss. An action
      // that kept running afterwards would read its own freed captures.
      // The yield is therefore POSTED ✓: the dismiss + the editor open run
      // on the NEXT loop iteration (the app's post queue ✓ — outside any
      // dialog dispatch ✓), everything they need copied BY VALUE ✓.
      auto editAction = [state, knobIdx, dlg_weak, &app,
                         &openConfigValueEditor, &openConfigInlineEditor,
                         &openConfigSecretConfirm]() {
        const nexus::ConfigBrowserRow& row = state->rows[knobIdx];
        if (!row.editable) return;
        const nexus::ConfigBrowserRow rowCopy = row;
        app.post([dlg_weak, rowCopy, &openConfigValueEditor,
                  &openConfigInlineEditor,
                  &openConfigSecretConfirm]() {
          if (auto d = dlg_weak.lock()) d->dismiss();
          if (rowCopy.secret)
            openConfigSecretConfirm(rowCopy);  // explicit confirmation ✓
          else if (rowCopy.type == nexus::ConfigRowType::kEnum ||
                   rowCopy.type == nexus::ConfigRowType::kBoolean)
            openConfigValueEditor(rowCopy);
          else
            openConfigInlineEditor(rowCopy);
        });
      };
      dlg->actions.push_back(dlg->wrapAction(editAction));
    }

    // THE ROW KEYS (the picker's own event path ✓ — the dialog NEVER
    // registers keys on the app ✓): u = unstage the selected row, s = save
    // the staged edits ✓.
    dlg->on_row_key = [state, rowLabel, dlg_weak, &configStore, &appendLine,
                       &saveStagedConfig, &app, &configTitle,
                       &openConfigBrowser](char key, int row) {
      if (row < 0 || row >= (int)state->buttons.size()) return;
      const int knobIdx = state->knobIndexOf[row];
      if (key == 'u') {
        if (knobIdx < 0) return;
        const auto& r = state->rows[knobIdx];
        if (configStore.undo(r.path)) {
          state->buttons[row]->set_label(rowLabel(r));
          // Refresh the title (the staged count changed ✓ — never stale).
          if (auto d = dlg_weak.lock())
            d->set_title(configTitle(configStore.size()));
          appendLine("·cmd", "unstaged " + r.pathText);
        } else {
          appendLine("·info", r.pathText + " has no staged edit");
        }
      } else if (key == 's') {
        if (saveStagedConfig()) {
          // Success → REOPEN fresh, DEFERRED ✓: this runs inside the
          // dialog's OWN dispatch (the 's' key), so dismissing + reopening
          // synchronously would be the use-after-free / ghost class. The
          // post reopens on the next iteration; the reopen reloads the
          // SAVED file, so the rows show the written values with no staged
          // markers and the title reads "0 staged" ✓.
          app.post([dlg_weak, &openConfigBrowser]() {
            if (auto d = dlg_weak.lock()) d->dismiss();
            openConfigBrowser();
          });
        }
        // Failure (validation block / write error): the browser stays open
        // ✓ — the staged edits are intact (fix or undo, then save again).
      }
    };

    auto sz = Terminal::getSize();
    dlg->fixed_height = std::min((int)state->buttons.size() + 2,
                                 std::max(6, sz.second - 4));
    dlg->fixed_width = std::min(100, std::max(40, sz.first - 4));
    dlg->height = std::max(6, dlg->fixed_height);
    dlg->width = std::max(40, dlg->fixed_width);
    dlg->add(list);
    dlg->list = list;  // select() dereferences dlg->list->scroll_offset
    input->set_focus(false);  // keep arrows/Enter off the input
    dlg->on_close = [&requestInputFocus, &lastFocused, &reflectFocus]() {
      requestInputFocus(/*afterDialogClose=*/true);
      lastFocused = true;
      reflectFocus();
    };
    dlg->open();
    dlg->select(0);  // after open() so the list height is real
  };

  const std::vector<SlashCommand> kSlashCommands = {
      {"/init", "", "/init",
       [&](const std::string&) {
         agent.initProject();
         appendLine("·cmd", "writing AGENTS.md…");
       }},
      {"/compact", "", "/compact",
       [&](const std::string&) {
          agent.compactNow();
          appendLine("·cmd", "compacting conversation context…");
        }},
      {"/distill", "", "/distill",
       [&](const std::string&) {
          agent.requestDistill();
          appendLine("·cmd",
                     "distill requested — the capture pass runs within seconds…");
        }},
      {"/memory", "", "/memory | /memory forget <id-prefix>",
       [&](const std::string& arg) {
          // THE OPERATOR REVIEW SURFACE ✓ (G1 Task 12 — claude-code's
          // /memory adapted to a STORE instead of files ✓): bare /memory
          // lists the "main" scope's record heads ✓ (bounded ✓);
          // "/memory forget <prefix>" deletes the exact record ✓
          // (deleteRecord ✓ — bands ride ✓). The store is thread-safe ✓
          // (dbMutex_ ✓).
          nexus::ContextManager* store = agent.memoryStore();
          if (!store) {
            appendLine("·cmd", "memory: no store");
            return;
          }
          if (arg.rfind("forget", 0) == 0) {
            std::string prefix = arg.size() > 6 ? arg.substr(6) : std::string();
            std::size_t b = 0;
            while (b < prefix.size() && prefix[b] == ' ') ++b;
            const std::string p = prefix.substr(b);
            if (p.empty()) {
              appendLine("·cmd", "usage: /memory forget <id-prefix>");
              return;
            }
            std::vector<std::string> matches;
            for (const auto& r : store->listRecords("main"))
              if (r.id.rfind(p, 0) == 0) matches.push_back(r.id);
            if (matches.empty()) {
              appendLine("·cmd", "memory: no record matches '" + p + "'");
              return;
            }
            if (matches.size() > 1) {
              appendLine("·cmd",
                         "memory: ambiguous prefix — " +
                             std::to_string(matches.size()) +
                             " records match (extend the prefix)");
              return;
            }
            appendLine("·cmd",
                       store->deleteRecord(matches[0])
                           ? std::string("memory: forgot ") +
                                 matches[0].substr(0, 12)
                           : std::string("memory: the delete failed"));
            return;
          }
          // THE LIST ✓ — bounded ✓, the tool's records shape ✓ (the
          // operator's view ✓).
          const auto heads = store->listRecords("main");
          if (heads.empty()) {
            appendLine("·cmd", "memory: (no records)");
            return;
          }
          const auto now =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
          std::size_t shown = 0;
          for (const auto& r : heads) {
            if (shown >= 64) break;
            long long ageDays = 0;
            if (r.updatedAt > 0) {
              const long long d =
                  (now - r.updatedAt) / (1000LL * 60 * 60 * 24);
              ageDays = d > 0 ? d : 0;
            }
            std::string fact = r.fact;
            if (fact.size() > 200) fact = fact.substr(0, 200) + "...";
            appendLine("·cmd",
                       "[memory] " + r.id.substr(0, 12) + " (age " +
                           std::to_string(ageDays) + "d, " + r.status +
                           ", " + r.provenance + ") " + fact);
            ++shown;
          }
          if (heads.size() > shown)
            appendLine("·cmd", "... " +
                                   std::to_string(heads.size() - shown) +
                                   " more record(s) omitted");
        }},

      {"/thinking", "", "/thinking",
       [&](const std::string&) {
         // Thinking mode cycle: show -> hide -> show. The choice persists
         // in the agent's global KV so restarts keep it.
         toggleThinking();  // the block re-render IS the feedback — no
                            // command echo line
       }},
      {"/models", "", "/models",
       [&](const std::string&) {
         // Fire-and-forget (mailbox-based): replies land back as
         // Info/ModelsFetched on the worker thread; appended below by the
         // post marshaling.
         appendLine("·info", "fetching models …");
         agent.fetchModels();
       }},
      {"/model", "", "/model <name>",
       [&](const std::string& arg) {
         if (arg.empty()) {
           appendLine("·cmd", "usage: /model <name>");
           return;
         }
         agent.setModel(arg);
         // NO gauge reset here (operator rule, 2026-09-28): peak occupancy
         // drops only at compaction. A smaller-window model switch triggers
         // compaction at the next request build, which re-peaks naturally —
         // resetting on switch would hide that overflow pressure.
         cfg.llama.model = arg;
         setStatus(busyNow.load(), /*tickSpinner=*/false);
         appendLine("·cmd", "model set to " + arg);
       }},
      {"/config", "", "/config | /config save",
       [&](const std::string& arg) {
         // The schema-driven browser + editor (the config-interface pass,
         // Task 7): bare /config opens the browser; "/config save" writes
         // the staged edits (validate → atomic swap).
         if (arg == "save") {
           saveStagedConfig();
           return;
         }
         if (!arg.empty()) {
           appendLine("·cmd", "usage: /config | /config save");
           return;
         }
         openConfigBrowser();
       }},
      {"/session", "", "/session <name|new> | /session delete <name>",
       [&](const std::string& arg) {
         if (arg.empty() || arg == "delete") {
           appendLine("·cmd", "usage: /session <name> | new | delete <name>");
           return;
         }
         if (arg.rfind("delete ", 0) == 0) {
           // Delete a named session and its history. eraseSession() refuses
           // to erase the session passed as its protectedSessionId — pass
           // the active session so the live agent state is never orphaned
           // by deleting the history out from under it.
           std::string name = arg.substr(7);
           nexus::ContextManager reader(cfg.dbPath, agent.sessionName());
           bool ok = reader.eraseSession(name);
           appendLine(ok ? "·cmd" : "·error",
                      ok ? "session deleted: " + name
                         : "session not found: " + name);
           return;
         }
         // Direct session switch: /session NAME (or "/session new" for a
         // fresh timestamped session).
         std::string name = arg;
         if (name == "new") {
           name = "ses-" + std::to_string(std::chrono::duration_cast<
                                               std::chrono::milliseconds>(
                                               std::chrono::system_clock::now()
                                                   .time_since_epoch())
                                               .count());
         }
         agent.setSession(name);
         replayTranscriptForSession(name, /*clearFirst=*/true);  // plan C: mid-run switch clears the previous session's rows
         appendLine("·cmd", "session → " + name);
         setStatus(busyNow.load(), /*tickSpinner=*/false);
       }},
      {"/new", "", "/new",
       [&](const std::string&) {
         // A FRESH session (opencode's `session.new` ✓): the id is minted
         // here ✓ — the transcript clears ✓ and the model's context starts
         // empty ✓ (the log's surface for a new session ✓).
         const std::string name =
             "ses-" + std::to_string(std::chrono::duration_cast<
                                          std::chrono::milliseconds>(
                                          std::chrono::system_clock::now()
                                              .time_since_epoch())
                                          .count());
         agent.setSession(name);
         replayTranscriptForSession(name, /*clearFirst=*/true);
         appendLine("·cmd", "new session → " + name);
         setStatus(busyNow.load(), /*tickSpinner=*/false);
       }},
      {"/rename", "", "/rename [title]",
       [&](const std::string& arg) {
         // THE RENAME (2026-11-13): the title is a column ✓ — the id never
         // changes ✓. With no argument the prompt dialog opens ✓
         // (opencode's `/rename` ✓).
         const std::string sid = agent.sessionName();
         nexus::ContextManager reader(cfg.dbPath);
         const std::string current = reader.sessionTitle(sid);
         if (arg.empty()) {
           promptForSessionTitle(sid, current);
           return;
         }
         const bool ok = reader.renameSession(sid, arg);
         appendLine(ok ? "·cmd" : "!error",
                    ok ? "session renamed: " + sid : "session not found: " + sid);
       }},
      {"/delete", "", "/delete [session]",
       [&](const std::string& arg) {
         // THE DELETE (2026-11-13): the typed log goes with the session ✓
         // (no ghost context ✓). The LIVE session is protected ✓.
         const std::string sid = arg.empty() ? agent.sessionName() : arg;
         if (sid == agent.sessionName()) {
           appendLine("!error",
                      "refusing to delete the live session — switch away first");
           return;
         }
         deleteSessionBy(sid);
       }},
      {"/export", "", "/export [session]",
       [&](const std::string& arg) {
         const std::string sid = arg.empty() ? agent.sessionName() : arg;
         std::string mdPath, jsonPath;
         exportSessionTo(sid, &mdPath, &jsonPath);
       }},
      {"/backup", "", "/backup [path]",
       [&](const std::string& arg) {
         // THE BACKUP (2026-11-13): a consistent SQLite snapshot ✓ (the
         // backup API — WAL-safe ✓). opencode has no backup ✓ (export
         // only ✓); ours is a superset ✓.
         const std::string path =
             arg.empty()
                 ? "nexus-agent-backup-" +
                       std::to_string(std::chrono::duration_cast<
                                          std::chrono::milliseconds>(
                                          std::chrono::system_clock::now()
                                              .time_since_epoch())
                                          .count()) +
                       ".db"
                 : arg;
         nexus::ContextManager reader(cfg.dbPath);
         const bool ok = reader.backupDatabase(path);
         appendLine(ok ? "·cmd" : "!error",
                    ok ? "backup written: " + path
                       : "the backup failed: " + path);
       }},
      {"/sessions", "", "/sessions",
       [&](const std::string&) {
         // Open a picker with all sessions of this DB, newest first. Uses a
         // short-lived reader on cfg.dbPath (same file the Agent holds open).
         auto sessions = agent.sessionName();
         nexus::ContextManager reader(cfg.dbPath);
         auto all = reader.listSessions();
         if (all.empty()) {
           appendLine("·info", "no sessions in DB yet");
           return;
         }
         auto dlg = std::make_shared<PickerDialog>(&app);
         std::weak_ptr<PickerDialog> dlg_weak = dlg;
         dlg->set_title(" current: " + sessions +
                        " — Enter switches · r rename · d delete · x export ");

         auto list = std::make_shared<ScrollableVertical>();
         // THE ROW STATE IS OWNED (2026-11-14): the picker's row keys run
         // LONG AFTER this command returned ✓ — a captured reference to a
         // local would dangle ✓ (the live segfault ✓). The state lives in
         // a shared struct ✓, captured BY VALUE ✓.
         struct SessionRows {
           std::vector<std::string> ids;
           std::vector<std::shared_ptr<Button>> buttons;
           std::vector<bool> deleteArmed;
         };
         auto rows = std::make_shared<SessionRows>();
         for (const auto& entry : all) {
           const std::string& id = entry.id;
           std::string label = entry.title.empty() ? id : entry.title;
           rows->ids.push_back(id);
           auto btn = std::make_shared<Button>(label);
           btn->fixed_height = 1;
           rows->buttons.push_back(btn);
           // One pick action shared by click, Enter (dlg->actions), and the
           // Up/Down row highlight (dlg->rows) so the picker works by keyboard.
           auto pick = [id, dlg_weak = std::weak_ptr<PickerDialog>(dlg),
                        &agent, &app, &appendLine, &setStatus, &busyNow,
                        &replayTranscriptForSession]() {
             agent.setSession(id);
             // THE FLUSH + REPLAY (the live defect, 2026-11-13): the
             // picker did NOT replay the session it switched to ✓ — the
             // previous session's rows stayed on screen ("all sessions
             // appear to be displaying in the same display buffer" ✓).
             // The /session NAME path has always done this ✓ — same path
             // now ✓.
             replayTranscriptForSession(id, /*clearFirst=*/true);
             appendLine("·cmd", "session → " + id);
             // The seeded usage snapshot (peak window tokens) reads through
             // the status bar — repaint it NOW or the gauge stays frozen
             // until the next busy transition (the live "gauge isn't
             // moving on session load" report).
             setStatus(busyNow.load(), /*tickSpinner=*/false);
             if (auto d = dlg_weak.lock()) d->dismiss();
           };
           btn->set_on_click(dlg->registerPick(pick));
           dlg->rows.push_back(btn);
           list->add(btn);
         }
         // THE ROW KEYS (2026-11-13): r = rename ✓, d = delete (two-press
         // confirm ✓ — opencode parity ✓), x = export ✓. The keys go
         // through the DIALOG's own event path ✓ (the app never
         // registers them ✓ — the collision-erase class ✓).
         rows->deleteArmed.assign(all.size(), false);
         dlg->on_row_key = [rows, &agent, &cfg, &appendLine, &theme,
                            &promptForSessionTitle, &exportSessionTo,
                            &deleteSessionBy,
                            dlg_weak = std::weak_ptr<PickerDialog>(dlg)](
                           char key, int row) {
           if (row < 0 || row >= (int)rows->ids.size()) return;
           const std::string& sid = rows->ids[row];
           if (key == 'r') {
             // THE PICKER YIELDS ✓ (2026-11-14): the input line is the
             // rename field ✓ — so the picker CLOSES ✓ (the app's input
             // takes the focus ✓ — the picker's keys would die otherwise ✓).
             if (auto d = dlg_weak.lock()) d->dismiss();
             promptForSessionTitle(sid, std::string());
           } else if (key == 'x') {
             std::string mdPath, jsonPath;
             exportSessionTo(sid, &mdPath, &jsonPath);
           } else if (key == 'd') {
             // THE TWO-PRESS CONFIRM (opencode parity ✓): the first press
             // arms the row ✓, the second deletes ✓ (no undo ✓).
             if (sid == agent.sessionName()) {
               appendLine("!error",
                          "refusing to delete the live session — switch away "
                          "first");
               return;
             }
             if (!rows->deleteArmed[row]) {
               rows->deleteArmed[row] = true;
               StyledText warn;
               warn.colored("press d again to delete " + sid,
                            theme.warning);
               rows->buttons[row]->set_label(warn);
               return;
             }
             if (deleteSessionBy(sid)) {
               // The row is gone ✓ — the picker closes ✓ (the list is
               // stale ✓).
               if (auto d = dlg_weak.lock()) d->dismiss();
             }
           }
         };
         auto sz = Terminal::getSize();
         dlg->fixed_height = std::min((int)all.size() + 4,
                                      std::max(5, sz.second - 4));
         dlg->fixed_width = std::min(64, std::max(20, sz.first - 4));
         dlg->height = dlg->fixed_height;
         dlg->width = dlg->fixed_width;
         dlg->add(list);
         dlg->list = list;  // select() dereferences dlg->list->scroll_offset
         dlg->armGhostEnter();  // drop the Enter that typed /sessions
         input->set_focus(false);
         dlg->on_close = [&requestInputFocus, &lastFocused, &reflectFocus]() {
           requestInputFocus(/*afterDialogClose=*/true);
           lastFocused = true;
           reflectFocus();
         };
         dlg->open();
         dlg->select(0);
       }},
      {"/theme", "", "/theme",
       [&](const std::string&) {
         // Live theme picker: applies Theme::set_theme immediately so the
         // whole surface repaints under the cursor. The in-memory cfg.theme
         // is updated so a later re-render (and the "(current)" marker)
         // reflects the live choice; it is NOT written back to config.json
         // (that stays a manual, committed-file edit — consistent with the
         // model/session picks).
         auto dlg = std::make_shared<PickerDialog>(&app);
         dlg->set_title(" pick a theme: Up/Down, Enter selects, Esc closes ");
         std::weak_ptr<PickerDialog> dlg_weak = dlg;
         auto list = std::make_shared<ScrollableVertical>();
         for (const std::string& name : nexus::themeNames()) {
           std::string label = name;
           if (name == cfg.theme) label += "  (current)";
           auto btn = std::make_shared<Button>(label);
           btn->fixed_height = 1;
           auto pick = [name, dlg_weak, &app, &cfg, &appendLine]() {
             Theme::set_theme(nexus::themeFromName(name));
             cfg.theme = name;
             appendLine("·cmd", "theme set to " + name);
             if (auto d = dlg_weak.lock()) d->dismiss();
           };
           btn->set_on_click(dlg->registerPick(pick));
           dlg->rows.push_back(btn);
           list->add(btn);
         }
         auto sz = Terminal::getSize();
         dlg->fixed_height = std::min((int)nexus::themeNames().size() + 4,
                                      std::max(5, sz.second - 4));
         dlg->fixed_width = std::min(48, std::max(20, sz.first - 4));
         dlg->height = dlg->fixed_height;
         dlg->width = dlg->fixed_width;
         dlg->add(list);
         dlg->list = list;  // select() dereferences dlg->list->scroll_offset
         dlg->armGhostEnter();  // drop the Enter that typed /theme
         input->set_focus(false);          // keep arrows/Enter off the input
         dlg->on_close = [&requestInputFocus, &lastFocused, &reflectFocus]() {
           requestInputFocus(/*afterDialogClose=*/true);
           lastFocused = true;
           reflectFocus();
         };
         dlg->open();
         dlg->select(0);  // after open() so list height is real
       }},
      {"/help", "", "/help",
       [&](const std::string&) {
         // Generated from the table above — never hand-maintained.
         std::string line;
         for (size_t i = 0; i < kSlashCommands.size(); ++i) {
           if (i) line += " | ";
           line += kSlashCommands[i].usage;
         }
         appendLine("·help", line);
         appendLine("·help",
                    "tools: shell read_file write_file edit_file glob grep "
                    "web_search todo think remember ask_user");
         // THE ADVERTISED KEYS: the PINNED line (src/tui/help_text.h ✓ —
         // the Ctrl+P palette's copy ✓). The slash output used to hand-write
         // its own key line ✓ — and it LIED (the 2026-12-01 finding: it
         // still claimed "Up/Dn/PgUp/PgDn scroll" and "Esc/Ctrl+G interrupt"
         // after the arrows moved to the input line and Ctrl+G became the
         // FIRST message ✓). ONE source of truth ✓ — the golden test
         // (tests/test_help_text.cpp ✓) pins the line ✓.
         appendLine("·help", nexus::tui::helpKeysLine());
       }},
      {"/quit", "/q", "/quit",
       [&](const std::string&) { app.quit(); }},
  };

  // Submission pipeline shared by Enter and Ctrl+S (kimi-code semantics):
  //   steer=false (Enter)  → new prompt; queued FIFO when a turn is running
  //   steer=true  (Ctrl+S) → while a turn runs, INJECT the text into the
  //                          current turn (model sees it after the current
  //                          tool batch); while idle it's a normal prompt.
  // Slash commands and ask_user answers are neither queued nor steered.
  auto submitInput = [&](bool steer) {
    // Dialogs (model picker) own Enter while open — registered keys fire
    // before dialog dispatch, so bail out here when one is on screen.
    for (auto &d : app.dialog_stack)
      if (d->is_open) return;
    // THE LANE'S COMPOSER IS READ-ONLY (the operator's 2026-11-22 ruling):
    // we cannot prompt a subagent directly. The notice paints IN THE LANE
    // (the view the operator is looking at — the scoped curTarget swap ✓)
    // and the text is neither submitted nor queued — the turn never starts.
    if (!focusedSession.empty()) {
      auto it = childLanes.find(focusedSession);
      if (it != childLanes.end()) {
        PaintTarget* savedTarget = curTarget;
        curTarget = &it->second.target;
        struct TargetRestore {
          PaintTarget** slot;
          PaintTarget* saved;
          ~TargetRestore() { *slot = saved; }
        } targetRestore{&curTarget, savedTarget};
        // CHROME, NOT TRANSCRIPT (appendChromeLine): the notice is live
        // UI state — it is never recorded, so a resumed lane does not
        // replay it as transcript content.
        appendChromeLine("·info",
                         "the child lane is read-only — Esc returns to the parent");
      }
      return;
    }
    std::string text = input->get_value();
    // THE PENDING RENAME (2026-11-14): the input line is the rename field
    // ✓ — the next Enter commits the title ✓ (and the input is cleared ✓
    // — the title is not a prompt ✓).
    if (!pendingRenameSession.empty()) {
      input->set_value("");
      commitPendingRename(text);
      return;
    }
    // THE PENDING CONFIG EDIT (the config-interface pass, Task 7): the
    // input line is the config field ✓ — the next Enter STAGES the value ✓
    // (a type error keeps the field armed ✓; Esc cancels ✓).
    if (pendingConfigEdit.active) {
      const nexus::ConfigBrowserRow row = pendingConfigEdit.row;
      std::string err;
      if (configStore.stage(row, text, err)) {
        input->set_value("");
        pendingConfigEdit.active = false;
        input->placeholder = " Message the agent…";
        appendLine("·cmd",
                   "staged " + row.pathText + " = " +
                       (row.secret ? "<masked>" : text) +
                       " — /config save writes it");
        // The reopen is DEFERRED ✓: this commit runs inside the Enter
        // dispatch — opening the browser synchronously would leave the
        // SAME Enter in flight to re-dispatch onto it (the ghost class).
        // The post runs on the next iteration, once the keypress is done ✓.
        if (pendingConfigEdit.reopenBrowser)
          app.post([&openConfigBrowser]() { openConfigBrowser(); });
      } else {
        appendLine("!error", err + " — fix it and press Enter (Esc cancels)");
      }
      return;
    }
    // Empty input + Ctrl+S + a non-empty queue = "steer the queued text in"
    // (kimi-code folds editor-draft INTO the queued window for Ctrl+S).
    if (text.empty()) {
      if (steer && busyNow.load() && !queuedPrompts.empty()) {
        std::string merged;
        for (const auto& q : queuedPrompts) {
          if (!merged.empty()) merged += "\n";
          merged += q;
        }
        queuedPrompts.clear();
        agent.steer(merged);
        appendLine("·info", "steering the queued prompt(s) into the turn…");
      }
      return;
    }
    input->set_value("");

    // Pending ask_user question — the input is the ANSWER, not a new prompt.
    // EXCEPT for /quit (/q): the operator must always be able to leave
    // mid-question (the old routing made /quit answer the question and stay).
    if (pendingAsk.load() && text != "/quit" && text != "/q") {
      pendingAsk.store(false);
      appendLine("you", text);
      // THE PROMPT HISTORY (opencode's ✓ — the 2026-11-22 bundle, Task 6
      // ✓): the answer is a PROMPT the operator submitted ✓ — it gets a
      // you-row ✓, so it gets a history entry ✓ (the history and the
      // transcript's you-rows are ONE set ✓).
      promptHistory.append(text);
      agent.answerAsk(text);
      return;
    }
    if (pendingAsk.load()) {
      // Falling through with /quit: resolve the pending ask empty so the
      // worker unwinds, then let command dispatch below do its thing.
      pendingAsk.store(false);
      agent.answerAsk("");
    }

    // Slash commands dispatch through the table above. A line matches a
    // command when it equals a name/alias, or begins with "<name> " (the
    // rest of the line is passed to the handler as its argument).
    for (const auto& cmd : kSlashCommands) {
      for (const std::string* nm : {&cmd.name, &cmd.alias}) {
        if (nm->empty()) continue;
        if (text == *nm) {
          cmd.run("");
          return;
        }
        if (text.rfind(*nm + " ", 0) == 0) {
          cmd.run(text.substr(nm->size() + 1));
          return;
        }
      }
    }

    // Any leading-"/" that reached here matched no command above — reject
    // it rather than silently sending a typo'd slash command to the model.
    if (text[0] == '/') {
      appendLine("·error", "unknown command: " + text + " (try /help)");
      return;
    }

    const bool busy = busyNow.load();
    // The steer block (you-row + marker + their segment gaps) paints as
    // ONE unit below, so the common-path you-row is skipped for the
    // steer-into-busy case only.
    if (!(steer && busy)) {
      appendLine("you", text);
      // THE PROMPT HISTORY (opencode's ✓ — the 2026-11-22 bundle, Task 6
      // ✓): every SUBMITTED prompt is an entry ✓ (the recall walks the
      // same set the transcript's you-rows show ✓).
      promptHistory.append(text);
    }
    rearmFollow();  // a submitted prompt = "take me to the new turn"
    traceScroll("submit: follow re-armed (explicit gesture)");
    if (steer) {
      // Ctrl+S — kimi-code steer: while a turn runs, MOVE the queued
      // prompts + this line into the live turn (model sees them at the
      // next step boundary); idle, it's a plain prompt.
      if (busy) {
        // PENDING-STEER PIN (operator ruling 2026-10-23: NOTHING paints
        // beneath an active steer turn). The steer block — lead gap,
        // you-row, gap, marker — paints and PINS AS ONE UNIT: the paint
        // projection hoists the whole block to the tail in creation
        // order, so the segment gaps travel WITH it (a marker pinned
        // alone stranded its gap in registry order and painted glued to
        // the row above — the "missing space between tool row and
        // steer turn" report, 2026-10-24). The block boundary lives at
        // DELIVERY: the engine's "steered into the turn" echo parks the
        // pre-steer block and reconciles the pinned block to the
        // registry end; post-delivery reasoning opens BELOW.
        std::string merged;
        for (const auto& q : queuedPrompts) {
          if (!merged.empty()) merged += "\n";
          merged += q;
        }
        queuedPrompts.clear();
        if (!merged.empty()) merged += "\n";
        merged += text;
        agent.steer(merged);
        traceScroll("steer: block pinned at the tail");
        const int blockFirst = curTarget->parts.parts();
        appendLine("you", text);
        promptHistory.append(text);  // the steered prompt is an entry ✓
        appendLine("·info", "steering the current turn…");
        for (int id = blockFirst; id < curTarget->parts.parts(); ++id)
          curTarget->parts.pinAsPendingSteer(id);
      } else if (!agent.submit(text)) {
        appendLine("!error", "agent is shutting down");
      }
    } else if (busy) {
      // Enter while busy: park the line in the UI-side queue (FIFO). Turn
      // end dispatches it; Ctrl+S pre-emptively folds it into the turn.
      queuedPrompts.push_back(text);
      appendLine("·info", "queued (" +
                              std::to_string(queuedPrompts.size()) +
                              ") — Ctrl+S steers it into this turn");
    } else {
      if (!agent.submit(text)) appendLine("!error", "agent is shutting down");
    }
  };
  auto onEnter = [&]() {
    // An open picker owns Enter (pick the selected row). The app NEVER
    // re-registers keys — the picker routes through this pre-existing
    // handler (the collision-erase class: re-registering + unregistering
    // on close permanently killed the submit handler).
    if (g_activePicker && g_activePicker->is_open) {
      g_activePicker->routeEnter();
      return;
    }
    submitInput(false);
  };
  app.register_key(13, onEnter, false, false, false, /*consume=*/false);
  app.register_key(10, onEnter, false, false, false, /*consume=*/false);
  // ESC is the interrupt (kbd-aware terminals send bare ESC; the cancel
  // lambda opts out below so an open dialog still receives the keypress).
  auto cancel = [&]() {
    // An open picker owns Esc (dismiss + return focus to the input).
    if (g_activePicker && g_activePicker->is_open) {
      g_activePicker->routeEscape();
      return;
    }
    // THE PENDING RENAME (2026-11-14): Esc CANCELS the rename ✓ (it does
    // NOT interrupt a turn ✓ — the input is a field ✓, not a prompt ✓).
    if (!pendingRenameSession.empty()) {
      pendingRenameSession.clear();
      input->set_value("");
      input->placeholder = " Message the agent…";
      appendLine("·info", "the rename was cancelled");
      return;
    }
    // THE PENDING CONFIG EDIT: Esc CANCELS the edit ✓ (it does NOT
    // interrupt a turn ✓ — the input is a field ✓, not a prompt ✓).
    if (pendingConfigEdit.active) {
      pendingConfigEdit.active = false;
      input->set_value("");
      input->placeholder = " Message the agent…";
      appendLine("·info", "the config edit was cancelled");
      // The reopen is DEFERRED ✓ (the ghost-Esc class): this cancel runs
      // inside the ESC dispatch — opening the browser synchronously would
      // let the SAME Esc re-dispatch onto it (on_event → is_escape →
      // dismiss), closing it the instant it opened (the live finding).
      // The post runs on the next iteration, once the keypress is done ✓.
      if (pendingConfigEdit.reopenBrowser)
        app.post([&openConfigBrowser]() { openConfigBrowser(); });
      return;
    }
    // When a dialog (like the model picker) is on screen, Esc belongs to it
    // (registered keys fire before dialog dispatch in nexustui and would
    // otherwise swallow the keypress AND interrupt the generation).
    for (auto &d : app.dialog_stack)
      if (d->is_open) return;
    // Esc in a child lane returns to the PARENT (the opencode contract:
    // in a child, esc → parent) — the turn interrupt keeps its own path.
    if (!focusedSession.empty()) {
      focusedSession.clear();
      applyFocus();
      return;
    }
    // Esc interrupts a RUNNING turn: park the live reasoning block FIRST
    // (it settles above whatever follows), then deliver any pinned steer
    // markers to the registry end. The park is NOT gated on
    // hasPendingSteerPins() — the delivery echo clears the pins BEFORE the
    // engine's drain echo arrives, so the pin gate goes false in exactly
    // the steer+Esc race window and the block would never park. With a
    // pending steer the engine drains it and re-arms (the turn stays
    // open); a second Esc (nothing pending) closes it.
    const bool hadSteerPins = curTarget->parts.hasPendingSteerPins();
    if (busyNow.load() && curTarget->live.thinkingPara) collapseThinking();
    if (hadSteerPins) {
      curTarget->remapParts(curTarget->parts.deliverPendingSteers());
      appendLine("·info", "steer draining — escape again cancels the turn");
    }
    agent.interrupt();
    appendLine("·cmd", "interrupting current generation...");
  };
  // consume=false so Esc still reaches an open dialog when cancel opts out.
  app.register_key(27, cancel, false, false, false, /*consume=*/false);
  // (Ctrl+G is opencode's `session.first` — it is registered below, with
  // the other VIEW keys ✓ — the interrupt is Esc alone ✓.)

  // Ctrl+S = steer: mid-turn it injects the text into the running turn;
  // idle it submits like Enter (so the binding never does nothing).
  auto sendNow = [&]() { submitInput(true); };
  app.register_key('s', sendNow, /*ctrl=*/true);

  // Focus-in (terminal ?1004 focus tracking): the soft keyboard's IME
  // unfocuses the terminal on every tap; focus-in is the wake signal.
  // Re-focus the prompt Input so typed text lands in the input line, not
  // nowhere. (The library re-arms the mouse DECSET family on this same
  // event and forwards it here with consume=false semantics.)
  app.register_key(1090, [&]() { requestInputFocus(); }, false, false,
                   false, /*consume=*/false);

  // Scroll keys: page-up / page-down scroll the transcript viewport *without*
  // yanking the tail back (scrollTail is a no-op when followTail is false
  // and scrollTail is always called by the append path). kimi-cli uses
  // Ctrl+e / Ctrl+y / arrows — PageUp/PageDown (1001/1002) are their own
  // emitted keys in nexustui.
  auto scrollBy = [&](int delta) {
    // An open picker owns the arrows (row navigation).
    if (g_activePicker && g_activePicker->is_open) {
      if (delta < 0) g_activePicker->routeUp();
      else g_activePicker->routeDown();
      return;
    }
    if (delta == 0) return;
    // The ACTIVE lane's follow breaks (each lane follows its own tail).
    if (focusedSession.empty()) {
      followTail = false;
    } else {
      auto it = childLanes.find(focusedSession);
      if (it != childLanes.end()) it->second.follow = false;
    }
    // THE CLAMP IS THE PIN TARGET (the pure arithmetic ✓): the old clamp
    // (`content_height - height`) stopped ONE row short of the pin — the
    // user scrolled to the bottom and the viewport snapped back a row.
    transcript->activeOffset() = nexus::clampOffset(
        transcript->activeOffset() + delta, transcript->content_height,
        transcript->height);
  };
  /// THE ARROW NAVIGATION (the 2026-11-22 opencode bundle — the plain
  /// arrows are the SESSION keys ✓ — src/tui/lane_keys.h ✓ is the map ✓):
  ///   ↑   = the PARENT (the main transcript) ✓ — opencode's
  ///         `session.parent` ✓;
  ///   ←/→ = the SIBLING lanes ✓ — opencode's DECLARED
  ///         `session.child.previous` / `session.child.next` ✓ (dead
  ///         upstream ✓ — the declared intent ✓);
  ///   ↓   = the subagent picker ✓ — opencode's `session.child.first` ✓.
  ///
  /// The arrows NAVIGATE only while a CHILD lane is focused ✓ — in the
  /// main they are the input's caret and the prompt history ✓.
  /// Esc returns to the parent ✓ (the `cancel` handler above ✓).
  ///
  /// The sibling walk (the lanes in the nav order ✓ — the live first, the
  /// settled after ✓) lives with the focus helpers ✓ (cycleSibling ✓ —
  /// the pure arithmetic in src/tui/lane_nav.h ✓).

  // THE DOWN ARROW OPENS THE SUBAGENT PICKER (opencode parity,
  // 2026-11-14 — the operator's ruling): opencode's `session.child.first`
  // (↓) opens the composer on the SUBAGENTS tab ✓ — a PICKER ✓, not a
  // direct lane focus ✓ — and there is NO ctrl+x leader upstream ✓
  // (the leader is gone ✓).
  auto openSubagentPicker = [&]() {
    if (childLanes.empty()) return;
    const auto order = navOrder();
    if (order.empty()) return;
    auto dlg = std::make_shared<PickerDialog>(&app);
    dlg->set_title(" subagents — Enter focuses, Esc closes ");
    auto list = std::make_shared<ScrollableVertical>();
    for (const auto& sid : order) {
      auto it = childLanes.find(sid);
      const std::string desc =
          (it != childLanes.end() && !it->second.description.empty())
              ? it->second.description
              : sid;
      auto btn = std::make_shared<Button>(desc);
      btn->fixed_height = 1;
      auto pick = [sid, &applyFocus, &focusedSession,
                   dlg_weak = std::weak_ptr<PickerDialog>(dlg)]() {
        focusedSession = sid;
        applyFocus();
        if (auto d = dlg_weak.lock()) d->dismiss();
      };
      btn->set_on_click(dlg->registerPick(pick));
      dlg->rows.push_back(btn);
      list->add(btn);
    }
    auto sz = Terminal::getSize();
    dlg->fixed_height = std::min((int)order.size() + 4,
                                  std::max(5, sz.second - 4));
    dlg->fixed_width = std::min(64, std::max(20, sz.first - 4));
    dlg->height = dlg->fixed_height;
    dlg->width = dlg->fixed_width;
    dlg->add(list);
    dlg->list = list;
    // NO GHOST ENTER IS ARMED HERE ✓ (the 2026-12-02 fix ✓): the picker is
    // opened by the DOWN ARROW ✓ — no Enter is in flight ✓ — so the
    // operator's FIRST deliberate Enter must NOT be swallowed ✓ (the old
    // swallow_next_enter flag dropped it ✓, and the pick then rode the
    // focused row's own activate path by accident ✓).
    input->set_focus(false);
    dlg->on_close = [&requestInputFocus, &lastFocused, &reflectFocus]() {
      requestInputFocus(/*afterDialogClose=*/true);
      lastFocused = true;
      reflectFocus();
    };
    dlg->open();
    dlg->select(0);
  };

  // THE VIEW ACTIONS (the lane view's key map — src/tui/lane_keys.h ✓).
  // The map is DATA ✓ (unit-pinned ✓); this is the DISPATCHER ✓. The
  // FOCUSED VIEW is the main or the focused lane ✓ — each carries its own
  // follow flag ✓ and its own scroll offset ✓ (the transcript routes the
  // offset through activeOffset() ✓).
  auto applyViewAction = [&](nexus::ViewAction action) {
    switch (action) {
      case nexus::ViewAction::None:
        break;
      case nexus::ViewAction::LineUp:
        // ONE line (opencode's session.line.up ✓).
        scrollBy(-1);
        break;
      case nexus::ViewAction::LineDown:
        scrollBy(+1);
        break;
      case nexus::ViewAction::HalfPageUp:
        // HALF a page (opencode's session.half.page.up ✓).
        scrollBy(-std::max(1, transcript->height / 2));
        break;
      case nexus::ViewAction::HalfPageDown:
        scrollBy(+std::max(1, transcript->height / 2));
        break;
      case nexus::ViewAction::PageUp:
        scrollBy(-transcript->height);
        break;
      case nexus::ViewAction::PageDown:
        scrollBy(+transcript->height);
        break;
      case nexus::ViewAction::JumpTop: {
        // The focused view's top + break ITS follow.
        if (focusedSession.empty()) {
          followTail = false;
        } else {
          auto it = childLanes.find(focusedSession);
          if (it != childLanes.end()) it->second.follow = false;
        }
        transcript->activeOffset() = 0;
        break;
      }
      case nexus::ViewAction::JumpBottom:
        // The focused view's tail + re-arm ITS follow.
        traceScroll("end-key: follow re-armed (explicit gesture)");
        if (focusedSession.empty()) {
          rearmFollow();
        } else {
          auto it = childLanes.find(focusedSession);
          if (it != childLanes.end()) it->second.follow = true;
        }
        scrollTail();
        break;
    }
  };
  /// Is a child lane focused? (the map's lane-focused column ✓).
  auto laneFocused = [&]() { return !focusedSession.empty(); };

  // THE PLAIN PAGE/HOME/END KEYS STILL SCROLL THE FOCUSED VIEW ✓ (the
  // behavior is unchanged ✓ — they route through the same dispatcher ✓).
  app.register_key(1001, [&] {
    applyViewAction(nexus::mapViewKey(1001, false, false));
  }, /*ctrl=*/false);
  app.register_key(1002, [&] {
    applyViewAction(nexus::mapViewKey(1002, false, false));
  }, /*ctrl=*/false);
  app.register_key(1003, [&] {
    applyViewAction(nexus::mapViewKey(1003, false, false));
  }, /*ctrl=*/false);
  app.register_key(1004, [&] {
    applyViewAction(nexus::mapViewKey(1004, false, false));
  }, /*ctrl=*/false);

  // OPENCODE'S SCROLL FAMILY (the 2026-11-22 bundle, Task 6 ✓ — the
  // operator's ruling: "WE SAID OPENCODE KEYS NOT ALT+KEYS" ✓): the
  // ctrl+alt line/half-page/page keys ✓ + the last/first message ✓.
  // THE MAP IS DATA ✓ (src/tui/lane_keys.h ✓ — unit-pinned ✓) — the
  // app only wires the keys ✓.
  auto registerCtrlAltViewKey = [&](int code) {
    app.register_key(code, [&, code]() {
      applyViewAction(nexus::mapViewKey(code, true, true));
    }, /*ctrl=*/true, /*alt=*/true);
  };
  registerCtrlAltViewKey('y');  // a line up
  registerCtrlAltViewKey('e');  // a line down
  registerCtrlAltViewKey('u');  // a half page up
  registerCtrlAltViewKey('d');  // a half page down
  registerCtrlAltViewKey('b');  // a page up
  registerCtrlAltViewKey('f');  // a page down
  registerCtrlAltViewKey('g');  // the LAST message
  // alt+home: the FIRST message ✓ (opencode's session.first ✓).
  app.register_key(1003, [&] {
    applyViewAction(nexus::mapViewKey(1003, false, true));
  }, /*ctrl=*/false, /*alt=*/true);
  // CTRL+G IS opencode's `session.first` (the 2026-11-22 bundle, Task 6 ✓
  // — the operator's ruling ✓): the focused view's FIRST message ✓. The
  // INTERRUPT is Esc alone ✓ (the ctrl+g interrupt is GONE ✓).
  app.register_key('g', [&] {
    // A modal dialog owns the screen ✓ (the same guard as Esc ✓).
    for (auto &d : app.dialog_stack)
      if (d->is_open) return;
    applyViewAction(nexus::mapViewKey('g', true, false));
  }, /*ctrl=*/true);

  // THE PLAIN ARROWS ARE THE SESSION KEYS (opencode's ✓ — the 2026-11-22
  // bundle, Task 6 ✓): ONE owner, ONE move ✓ — the app registers them
  // with consume=true ✓ and drives the whole decision itself ✓ (the map
  // is DATA ✓ — src/tui/lane_keys.h ✓ — unit-pinned ✓).
  //
  // THE FOUR CONTEXTS (the design's D6 ✓):
  //   1. an open PICKER owns them ✓ (the modal's selection ✓);
  //   2. a focused LANE owns them ✓ (the session keys ✓ — the lane's
  //      composer is read-only ✓);
  //   3. the MAIN + a live input: the input's CARET ✓ (the vertical
  //      movement ✓ — the fork's API ✓) and, when the caret cannot
  //      move, the PROMPT HISTORY ✓ (the recall ✓);
  //   4. the MAIN + an input that cannot act: the PROMPT HISTORY ✓.
  auto applyPlainArrow = [&](int key) {
    const bool pickerOpen = g_activePicker && g_activePicker->is_open;
    const bool lane = laneFocused();
    // THE INPUT CAN ACT (editable ✓ — NOT the lane's read-only composer
    // ✓ — and focused ✓).
    const bool inputCanAct =
        !lane && input->has_focus() && !input->read_only;
    const nexus::PlainArrowAction action =
        nexus::mapPlainArrow(key, pickerOpen, lane, inputCanAct);
    switch (action) {
      case nexus::PlainArrowAction::None:
        break;
      case nexus::PlainArrowAction::PickerUp:
        if (g_activePicker) g_activePicker->routeUp();
        break;
      case nexus::PlainArrowAction::PickerDown:
        if (g_activePicker) g_activePicker->routeDown();
        break;
      case nexus::PlainArrowAction::InputCaret: {
        // THE CARET FIRST (opencode's prompt.history.previous/next ✓):
        // the caret moves between the wrapped rows ✓; when it cannot ✓
        // (the top/bottom row ✓), the HISTORY takes the key ✓.
        const bool moved = (key == 1065) ? input->move_cursor_up()
                                         : input->move_cursor_down();
        if (moved) break;
        const int dir = (key == 1065) ? -1 : +1;
        // THE HISTORY (the fallback ✓): the recall is protected by the
        // guard ✓ — a pending draft is never overwritten ✓.
        if (auto recalled = promptHistory.move(dir, input->get_value())) {
          input->set_value(*recalled);
          break;
        }
        // THE SESSION KEY (the last resort ✓ — the design's D6 ✓: "a
        // history action tries the history, and a REFUSAL falls through
        // to mapSessionArrow" ✓): the down arrow opens the picker ✓
        // (opencode's session.child.first ✓); the up arrow has no session
        // action in the main ✓.
        if (nexus::mapSessionArrow(key, false) ==
            nexus::PlainArrowAction::TogglePicker)
          openSubagentPicker();
        break;
      }
      case nexus::PlainArrowAction::HistoryPrevious:
      case nexus::PlainArrowAction::HistoryNext: {
        const int dir = (action == nexus::PlainArrowAction::HistoryPrevious)
                            ? -1
                            : +1;
        if (auto recalled = promptHistory.move(dir, input->get_value())) {
          input->set_value(*recalled);
          break;
        }
        // THE REFUSAL FALLS THROUGH TO THE SESSION KEY ✓ (the design's
        // D6 ✓) — the down arrow opens the picker ✓.
        if (nexus::mapSessionArrow(key, false) ==
            nexus::PlainArrowAction::TogglePicker)
          openSubagentPicker();
        break;
      }
      case nexus::PlainArrowAction::ParentSession:
        // THE PARENT (opencode's session.parent ✓): leave the lane ✓.
        focusedSession.clear();
        applyFocus();
        break;
      case nexus::PlainArrowAction::TogglePicker:
        openSubagentPicker();
        break;
      case nexus::PlainArrowAction::PrevLane:
        cycleSibling(-1);
        break;
      case nexus::PlainArrowAction::NextLane:
        cycleSibling(+1);
        break;
    }
  };
  // ↑/↓: consume=true ✓ — the widget must NOT also act ✓ (one owner, one
  // move ✓).
  app.register_key(1065, [&] { applyPlainArrow(1065); }, /*ctrl=*/false,
                   /*alt=*/false, /*shift=*/false, /*consume=*/true);
  app.register_key(1066, [&] { applyPlainArrow(1066); }, /*ctrl=*/false,
                   /*alt=*/false, /*shift=*/false, /*consume=*/true);
  // ←/→: the MAIN's caret owns them ✓ (they are NOT registered in the
  // main ✓ — the map returns None there ✓) and a LANE's session keys own
  // them ✓ (the sibling walk ✓). consume=false ✓ — the event still falls
  // through to the input ✓ (the lane's composer is read-only ✓, so the
  // caret cannot move there ✓).
  app.register_key(1068, [&] { applyPlainArrow(1068); }, /*ctrl=*/false,
                   /*alt=*/false, /*shift=*/false, /*consume=*/false);
  app.register_key(1067, [&] { applyPlainArrow(1067); }, /*ctrl=*/false,
                   /*alt=*/false, /*shift=*/false, /*consume=*/false);

  // NO ctrl+x LEADER (opencode parity, 2026-11-14): there is no leader key
  // upstream ✓ (`config/keybind.ts:138-141` ✓).
  //
  // THE ARROWS ARE THE SESSION KEYS (the operator's 2026-11-22 ruling ✓ —
  // this comment used to claim the opposite ✓): the PLAIN arrows are the
  // session keys ✓ (the prompt history ✓, the picker ✓, the parent ✓, the
  // siblings ✓ — opencode's ✓), and the ALT arrow family is GONE ✓. The
  // picker's ↑/↓ still move its selection ✓ (the app's registration routes
  // them ✓ — one press, one move ✓).
  // Ctrl+D: interrupt the FOCUSED child (the picker's kill). The request
  // rides the control channel to the worker (the registry lives there).
  app.register_key('d', [&] {
    if (focusedSession.empty()) return;
    auto it = childLanes.find(focusedSession);
    if (it == childLanes.end() || it->second.settled) return;
    agent.cancelBackgroundChild(focusedSession);
    appendLine("·cmd", "interrupting subagent " + focusedSession + "…");
  }, /*ctrl=*/true);

  // Ctrl+P opens the command palette (/help) — the "ctrl+p commands" hint.
  auto openCommands = [&]() {
    appendChromeLine("·help", nexus::tui::helpCommandsLine());
    appendChromeLine("·help", nexus::tui::helpToolsLine());
    appendChromeLine("·help", nexus::tui::helpKeysLine());
  };
  app.register_key('p', openCommands, /*ctrl=*/true);

  // Intercept mouse wheel while over the transcript: PageUp/PageDown handles
  // pan-band scrolling; keeping the transcript off focus lets the input keep
  // typing focus (uncontaminated), and the wheel event should route there
  // directly. (Mouse wheel only goes to the focused widget — this also
  // resolves "can't scroll when typing" — we forward it to the transcript.)

  // Transcript pauses that follow tail when the scroll arrives via keys. The
  // tail is folled after each scroll via appendPara — scrolling away with
  // PgUp disables followTail until the user scrolls back to the bottom or
  // presses End.
  /// Boot chrome FIRST (live-only, never recorded — it must sit at the
  /// top of a resumed transcript exactly like a live session, the
  /// claude-code LogoHeader shape), THEN the plan-C boot replay appends
  /// the recorded history below it (clearFirst=false: the boot buffer is
  /// empty; a mid-run /sessions switch is the path that clears). A fresh
  /// boot (no session arg) skips replay entirely — a new session has no
  /// events and paints nothing.
  appendChromeLine("·info", "nexus-agent ready — " +
                                std::to_string(cfg.llama.providers.size()) +
                                " provider(s) configured.");
  if (!sessionArg.empty())
    replayTranscriptForSession(agent.sessionName(), /*clearFirst=*/false);
  // nexustui's App::run assigns initial focus BEFORE its first layout pass (all
  // widgets still measure 0x0), so collect_focusables finds nothing — the
  // input ends up unfocused and typing would do nothing. Focus it explicitly;
  // the focused flag persists through the loop. THROUGH THE FOCUS POLICY ✓
  // (the startup is the main view — no lane, no dialog ✓).
  requestInputFocus();
  reflectFocus();  // light the prompt/transcript frames violet on entry
  agent.start();  // worker consumes submit()'s queue; UI loop owns main thread

  app.run(root);

  agent.stop();
  Logger::log("nexus-agent exiting", Logger::INFO, "main");
  return 0;
}
