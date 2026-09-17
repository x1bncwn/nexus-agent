#include <atomic>
#include <chrono>
#include <cpptui.hpp>
#include <json/json.h>
#include <deque>
#include <filesystem>
#include <functional>
#include <tuple>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "agent.h"
#include "config.h"
#include "core/logger.hpp"
#include "tui/file_tree_sidebar.h"
#include "tui/theme.h"

using namespace cpptui;

// Bounded, keyboard-driven list picker. cpptui's plain Dialog never maps
// fixed_width/fixed_height onto width/height (MenuDialog does it manually in
// show()); and ScrollableVertical scrolls on arrows without moving focus.
// This dialog owns selection + scroll so Up/Down/Enter/Esc always work.
class PickerDialog : public Dialog {
 public:
  std::shared_ptr<ScrollableVertical> list;
  std::vector<std::shared_ptr<Button>> rows;
  std::vector<std::function<void()>> actions;
  std::function<void()> on_close;  // fired once when the picker closes
  int selected = 0;
  // When a picker is opened synchronously from inside the Enter-key handler
  // (e.g. /theme, /sessions), the SAME Enter keypress is still in flight and
  // will reach on_event() after open() returns. cpptui dispatches registered
  // key callbacks with consume=false, so the event falls through to the
  // freshly-opened dialog and fires actions[0] before a single frame draws.
  // This flag swallows exactly one Enter to drop that ghost activation.
  bool swallow_next_enter = false;

  explicit PickerDialog(App *app) : Dialog(app, BorderStyle::Rounded) {}

  void dismiss() {
    // close() → App::close_dialog hides us; also run the one-shot hook.
    close();
    if (on_close) {
      auto f = std::move(on_close);
      on_close = nullptr;
      f();
    }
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
      // Drop the ghost Enter that opened us synchronously (see flag docs).
      if (e.is_enter() && swallow_next_enter) {
        swallow_next_enter = false;
        return true;
      }
      if (e.is_escape()) { dismiss(); return true; }
      if (e.is_nav_up()) { select(selected - 1); return true; }
      if (e.is_nav_down()) { select(selected + 1); return true; }
      if (e.is_enter() && selected < (int)actions.size()) {
        actions[selected]();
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

// Width-fitted paragraph height — Paragraph has no auto-height, and
// ScrollableVertical flex-distributes container height across unfixed
// children, so every transcript line MUST have its wrapped height pinned or
// the transcript collapses weirdly (few long flex rows / clipped text).
void fitParagraph(std::shared_ptr<Paragraph> p, int width) {
  if (!p) return;
  int w = width > 4 ? width : 100;
  // Measure with the SAME wrapping settings the renderer will use, and read
  // preserve_whitespace off the paragraph itself so height stays in sync with
  // how it's painted (a hardcoded false here would under-estimate height for
  // indented code and clip it).
  auto lines = Paragraph::wrap_text_static(p->text, w, 0, 0,
                                           p->preserve_whitespace);
  p->fixed_height = std::max(1, (int)lines.size());
}

// Incremental, JSON-string-escape-aware extraction of the live user-facing
// reply from the accumulating envelope: {"messages":[{"message":"<HERE>" ...
// Returns "" while the prefix hasn't streamed in yet, and for tool-call-only
// envelopes ({"messages":[],...}) there is nothing to show either.
//
// Only ever emits the bytes of the FIRST message string — the envelope's
// JSON scaffolding ("}]", "],", "\"end\"" etc.) is structurally excluded by
// walking the escape state machine: the loop terminates the instant it sees
// the unescaped closing quote of the message string, before any trailing
// JSON tokens stream in.
std::string liveReplyText(const std::string& content) {
  static const std::string kPrefix = "{\"messages\":[{\"message\":\"";
  if (content.rfind(kPrefix, 0) != 0) return "";
  std::string out;
  out.reserve(content.size());
  bool esc = false;
  bool terminated = false;  // saw the unescaped closing quote of message
  for (std::size_t i = kPrefix.size(); i < content.size(); ++i) {
    char c = content[i];
    if (esc) {
      switch (c) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'u':
          // \uXXXX: copy as the ASCII char only when printable-ASCII; the
          // full text is rendered when the final envelope parses anyway.
          if (i + 4 < content.size()) {
            unsigned hv = 0;
            bool ok = true;
            for (int j = 1; j <= 4; ++j) {
              char h = content[i + j];
              hv <<= 4;
              if (h >= '0' && h <= '9') hv |= (unsigned)(h - '0');
              else if (h >= 'a' && h <= 'f') hv |= (unsigned)(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') hv |= (unsigned)(h - 'A' + 10);
              else ok = false;
            }
            if (ok) { out += (hv < 0x80 ? (char)hv : '?'); i += 4; }
          }
          break;
        default: out += c; break;  // \" \\ \/ etc.
      }
      esc = false;
    } else if (c == '\\') {
      esc = true;
    } else if (c == '"') {
      // Unescaped quote: closes the message string. Never emit anything past
      // this point, so a trailing "}]" or "]}" tail cannot leak into the
      // visible reply even on a malformed/truncated streaming chunk.
      terminated = true;
      break;
    } else {
      out += c;
    }
  }
  return terminated ? out : "";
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
  void render(Buffer& b) override {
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

}  // namespace

// nexus-agent entry point: load config, start the Agent core, run the TUI.
// All widget mutation happens on the main thread; agent events arrive via
// App::post from the worker thread (cpptui guarantees thread-safe post).
// The look comes from nexus::themeFromName(cfg.theme) (src/tui/theme.h) —
// data, not a hardcoded block — and can be switched live with `/theme`.
int main(int argc, char** argv) {
  Logger::log("nexus-agent starting", Logger::INFO, "main");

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
    }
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
        sessionArg = sessions.front().first;
      }
    }
  }

  Theme::set_theme(nexus::themeFromName(cfg.theme));
  App app;

  // --- agent core (constructed before the TUI so the status bar can read it) --
  agent::Agent agent(cfg);
  if (!sessionArg.empty()) {
    agent.startWithSession(sessionArg);  // --session / --resume resolved above
  }

  auto root = std::make_shared<Vertical>();

  // === main row: file tree sidebar | conversation ==========================
  // Horizontal (not SplitPane) so the sidebar participates in flex
  // distribution and can auto-hide when the terminal is narrow (soft-keyboard
  // / phone screens) — distribute_flex skips invisible children.
  auto main_row = std::make_shared<Horizontal>();

  auto file_tree =
      std::make_shared<nexus::FileTreeSidebar>(&app, std::filesystem::current_path());
  // Borderless (claude-style): a flat pane, no frame, no title. The sidebar
  // is separated from the transcript by the panel_bg tint + a screen-space
  // background difference, not a hairline. `Vertical` gives the file_tree its
  // own column without the Border's 1-cell inset.
  auto files_box = std::make_shared<Vertical>();
  files_box->fixed_width = 28;
  files_box->set_responsive(false, true, true);  // hide below 80 cols
  files_box->add(file_tree);
  main_row->add(files_box);

  // === main column: transcript + prompt =====================================
  auto main_area = std::make_shared<Vertical>();

  // Transcript: scrolling list of fitted, styled message paragraphs, framed.
  auto transcript = std::make_shared<ScrollableVertical>();
  transcript->tab_stop = false;  // passive scroll area; don't enter Tab cycle
  // Borderless transcript: no frame/title; the panel_bg tint separates it from
  // the sidebar and prompt (claude-code's flat surface look).
  auto convo_box = std::make_shared<Vertical>();
  convo_box->add(transcript);
  main_area->add(convo_box);

  auto& theme = Theme::current();

  auto fitPara = [&transcript](std::shared_ptr<Paragraph> p, int w = -1) {
    fitParagraph(p, w > 0 ? w : transcript->width);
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
                           int gutterWidth, const StyledText& bodyText) {
    auto g = std::make_shared<Label>(StyledText(glyph));
    g->fg_color = glyphColor;
    g->fixed_width = gutterWidth;
    g->fixed_height = 1;
    g->focusable = false;  // chrome only; rows must not enter the Tab cycle
    g->tab_stop = false;
    g->selectable = false;
    auto p = std::make_shared<Paragraph>(bodyText);
    p->tab_stop = false;  // matches appendPara: content stays mouse-selectable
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
  bool followTail = true;
  auto scrollTail = [&]() {
    if (!followTail) return;
    int maxScroll =
        std::max(0, transcript->content_height - transcript->height);
    transcript->scroll_offset = maxScroll;
  };
  // Add a fixed-height styled paragraph + follow tail. Returns it (live rows).
  auto appendPara = [&](const StyledText& st) -> std::shared_ptr<Paragraph> {
    auto p = std::make_shared<Paragraph>(st);
    p->tab_stop = false;
    fitPara(p);
    transcript->add(p);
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
  auto addGutterRow = [&](const std::string& glyph, Color glyphColor,
                          const StyledText& bodyText) {
    // Gutter width in CELLS (glyph strings are UTF-8: bytes != cells).
    int gw = 0;
    for (const auto& ci : prepare_text_for_render(glyph))
      gw += std::max(1, ci.display_width);
    auto gr = makeGutterRow(glyph, glyphColor, gw > 0 ? gw : 2, bodyText);
    int rowW = transcript->width > 0
                   ? transcript->width - gr.gutter->fixed_width
                   : transcript->width;
    fitPara(gr.body, rowW);
    gr.row->fixed_height = gr.body->fixed_height;
    transcript->add(gr.row);
    scrollTail();
    return gr;
  };
  // Agent prose row: white dot + body text.
  auto addAgentRow = [&](const std::string& text) {
    return addGutterRow("● ", theme.foreground,
                        StyledText().colored(text, theme.foreground));
  };

  // Styled transcript line (claudex roles, no "role: " labels):
  //   "you"    — grey background band, bare text (claudex user row)
  //   "agent"  — plain body via the ● gutter row
  //   "!error" — red "✗ " gutter row
  //   "·info"  — dim "✻ " gutter system-note row
  //   "·cmd"   — amber "[cmd] " (operator-visible command feedback)
  //   "·help"  — dim operator dump
  auto appendLine = [&](const std::string& who, const std::string& text) {
    if (who == "·info")
      return addGutterRow("✻  ", theme.secondary,
                          StyledText().colored(text, theme.secondary)).body;
    if (who == "!error")
      return addGutterRow("✗ ", theme.error,
                          StyledText().colored(text, theme.error)).body;
    StyledText st;
    if (who == "you") {
      // Operator rows: violet prompt glyph + padding so the band isn't
      // jammed against column 0 (opencode's ┃, cleaner). The ❯ mirrors the
      // input line's gutter — "this is what you typed".
      st.colored_bold("❯  ", theme.primary)
          .colored(text, theme.foreground);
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
    }
    return p;
  };


  // Prompt row inside a rounded frame: NO glyph (the ❯ was East-Asian-width
  // ambiguous — cpptui measured "❯ " as 2 cells but painted it wide, which
  // collided with the Input's first cells and read as "text writing behind
  // the cursor"). The frame + a one-cell pad is the structure instead.
  //
  // The pad keeps typed text one cell off the frame edge; the placeholder
  // keeps its own LEADING SPACE for the same reason — cpptui paints the
  // solid cursor block at the Input's x+0 when empty, and the pad does NOT
  // shield that cell (the leading space does).
  auto gutter = std::make_shared<Label>(StyledText(" "));
  gutter->selectable = false;  // non-interactive chrome
  gutter->focusable = false;   // MUST NOT grab focus: cpptui's collect_focusables
                               // visits widgets in tree order, so a focusable
                               // pad (added before the Input) would become
                               // focusables[0] and steal initial focus from the
                               // input line every render → idle repaint churn.
  gutter->fixed_width = 1;     // one padding cell inside the frame
  auto input = std::make_shared<Input>();
  input->placeholder = " Message the agent…";
  input->cursor_color = theme.foreground;  // white cursor, not the orange accent
  auto prompt_box = std::make_shared<Horizontal>();
  prompt_box->fixed_height = 1;  // just the input row
  prompt_box->add(gutter);
  prompt_box->add(input);
  // Framed prompt: a rounded one-row border gives the input line structure
  // (the fully-borderless look read as unanchored against the left edge).
  // Focus tints the frame via reflectFocus below.
  auto prompt_border = std::make_shared<Border>(BorderStyle::Rounded);
  prompt_border->add(prompt_box);
  prompt_border->fixed_height = 3;
  main_area->add(prompt_border);

  // Focus affordance: the prompt frame lights up when the input is focused.
  auto reflectFocus = [&]() {
    prompt_border->set_color(input->has_focus()
                                 ? Theme::current().border_focus
                                 : Theme::current().border);
  };
  bool lastFocused = true;  // cache so we only repaint on a real transition

  main_row->add(main_area);
  root->add(main_row);

  // === status bar: spinner · model · <gap> · tokens · hint =================
  // Layout: left cluster (spinner, model+effort) hugs the left edge; a
  // flexible filler section fills the middle (PinnedStatusBar subclass —
  // width self-syncs at render time, no library patch); the right cluster
  // (token meter, ctrl+p hint) pins to the right edge, with the filler's
  // own "│" separators framing the gap.
  auto status = std::make_shared<PinnedStatusBar>();
  // Bare pipe separator: spacing is baked into each section's content so the
  // spinner cell is symmetric instead of inheriting a leading space.
  status->separator = "│";
  status->add_section({}, 3, Alignment::Center);  // [0] spinner, " ● "
  status->add_section({}, 0, Alignment::Left);    // [1] model · effort
  status->add_section({}, 0, Alignment::Left);    // [2] FLEX FILLER (pinned)
  status->fillIdx = 2;
  status->add_section({}, 0, Alignment::Center);  // [3] context gauge (right)
  status->add_section({}, 0, Alignment::Right);   // [4] hint (right edge)
  const char* kBrailleFrames[] = {"⠋", "⠙", "⠹", "⠸", "⠼",
                                  "⠴", "⠦", "⠧", "⠇", "⠏"};
  const int kBrailleN = 10;
  int spinPos = 0;
  std::atomic<bool> busyNow{false};   // tracking busy for the flush timer
  std::atomic<bool> pendingAsk{false}; // set when a question is pending user
                                       // input (from AgentEvent::AskQuestion)

  // Render the spinner + counters. Called on state changes (BusyChanged) and
  // from the flush timer (every ~80ms while busy) to advance the spinner.
  // `tickSpinner=true` advances the braille frame; we tick only when the flush
  // timer is refreshing mid-turn, not when BusyChanged transitions the state.
    auto setStatus = [&status, &cfg, &spinPos, &kBrailleFrames, &busyNow,
                    &agent](bool busy, bool tickSpinner) {
    auto& th = Theme::current();
    busyNow.store(busy);
    std::string icon = busy ? kBrailleFrames[spinPos % kBrailleN]
                            : "●";  // filled circle when idle
    // Busy spinner is the one place motion + the signature violet accent
    // meet; idle settles to a calm green dot.
    status->sections[0].styled_content =
        StyledText().colored_bold(icon, busy ? th.primary : th.success);
    if (busy && tickSpinner) spinPos++;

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

    // Reasoning effort label (free-form passthrough; show only when set).
    std::string effort = cfg.llama.providers.empty()
                             ? std::string()
                             : cfg.llama.providers[0].reasoningEffort;

    std::string title = modelName;
    if (!effort.empty()) title += " · " + effort;
    // Model identity reads in bold foreground — the brightest non-accent
    // element in the bar so the name stands out against the dim grind of
    // counters and hints.
    status->sections[1].styled_content =
        StyledText().colored_bold(" " + title + " ", th.foreground);

    // Context gauge = TOTAL prompt tokens of the most recent request / model
    // context window (prompt_tokens = uncached + cache-read). The total is the
    // real window occupancy: grows monotonically within a turn, DROPS on
    // compaction. Compact form only: "44.5K/1M 22%" — in/out breakdown lives
    // in logs, not chrome. Window unresolved (0) shows "?" instead of a fake %.
    auto u = agent.usageTotals();
    // Compact token counter: one decimal, no trailing ".0", no fp garbage
    // (21.500000K → 21.5K). Rounds to nearest 0.1K. 1M+ → "1.5M".
    auto pretty = [](long long n) {
      if (n >= 1000000) {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%.1fM", n / 1000000.0);
        std::string s = buf;
        auto dot = s.find('.');
        if (s.substr(dot) == ".0M") s = s.substr(0, dot) + "M";
        return s;
      }
      if (n < 1000) return std::to_string(n);
      double k = n / 1000.0;
      char buf[24];
      std::snprintf(buf, sizeof(buf), "%.1fK", k);
      std::string s = buf;
      auto dot = s.find('.');
      if (s.substr(dot) == ".0K") s = s.substr(0, dot) + "K";
      return s;
    };
    const long long used = u.lastInputTokens + u.lastCacheReadTokens;
    long long maxTok = agent.maxContextTokens();
    int pct = maxTok > 0 ? (int)(used * 100 / maxTok) : 0;
    if (pct > 99) pct = 99;
    char ctx[96];
    if (maxTok > 0)
      std::snprintf(ctx, sizeof(ctx), " %s/%s %d%% ", pretty(used).c_str(),
                    pretty(maxTok).c_str(), pct);
    else
      std::snprintf(ctx, sizeof(ctx), " %s/? ", pretty(used).c_str());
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
    status->sections[3].styled_content = StyledText().colored(ctx, gauge);

    // [4] hint: one binding only. Trailing space pads it off the right edge.
    status->sections[4].styled_content =
        dimStyled(" ctrl+p commands ");
    // (The [2] filler width self-syncs at render time — PinnedStatusBar.)
  };
  status->tab_stop = false;
  root->add(status);
  setStatus(false, /*tickSpinner=*/false);

  // Selecting a file in the tree stages its path into the input line so the
  // next prompt can reference it (the agent still resolves content via tools).
  file_tree->setOnFileSelected([&input, &appendLine, &app](
                                   const std::filesystem::path& p) {
    std::string path = p.generic_string();
    input->set_value(path);
    appendLine("·info", "open " + path);
    app.update();
  });

  // === per-turn live widgets + stream buffers ================================
  TurnFeed feed;
  std::shared_ptr<Paragraph> thinkingPara;    // live "thinking" header para
  std::shared_ptr<Paragraph> liveReplyPara;   // live reply body (text only)
  std::shared_ptr<Horizontal> liveReplyRow;   // its "● " gutter row container
  std::chrono::steady_clock::time_point turnStart;
  bool liveConsumed = false;  // final ReplyChunk overwrote the live block
  int seenWidth = 0;          // last refitted transcript width

  // Collapsible thinking blocks (claudex pattern): while the model thinks the
  // block is a live header only; on turn end it collapses to a one-line
  // "Thought for Xs · N tokens (Ctrl+T toggles)" summary with NO tail
  // preview. Ctrl+T swaps that to the full body (expanded state is italic —
  // the italic rendering is the only thing that marks the body as thought
  // output, since the header and body share the dim placeholder tint).
  bool showThinking = false;
  struct ThinkBlock {
    std::shared_ptr<Paragraph> para;
    std::string full;     // full reasoning text (for the expanded view)
    std::string summary;  // "Thought for Xs · N tokens" (timing preserved)
  };
  std::vector<ThinkBlock> collapsedThink;

  // Mid-turn Info/tool events are DEFERRED here instead of appended
  // immediately. Worker events race the 80ms flush timer: a tool row can
  // land before flushFeed has painted the thinking header, sitting ABOVE
  // "∴ Thinking…" in the final transcript — the "output is all over the
  // place" interleave bug. Whole events queue (type preserved); draining
  // happens (a) in flushFeed directly after the thinking block paints and
  // (b) at turn end before the timer stops — so transcript order is
  // deterministic: thinking header first, then tool/Info rows in arrival
  // order, every time.
  std::vector<agent::AgentEvent> pendingRows;

  // UI-side prompt queue (kimi-code queue semantics): Enter while a turn is
  // busy parks the text here — NOT on the worker mailbox, so Ctrl+S can
  // scoop it up into a steer. Turn-end (BusyChanged "0") dispatches the FIFO
  // head as a fresh prompt automatically. UI-thread only.
  std::deque<std::string> queuedPrompts;

  // Live tool rows this turn: ToolCallStart appends a "● name(args)" row
  // with a dim pending dot; ToolCallEnd recolors its dot (green/red) and
  // appends the indented result row. Sequential single-threaded tool loop,
  // so name+order matching is exact.
  struct ToolRowLive {
    std::shared_ptr<Label> dot;
    std::string name;
    bool resolved = false;
  };
  std::vector<ToolRowLive> liveToolRows;

  // ---- tool marquee + result formatting (claudex per-tool style) ---------
  // Args arrive as compact JSON; reduce to the ONE identifying field per
  // tool (shell → command line, read/write/edit → path, glob/grep →
  // pattern, …). Unknown tools / unparseable args (truncated write_file
  // blobs) fall back to a single-line capped dump.
  auto toolArgMarquee = [](const std::string& name,
                           const std::string& argsJson) {
    auto oneLine = [](std::string s, size_t cap) {
      for (auto& ch : s)
        if (ch == '\n') ch = ' ';
      return s.size() > cap ? s.substr(0, cap) + "…" : s;
    };
    Json::Value a;
    {
      Json::CharReaderBuilder rb;
      std::istringstream is(argsJson);
      std::string errs;
      if (!Json::parseFromStream(rb, is, &a, nullptr)) {
        return oneLine(argsJson, 100);
      }
    }
    if (name == "shell") {
      std::string cmd = a.get("bin", "").asString();
      if (a.isMember("args") && a["args"].isArray())
        for (const auto& av : a["args"]) cmd += " " + av.asString();
      return oneLine(cmd, 100);
    }
    if (name == "read_file" || name == "write_file" || name == "edit_file") {
      std::string s = a.get("path", "").asString();
      if (name == "write_file" && a.isMember("content"))
        s += " (" + std::to_string(a["content"].asString().size()) + " bytes)";
      if (name == "edit_file") {
        s += " (" + std::to_string(a.isMember("edits") &&
                                           a["edits"].isArray()
                                       ? a["edits"].size()
                                       : 1) +
             " edit(s))";
      }
      return s;
    }
    if (name == "glob" || name == "grep")
      return oneLine(a.get("pattern", "").asString(), 100);
    if (name == "web_search")
      return oneLine(a.get("query", "").asString(), 100);
    if (name == "remember")
      return oneLine(a.get("key", "").asString(), 60);
    if (name == "ask_user")
      return oneLine(a.get("question", "").asString(), 100);
    if (name == "think" || name == "todo") return std::string();
    // Unknown tool: compact single-line dump.
    return oneLine(argsJson, 100);
  };

  // Result preview: shell-shaped JSONs render stdout-first with an exit
  // marker; every other tool gets its first 3 lines as-is. Long lines are
  // hard-capped so a minified JSON blob can't flatten the transcript.
  auto toolResultPreview = [](const agent::AgentEvent& ev) {
    const size_t kLines = 3;
    const size_t kLineCap = 200;
    std::string body = ev.toolResult;
    std::string note;
    bool err = ev.isError;
    Json::Value r;
    bool parsed = false;
    {
      Json::CharReaderBuilder rb;
      std::istringstream is(ev.toolResult);
      if (Json::parseFromStream(rb, is, &r, nullptr)) parsed = r.isObject();
    }
    if (parsed && r.isMember("stdout")) {
      // shell shape: {exit_code, stdout, stderr, ...}
      long long exitCode = r.get("exit_code", 0).asInt64();
      if (exitCode != 0) err = true;
      std::string out = r.get("stdout", "").asString();
      std::string serr = r.get("stderr", "").asString();
      body = out.empty() ? std::string() : out;
      while (!body.empty() && body.back() == '\n') body.pop_back();
      if (!serr.empty()) {
        std::string flat = serr;
        for (auto& ch : flat)
          if (ch == '\n') ch = ' ';
        if (flat.size() > 120) flat = flat.substr(0, 120) + "…";
        note = "stderr: " + flat;
      }
      if (exitCode != 0)
        note = "exit " + std::to_string(exitCode) +
               (note.empty() ? "" : " · " + note);
    }
    std::vector<std::string> lines;
    std::istringstream is(body);
    std::string ln;
    while (std::getline(is, ln)) lines.push_back(ln);
    std::string preview;
    size_t shown = 0;
    for (; shown < lines.size() && shown < kLines; ++shown) {
      if (shown) preview += "\n";
      preview += lines[shown].size() > kLineCap
                     ? lines[shown].substr(0, kLineCap) + "…"
                     : lines[shown];
    }
    int hidden = (int)lines.size() - (int)shown + ev.resultMoreLines;
    if (body.empty() && !note.empty()) {
      preview = note;
      note.clear();
    }
    return std::tuple<std::string, int, std::string, bool>{preview, hidden,
                                                           note, err};
  };

  // Render a structured tool event into transcript rows (claudex tool style):
  //   start  → "● name(args-preview)"   — dim dot (pending)
  //   end    → matching row's dot turns green (red on error), plus the
  //            child result row "  ↳  <first 3 lines> … +N more lines"
  auto renderToolEvent = [&](const agent::AgentEvent& ev) {
    if (ev.type == agent::AgentEvent::ToolCallStart) {
      StyledText st;
      st.bold(ev.toolName);
      const std::string marquee = toolArgMarquee(ev.toolName, ev.toolArg);
      if (!marquee.empty())
        st.colored("(" + marquee + ")", theme.secondary);
      auto gr = addGutterRow("● ", theme.secondary, st);
      liveToolRows.push_back({gr.gutter, ev.toolName, false});
    } else if (ev.type == agent::AgentEvent::ToolCallEnd) {
      // Resolve the matching start row (FIFO by name: the tool loop is
      // strictly sequential on the worker thread).
      auto [preview, hidden, note, isErr] = toolResultPreview(ev);
      bool matched = false;
      for (auto& tr : liveToolRows) {
        if (tr.resolved || tr.name != ev.toolName) continue;
        tr.resolved = true;
        tr.dot->fg_color = isErr ? theme.error : theme.success;
        matched = true;
        break;
      }
      // Result row: claudex's indented "  ↳  " continuation. Up to 3 lines
      // of preview; a faint "… +N" keeps the fold honest.
      StyledText st;
      const Color bodyC = isErr ? theme.error : theme.secondary;
      if (preview.empty() && note.empty())
        st.colored(isErr ? "(error)" : "(no output)", theme.input_placeholder);
      if (!preview.empty()) st.colored(preview, bodyC);
      if (!note.empty())
        st.colored(std::string(preview.empty() ? "" : "\n  ") + note,
                   isErr ? theme.error : theme.input_placeholder);
      if (hidden > 0)
        st.colored("\n  … +" + std::to_string(hidden) + " more lines",
                   theme.input_placeholder);
      if (matched || !liveToolRows.empty()) {
        // Normal case: hang under its call row via the ↳ gutter.
        addGutterRow("  ↳  ", theme.input_placeholder, st);
      } else {
        // Orphan finish (start event missed, e.g. mid-turn collapse): show
        // the result with the tool name so it isn't free-floating.
        StyledText named;
        named.bold(ev.toolName).add(": ");
        named.colored(preview, isErr ? theme.error : theme.secondary);
        addGutterRow("● ", isErr ? theme.error : theme.success, named);
      }
    }
  };

  // Compact token counter display ("1.2K" for >=1000, plain otherwise).
  auto prettyCount = [](long long n) {
    if (n < 1000) return std::to_string(n);
    double k = n / 1000.0;
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.1fK", k);
    std::string s = buf;
    auto dot = s.find('.');
    if (dot != std::string::npos && s.substr(dot) == ".0K")
      s = s.substr(0, dot) + "K";
    return s;
  };

  // Flush-loop repaint dedup state (CPU discipline 2026-09-17): skip
  // set_styled+fitPara (the expensive wrap) when the painted content is
  // byte-identical to the last flush. Reset per turn in BusyChanged(1).
  std::string lastThinkHeader;
  size_t lastReasoningLen = 0;
  std::string lastLiveReplyPaint;
  // Spinner cadence state (see flushFeed tail).
  std::chrono::steady_clock::time_point lastSpinnerTick =
      std::chrono::steady_clock::now();

  auto flushFeed = [&]() {
    bool any = false;

    // (0a) Focus chrome: re-check each poll so a dialog's unfocus/refocus of
    // the Input mid-turn flips the frames accurately (no per-key hook exists).
    {
      bool focused = input->has_focus();
      if (focused != lastFocused) {
        lastFocused = focused;
        reflectFocus();
        any = true;
      }
    }

    // (0) Re-derive followTail from scroll position: wheel/trackpad scrolling
    // sets the offset directly on the widget and never touches our flag;
    // treat "offset >= maxScroll" as following again, and offset < max as the
    // user having scrolled away. The ±1 slack covers content races.
    {
      int maxScroll =
          std::max(0, transcript->content_height - transcript->height);
      followTail = transcript->scroll_offset >= maxScroll - 1;
    }
    // (1) Re-pin the tail every tick. Content is appended between frames and
    // ScrollableVertical never clamps scroll_offset, so this is the reliable
    // place to keep the newest message at the bottom after each layout.
    // scrollTail() is a no-op when followTail is false (user scrolled up).
    int prevScroll = transcript->scroll_offset;
    scrollTail();
    if (transcript->scroll_offset != prevScroll) any = true;

    // (2) Reflow paragraph heights whenever the real width changes (resize /
    // soft-keyboard pop/hide). Paragraphs are fitted at add-time against a
    // fallback width (0 before first layout), so a terminal that changed size
    // otherwise renders with clipped heights.
    if (transcript->width > 0 && transcript->width != seenWidth) {
      seenWidth = transcript->width;
      for (const auto& ch : transcript->get_children()) {
        if (auto p = std::dynamic_pointer_cast<Paragraph>(ch)) {
          fitPara(p);
        } else if (auto row = std::dynamic_pointer_cast<Horizontal>(ch)) {
          // Gutter row: refit the body paragraph against the post-gutter
          // width and re-pin the row height to match.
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
      scrollTail();
      any = true;
    }

    // (3) Fold live reasoning/content deltas into the live paragraphs.
    bool haveReasoning = false;
    std::string liveReply;
    bool dirty = false;
    {
      std::lock_guard<std::mutex> lk(feed.m);
      dirty = feed.dirty;
      if (dirty) {
        if (!feed.reasoning.empty()) haveReasoning = true;
        liveReply = liveReplyText(feed.content);
      }
    }
    if (dirty && haveReasoning) {
      if (!thinkingPara) {
        thinkingPara = appendPara(StyledText());
      }
      // Fully-collapsed live thinking (claudex pattern): when showThinking is
      // off the block is a HEADER ONLY — "∴ Thinking… Ns · M tok (Ctrl+T to
      // expand)". No tail preview: the preview had to rewrap/refit on every
      // flush (re-render churn) and its interleave with live tool rows read
      // as corruption. Ctrl+T expands to the full dim-italic body. All spans
      // share the one dim tint, so the paint is uniform.
      //
      // CPU discipline (2026-09-17): the header only changes once a second
      // (elapsed) or when tokens tick — re-styling + re-wrapping it every
      // flush was pure waste at 6+Hz. Read the SIZE under the lock (no copy)
      // and rebuild the paint only when the header text or the expanded-body
      // length actually changed.
      const Color dimColor = theme.input_placeholder;
      size_t rlen = 0;
      {
        std::lock_guard<std::mutex> lk(feed.m);
        rlen = feed.reasoning.size();
      }
      float elapsed = std::chrono::duration<float>(
                          std::chrono::steady_clock::now() - turnStart)
                          .count();
      size_t estTokens = (rlen + 3) / 4;
      std::string header =
          "∴ Thinking… " + std::to_string((int)elapsed) + "s · " +
          prettyCount(estTokens) + " tok" +
          (showThinking ? "" : " (Ctrl+T to expand)");
      const bool bodyChanged = rlen != lastReasoningLen;
      if (header != lastThinkHeader || bodyChanged) {
        lastThinkHeader = header;
        lastReasoningLen = rlen;
        StyledText st;
        st.colored(header + "\n", dimColor);
        if (showThinking) {
          std::string rt;
          {
            std::lock_guard<std::mutex> lk(feed.m);
            rt = feed.reasoning;
          }
          st.colored_italic(rt, dimColor);
        }
        thinkingPara->set_styled(st);
        fitPara(thinkingPara);
        any = true;
      }
    }
    if (dirty && !liveReply.empty()) {
      if (!liveReplyPara) {
        // Live reply stream paints inside a "● " gutter row; only the body
        // paragraph updates per flush.
        auto gr = addGutterRow("● ", theme.foreground, StyledText());
        liveReplyRow = gr.row;
        liveReplyPara = gr.body;
      }
      // Same dedup discipline: re-styling + re-wrapping an unchanged body
      // every flush is the dominant in-turn CPU cost after the full repaint.
      if (liveReply != lastLiveReplyPaint) {
        lastLiveReplyPaint = liveReply;
        StyledText st;
        st.colored(liveReply, theme.foreground);
        liveReplyPara->set_styled(st);
        fitPara(liveReplyPara, transcript->width - 2);
        if (liveReplyRow)
          liveReplyRow->fixed_height = liveReplyPara->fixed_height;
        any = true;
      }
    }
    if (dirty) {
      std::lock_guard<std::mutex> lk(feed.m);
      feed.dirty = false;
    }
    // Drain queued tool/Info rows AFTER the thinking block painted this
    // tick, so they always sit below the thinking header (see pendingRows).
    if (!pendingRows.empty()) {
      for (const auto& rowEv : pendingRows) {
        if (rowEv.type == agent::AgentEvent::Info)
          appendLine("·info", rowEv.text);
        else
          renderToolEvent(rowEv);
      }
      pendingRows.clear();
      any = true;
    }
    // The transcript needs a redraw whenever content moved (fresh para, tail
    // re-pin, width refit). The status bar needs a redraw whenever we flushed
    // (token counters may have ticked) OR once per flush while busy (spinner
    // must keep animating even when no content delta arrives). The full-render
    // cost is bounded by the 80ms flush interval, not by content change.
    // CPU discipline: full app.update() only when content actually moved
    // (any) OR the spinner frame is due (~5Hz — the spinner is the only
    // thing that must animate during silent waits; token-gauge refreshes
    // ride the same cadence). The old "any || isBusy" repainted the whole
    // screen 12.5x/s for a two-glyph spinner.
    bool isBusy = busyNow.load();
    bool spinnerDue = false;
    if (isBusy) {
      auto now = std::chrono::steady_clock::now();
      if (now - lastSpinnerTick >= std::chrono::milliseconds(200)) {
        lastSpinnerTick = now;
        spinnerDue = true;
      }
    }
    if (any || spinnerDue) {
      scrollTail();
      setStatus(isBusy, /*tickSpinner=*/spinnerDue);
      app.update();
    }
  };

  // Coalescing flush timer: redraws ≤~6.25Hz ONLY while the agent is busy —
  // cpptui unconditionally marks needs_render=true after every timer callback,
  // so leaving an 80ms timer armed forever spins the loop with full-screen
  // paints on idle terminals (the 10%-CPU bug). Track the timer id here so
  // changes to busy state can add/remove it.
  TimerId flushTimer{};
  std::atomic<bool> flushAlive{false};
  auto startFlush = [&]() {
    if (flushAlive.exchange(true)) return;  // already armed
    flushTimer = app.add_timer(80, flushFeed);
  };
  auto stopFlush = [&]() {
    if (!flushAlive.exchange(false)) return;
    app.remove_timer(flushTimer);
  };

  // --- agent event wiring -----------------------------------------------------
  agent.setEventSink([&app, &appendLine, &setStatus, &feed,
                      &thinkingPara, &liveReplyPara, &liveReplyRow,
                      &liveConsumed, &turnStart,
                      &fitPara, &theme, &transcript, &busyNow, &agent, &input,
                      &cfg, &pendingAsk, &prettyCount, &collapsedThink,
                      &showThinking, &startFlush, &stopFlush,
                      &pendingRows, &queuedPrompts, &renderToolEvent,
                      &addAgentRow, &liveToolRows, &lastThinkHeader,
                      &lastReasoningLen, &lastLiveReplyPaint,
                      &reflectFocus, &lastFocused](const agent::AgentEvent& ev) {
    switch (ev.type) {
      case agent::AgentEvent::ReasonChunk:
      case agent::AgentEvent::TextChunk: {
        // Worker thread: append to the buffers; the 80ms timer flushes.
        std::lock_guard<std::mutex> lk(feed.m);
        if (ev.type == agent::AgentEvent::ReasonChunk) {
          feed.reasoning += ev.text;
        } else {
          feed.content += ev.text;
        }
        feed.dirty = true;
        return;  // no app.update needed — the timer redraws
      }
      default:
        break;
    }
    app.post([&app, &appendLine, &setStatus, &feed, &thinkingPara,
              &liveReplyPara, &liveReplyRow, &liveConsumed, &turnStart,
              &fitPara, &theme, &transcript,
              &busyNow, &agent, &input, &cfg, &pendingAsk, &prettyCount,
              &collapsedThink, &showThinking, &startFlush, &stopFlush,
              &pendingRows, &queuedPrompts, &renderToolEvent, &addAgentRow,
              &liveToolRows, &lastThinkHeader, &lastReasoningLen,
              &lastLiveReplyPaint,
              &reflectFocus, &lastFocused, ev]() {
      switch (ev.type) {
        case agent::AgentEvent::ReplyChunk: {
          if (!liveConsumed && liveReplyPara) {
            // The live-streamed row already painted; the first final chunk
            // overwrites its body (accurate final text), the rest append as
            // new "● " rows. This gives unbroken stream→final.
            liveReplyPara->set_styled(
                StyledText().colored(ev.text, theme.foreground));
            fitPara(liveReplyPara, transcript->width - 2);
            if (liveReplyRow)
              liveReplyRow->fixed_height = liveReplyPara->fixed_height;
            liveConsumed = true;
          } else {
            addAgentRow(ev.text);
          }
          break;
        }
        case agent::AgentEvent::Error:
          appendLine("!error", ev.text);
          break;
        case agent::AgentEvent::Info:
          // Mid-turn Info lines queue (see pendingRows) so they always land
          // below the thinking header; off-turn lines (e.g. /models's
          // "fetching models …") print immediately.
          if (busyNow.load())
            pendingRows.push_back(ev);
          else
            appendLine("·info", ev.text);
          break;
        case agent::AgentEvent::ToolCallStart:
        case agent::AgentEvent::ToolCallEnd:
          // Same deferral as Info: tool rows must never out-rank the live
          // thinking header (see pendingRows).
          if (busyNow.load()) {
            pendingRows.push_back(ev);
          } else {
            renderToolEvent(ev);
          }
          break;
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
              app.update();
              if (auto d = dlg_weak.lock()) d->dismiss();
            };
            btn->set_on_click(pick);
            dlg->rows.push_back(btn);
            dlg->actions.push_back(pick);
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

          // cpptui's App dispatches keys to its focused widget BEFORE dialogs,
          // and Input::on_event swallows every key it sees. Input only eats
          // keys while has_focus(), so: unfocus it while the picker is up,
          // restore when the picker closes.
          input->set_focus(false);
          dlg->on_close = [&input, &lastFocused, &reflectFocus]() {
            input->set_focus(true);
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
          app.update();
          break;
        }
        case agent::AgentEvent::BusyChanged: {
          bool nowBusy = ev.text == "1";
          busyNow.store(nowBusy);
          setStatus(nowBusy, /*tickSpinner=*/false);
          if (nowBusy) {
            // Spin up the flush timer for this turn.
            startFlush();
            // New turn: reset live state.
            std::lock_guard<std::mutex> lk(feed.m);
            feed.reasoning.clear();
            feed.content.clear();
            feed.dirty = false;
            thinkingPara.reset();
            liveReplyPara.reset();
            liveReplyRow.reset();
            liveToolRows.clear();
            pendingRows.clear();
            liveConsumed = false;
            // Repaint-dedup state: force the first flush of the new turn to
            // actually paint (empty markers mean "differs").
            lastThinkHeader.clear();
            lastReasoningLen = 0;
            lastLiveReplyPaint.clear();
            turnStart = std::chrono::steady_clock::now();
          } else {
            // Turn complete: collapse the live thinking block to the header
            // line ONLY — "∴ Thought for Xs · N tokens (Ctrl+T toggles)".
            // No tail preview (claudex pattern; see the flushFeed comment).
            if (thinkingPara) {
              std::string rt;
              { std::lock_guard<std::mutex> lk(feed.m); rt = feed.reasoning; }
              float sec = std::chrono::duration<float>(
                              std::chrono::steady_clock::now() - turnStart)
                              .count();
              size_t estTok = (rt.size() + 3) / 4;
              std::ostringstream summary;
              summary << "∴ Thought for " << (int)sec << "s · "
                      << prettyCount((long long)estTok)
                      << " tokens";
              StyledText st;
              st.colored(summary.str() + " (Ctrl+T toggles)",
                         theme.input_placeholder);
              thinkingPara->set_styled(st);
              fitPara(thinkingPara);
              collapsedThink.push_back({thinkingPara, rt, summary.str()});
              thinkingPara.reset();
            }
            // Drain rows still queued (the last flush may have fired before
            // busy flipped) — always below the collapsed header, then stop.
            for (const auto& rowEv : pendingRows) {
              if (rowEv.type == agent::AgentEvent::Info)
                appendLine("·info", rowEv.text);
              else
                renderToolEvent(rowEv);
            }
            pendingRows.clear();
            // Turn finished → stop the flush timer (which would otherwise
            // force full-screen render 12.5x/s even in idle, the hot-loop bug).
            stopFlush();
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
      app.update();
    });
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
         cfg.llama.model = arg;
         setStatus(busyNow.load(), /*tickSpinner=*/false);
         appendLine("·cmd", "model set to " + arg);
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
         appendLine("·cmd", "session → " + name);
         setStatus(busyNow.load(), /*tickSpinner=*/false);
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
         dlg->set_title(" current: " + sessions + " — Enter switches ");

         auto list = std::make_shared<ScrollableVertical>();
         for (const auto& entry : all) {
           const std::string& id = entry.first;
           auto btn = std::make_shared<Button>(id);
           btn->fixed_height = 1;
           // One pick action shared by click, Enter (dlg->actions), and the
           // Up/Down row highlight (dlg->rows) so the picker works by keyboard.
           auto pick = [id, dlg_weak = std::weak_ptr<PickerDialog>(dlg),
                        &agent, &app, &appendLine]() {
             agent.setSession(id);
             appendLine("·cmd", "session → " + id);
             app.update();
             if (auto d = dlg_weak.lock()) d->dismiss();
           };
           btn->set_on_click(pick);
           dlg->rows.push_back(btn);
           dlg->actions.push_back(pick);
           list->add(btn);
         }
         auto sz = Terminal::getSize();
         dlg->fixed_height = std::min((int)all.size() + 4,
                                      std::max(5, sz.second - 4));
         dlg->fixed_width = std::min(64, std::max(20, sz.first - 4));
         dlg->height = dlg->fixed_height;
         dlg->width = dlg->fixed_width;
         dlg->add(list);
         dlg->list = list;  // select() dereferences dlg->list->scroll_offset
         dlg->swallow_next_enter = true;  // drop the Enter that typed /sessions
         input->set_focus(false);
         dlg->on_close = [&input, &lastFocused, &reflectFocus]() {
           input->set_focus(true);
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
             app.update();
             if (auto d = dlg_weak.lock()) d->dismiss();
           };
           btn->set_on_click(pick);
           dlg->rows.push_back(btn);
           dlg->actions.push_back(pick);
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
         dlg->swallow_next_enter = true;  // drop the Enter that typed /theme
         input->set_focus(false);          // keep arrows/Enter off the input
         dlg->on_close = [&input, &lastFocused, &reflectFocus]() {
           input->set_focus(true);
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
          appendLine("·help",
                     "keys: Up/Dn/PgUp/PgDn scroll · Home/End jump · "
                     "Ctrl+T toggle thinking · Enter send (queues if busy) · "
                     "Ctrl+S steer into running turn · Esc/Ctrl+G interrupt");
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
    std::string text = input->get_value();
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
        app.update();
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
      agent.answerAsk(text);
      app.update();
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
          app.update();
          return;
        }
        if (text.rfind(*nm + " ", 0) == 0) {
          cmd.run(text.substr(nm->size() + 1));
          app.update();
          return;
        }
      }
    }

    // Any leading-"/" that reached here matched no command above — reject
    // it rather than silently sending a typo'd slash command to the model.
    if (text[0] == '/') {
      appendLine("·error", "unknown command: " + text + " (try /help)");
      app.update();
      return;
    }

    appendLine("you", text);
    const bool busy = busyNow.load();
    if (steer) {
      // Ctrl+S — kimi-code steer: while a turn runs, MOVE the queued
      // prompts + this line into the live turn (model sees them at the next
      // step boundary); idle, it's a plain prompt.
      if (busy) {
        std::string merged;
        for (const auto& q : queuedPrompts) {
          if (!merged.empty()) merged += "\n";
          merged += q;
        }
        queuedPrompts.clear();
        if (!merged.empty()) merged += "\n";
        merged += text;
        agent.steer(merged);
        appendLine("·info", "steering the current turn…");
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
    app.update();
  };
  auto onEnter = [&]() { submitInput(false); };
  app.register_key(13, onEnter, false, false, false, /*consume=*/false);
  app.register_key(10, onEnter, false, false, false, /*consume=*/false);
  // Allow both ESC (kbd-aware terminals send bare ESC) and Ctrl+G (a more
  // terminal-safe alternative: consult the key_codes binding for details —
  // either works to interrupt a running generation.
  auto cancel = [&]() {
    // When a dialog (like the model picker) is on screen, Esc belongs to it
    // (registered keys fire before dialog dispatch in cpptui and would
    // otherwise swallow the keypress AND interrupt the generation).
    for (auto &d : app.dialog_stack)
      if (d->is_open) return;
    agent.interrupt();
    appendLine("·cmd", "interrupting current generation...");
    app.update();
  };
  // consume=false so Esc still reaches an open dialog when cancel opts out.
  app.register_key(27, cancel, false, false, false, /*consume=*/false);
  app.register_key('g', cancel, /*ctrl=*/true);  // Ctrl+G always works

  // Ctrl+S = steer: mid-turn it injects the text into the running turn;
  // idle it submits like Enter (so the binding never does nothing).
  auto sendNow = [&]() { submitInput(true); };
  app.register_key('s', sendNow, /*ctrl=*/true);

  // Scroll keys: page-up / page-down scroll the transcript viewport *without*
  // yanking the tail back (scrollTail is a no-op when followTail is false
  // and scrollTail is always called by the append path). kimi-cli uses
  // Ctrl+e / Ctrl+y / arrows — PageUp/PageDown (1001/1002) are their own
  // emitted keys in cpptui.
  auto scrollBy = [&](int delta) {
    if (delta == 0) return;
    int maxScroll =
        std::max(0, transcript->content_height - transcript->height);
    followTail = false;
    transcript->scroll_offset += delta;
    if (transcript->scroll_offset > maxScroll) transcript->scroll_offset = maxScroll;
    if (transcript->scroll_offset < 0) transcript->scroll_offset = 0;
    app.update();
  };
  app.register_key(1001, [&] { scrollBy(-transcript->height); }, /*ctrl=*/false);
  app.register_key(1002, [&] { scrollBy(+transcript->height); }, /*ctrl=*/false);
  // Up/Down arrows scroll line-wise (cpptui key 1065/1066). consume=true so
  // the Input (which would otherwise swallow every key while focused) never
  // sees them — arrows are scrollback keys here, not editing keys.
  app.register_key(1065, [&] { scrollBy(-3); }, /*ctrl=*/false);
  app.register_key(1066, [&] { scrollBy(+3); }, /*ctrl=*/false);
  // Home/End: jump to the top / re-pin to the tail (End re-arms followTail).
  app.register_key(1003, [&] {
    followTail = false;
    transcript->scroll_offset = 0;
    app.update();
  }, /*ctrl=*/false);
  app.register_key(1004, [&] {
    followTail = true;
    scrollTail();
    app.update();
  }, /*ctrl=*/false);

  // Toggle "show thinking" (Ctrl+T): delegates to a parallel lambda that
  // redoes the same paragraphs — call it so we land on a consistent state.
  auto toggleThinking = [&]() {
    showThinking = !showThinking;
    for (auto& blk : collapsedThink) {
      if (!blk.para) continue;
      StyledText st;
      st.colored(blk.summary, theme.input_placeholder);
      if (showThinking) {
        // Expanded: full reasoning body in dim+italic (same style as the
        // live thinking block's expanded path — the whole block shares one
        // dim tint; italic marks the thought content itself).
        st.colored("\n(Ctrl+T to collapse)\n", theme.input_placeholder);
        st.colored_italic(blk.full, theme.input_placeholder);
      } else {
        // Collapsed: header only.
        st.colored(" (Ctrl+T toggles)", theme.input_placeholder);
      }
      blk.para->set_styled(st);
      fitPara(blk.para);
    }
    app.update();
  };
  // Ctrl+T toggles thinking. cpptui decodes the Ctrl+T byte (20) into
  // key='t' with ctrl=true, so register with the ctrl modifier (NOT raw key
  // 20, which never matches).
  app.register_key('t', toggleThinking, /*ctrl=*/true);
  // Ctrl+P opens the command palette (/help) — the "ctrl+p commands" hint.
  auto openCommands = [&]() {
    appendLine("·help",
               "/init | /compact | /models | /model <name> | /session <name> "
               "| /sessions | /theme | /quit");
    appendLine("·help",
               "tools: shell read_file write_file edit_file glob grep "
               "web_search todo think remember ask_user");
    appendLine("·help",
               "keys: Up/Dn/PgUp/PgDn scroll · Home/End jump · Ctrl+T think · "
               "Enter send/queue · Ctrl+S steer · Esc/Ctrl+G interrupt · "
               "Ctrl+P commands");
    app.update();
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
  appendLine("·info", "nexus-agent ready — " +
                          std::to_string(cfg.llama.providers.size()) +
                          " provider(s) configured.");
  // cpptui's App::run assigns initial focus BEFORE its first layout pass (all
  // widgets still measure 0x0), so collect_focusables finds nothing — the
  // input ends up unfocused and typing would do nothing. Focus it explicitly;
  // the focused flag persists through the loop.
  input->set_focus(true);
  reflectFocus();  // light the prompt/transcript frames violet on entry
  agent.start();  // worker consumes submit()'s queue; UI loop owns main thread

  app.run(root);

  agent.stop();
  Logger::log("nexus-agent exiting", Logger::INFO, "main");
  return 0;
}
