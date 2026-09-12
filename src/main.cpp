#include <atomic>
#include <chrono>
#include <cpptui.hpp>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>

#include "agent.h"
#include "config.h"
#include "core/logger.hpp"
#include "tui/file_tree_sidebar.h"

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
  auto lines = Paragraph::wrap_text_static(p->text, w, 0, 0, false);
  p->fixed_height = std::max(1, (int)lines.size());
}

// Incremental, JSON-string-escape-aware extraction of the live user-facing
// reply from the accumulating envelope: {"messages":[{"message":"<HERE>" ...
// Returns "" while the prefix hasn't streamed in yet.
std::string liveReplyText(const std::string& content) {
  static const std::string kPrefix = "{\"messages\":[{\"message\":\"";
  if (content.rfind(kPrefix, 0) != 0) return "";
  std::string out;
  out.reserve(content.size());
  bool esc = false;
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
      break;  // closing quote of the message string
    } else {
      out += c;
    }
  }
  return out;
}

StyledText dimStyled(const std::string& text) {
  return StyledText().colored(text, Theme::current().input_placeholder);
}

}  // namespace

// nexus-agent entry point: load config, start the Agent core, run the TUI.
// All widget mutation happens on the main thread; agent events arrive via
// App::post from the worker thread (cpptui guarantees thread-safe post).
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

  Theme::set_theme(Theme::Dark());
  // Dimmed "Nexus Dark" variant of Catppuccin Mocha: deepen backgrounds and
  // mute the placeholder/panel/track colors without touching the accent
  // hues, so newly added UI (thinking block, spinner, model picker row) reads
  // as clearly against the background.
  {
    Theme& t = Theme::current();
    t.background = Color(22, 22, 34);       // was Base #16161E  — deeper
    t.panel_bg = Color(28, 28, 43);         // was Surface0
    t.input_bg = Color(28, 28, 43);         // darker input bar
    t.menubar_bg = Color(22, 22, 34);
    t.scrollbar_track = Color(22, 22, 34);
    t.input_placeholder = Color(108, 112, 134);  // Overlay0 — dim text body
    t.scrollbar_thumb = Color(108, 112, 134);
  }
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
  auto files_box = std::make_shared<Border>(BorderStyle::Rounded);
  files_box->set_title(" Files ", Alignment::Left);
  files_box->fixed_width = 28;
  files_box->set_responsive(false, true, true);  // hide below 80 cols
  files_box->add(file_tree);
  main_row->add(files_box);

  // === main column: transcript + prompt =====================================
  auto main_area = std::make_shared<Vertical>();

  // Transcript: scrolling list of fitted, styled message paragraphs, framed.
  auto transcript = std::make_shared<ScrollableVertical>();
  transcript->tab_stop = false;  // passive scroll area; don't enter Tab cycle
  auto convo_box = std::make_shared<Border>(BorderStyle::Rounded);
  convo_box->set_title(" nexus-agent ", Alignment::Left);
  convo_box->add(transcript);
  main_area->add(convo_box);

  auto& theme = Theme::current();

  auto fitPara = [&transcript](std::shared_ptr<Paragraph> p) {
    fitParagraph(p, transcript->width);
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
  // Styled transcript line: role-colored label + text. "you" rows get a
  // background band (kimi/claudex pattern) so operator input is visually
  // distinct from agent output beyond just the label color.
  // NOTE (labels must stay pure-ASCII): Paragraph maps color spans by BYTE
  // offset but paints by CHAR index; a multi-byte glyph in a colored label
  // leaks the label color into the following text. ASCII labels keep bytes
  // == chars so the boundary stays exact.
  auto appendLine = [&](const std::string& who, const std::string& text) {
    StyledText st;
    if (who == "you") {
      st.colored_bold("you: ", theme.primary).add(text);
    } else if (who == "agent") {
      st.colored_bold("agent: ", theme.success).add(text);
    } else if (who == "!error") {
      st.colored_bold("error: ", theme.error).add(text);
    } else if (who == "·cmd") {
      st.colored_bold("[cmd] ", theme.warning).add(text);
    } else if (who == "·tool") {
      st.colored(text, theme.secondary);
    } else {
      st = dimStyled("- " + text);
    }
    auto p = appendPara(st);
    if (who == "you") {
      // Subtle full-width band behind the user's own message (Widget::bg_color
      // is honored by Paragraph::render for non-span cells too).
      p->bg_color = Color(38, 38, 58);
    }
    return p;
  };

  // Prompt: single-line input framed with a hint title. The placeholder is
  // prefixed with one space: cpptui draws a solid cursor block over cell x+0
  // when the Input is focused+empty, and without the leading space that block
  // would occlude the first glyph ("Message…"→"essage…").
  auto input = std::make_shared<Input>();
  input->placeholder = " Message the agent…";
  auto prompt_box = std::make_shared<Border>(BorderStyle::Rounded);
  prompt_box->set_title(" prompt ", Alignment::Left);
  prompt_box->fixed_height = 3;  // top border + input row + bottom border
  prompt_box->add(input);
  main_area->add(prompt_box);

  main_row->add(main_area);
  root->add(main_row);

  // === status bar: spinner · model · tokens · hints =========================
  // Follows the compact status-bar convention (spinner + gauge + hints),
  // similar to claude-code/kimi-cli, using data we actually have:
  //       [0] braille spinner (animated while busy) + busy/dot
  //   [1] model name
  //   [2] session token totals (in/out)
  //   [3] hint: /help · /quit
  auto status = std::make_shared<StatusBar>();
  // Bare pipe separator: spacing is baked into each section's content so the
  // spinner cell is symmetric (" │ ● │ ") instead of inheriting the default
  // " │ " separator's leading space (which pushed the icon far-left).
  status->separator = "│";
  status->add_section({}, 3, Alignment::Center);  // [0] spinner, " ● "
  status->add_section({}, 0, Alignment::Left);    // [1] model · effort
  status->add_section({}, 0, Alignment::Center);  // [2] context % usage
  status->add_section({}, 0, Alignment::Right);   // [3] hint (auto-width)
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
    status->sections[0].styled_content =
        StyledText().colored_bold(icon, busy ? th.warning : th.success);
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
    status->sections[1].styled_content =
        StyledText().colored_bold(" " + title + " ", th.input_placeholder);

    // Context usage = last *uncached* prompt-token count / model context
    // window, as a percentage (matches kimi-code `inputOther` and opencode's
    // usage%). `u.lastInputTokens` is already `prompt_tokens - cached_tokens`
    // (computed in LlamaClient::noteUsage_), so a tool loop that re-sends a
    // growing mostly-cached history no longer inflates the gauge — the number
    // reflects real per-turn conversation growth only.
    auto u = agent.usageTotals();
    // Compact token counter: one decimal, no trailing ".0", no fp garbage
    // (21.500000K → 21.5K). Rounds to nearest 0.1K.
    auto pretty = [](long long n) {
      if (n < 1000) return std::to_string(n);
      double k = n / 1000.0;
      char buf[24];
      std::snprintf(buf, sizeof(buf), "%.1fK", k);
      // strip trailing ".0"
      std::string s = buf;
      auto dot = s.find('.');
      if (dot != std::string::npos && s.substr(dot) == ".0K")
        s = s.substr(0, dot) + "K";
      return s;
    };
    long long used = u.lastInputTokens;  // uncached input (prompt_tokens - cached_tokens)
    long long maxTok = agent.maxContextTokens();
    int pct = maxTok > 0 ? (int)(used * 100 / maxTok) : 0;
    if (pct > 99) pct = 99;
    char ctx[96];
    std::snprintf(ctx, sizeof(ctx), " %s (%d%%) ", pretty(used).c_str(), pct);
    status->sections[2].styled_content = dimStyled(ctx);

    // [3] hint: short, dynamic-width (no wide reserved block). Show the
    // active-state word while busy, else a single concise hint.
    status->sections[3].styled_content =
        dimStyled(busy ? " working " : " ctrl+p commands ");
  };
  status->sections[3].styled_content = dimStyled(" ctrl+p commands ");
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
  std::shared_ptr<Paragraph> thinkingPara;  // live "thinking" block
  std::shared_ptr<Paragraph> liveReplyPara; // live reply block
  std::chrono::steady_clock::time_point turnStart;
  bool liveConsumed = false;  // final ReplyChunk overwrote the live block
  int seenWidth = 0;          // last refitted transcript width

  // Collapsible thinking blocks (kimi-cli pattern: live preview while the
  // model thinks, then a one-line "Thought for Xs · N tokens" summary PLUS a
  // 2-line dimmed preview tail (not fully collapsed) — Ctrl+T swaps to the
  // full body. The tail is captured at collapse time so the permutation
  // doesn't recompute against another turn's state.
  bool showThinking = false;
  struct ThinkBlock {
    std::shared_ptr<Paragraph> para;
    std::string full;      // full reasoning text (for the expanded view)
    std::string summary;   // "Thought for Xs · N tokens" (timing preserved)
    std::string tail;      // last-K-lines preview (dimmed, below summary)
  };
  std::vector<ThinkBlock> collapsedThink;

  // Reader: last N non-empty lines of `s`, joined with \n.
  auto tailLines = [](const std::string& s, size_t n) {
    std::vector<std::string> lines;
    std::istringstream is(s);
    std::string ln;
    while (std::getline(is, ln))
      if (!ln.empty()) lines.push_back(ln);
    if (lines.empty()) return std::string();
    size_t start = lines.size() > n ? lines.size() - n : 0;
    std::string out;
    for (size_t i = start; i < lines.size(); ++i)
      out += lines[i] + "\n";
    return out;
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

  auto flushFeed = [&]() {
    bool any = false;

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
        if (auto p = std::dynamic_pointer_cast<Paragraph>(ch)) fitPara(p);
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
      // Kimi-style collapsed thinking: header line says
      // "Thinking… Ns · M chars" (live count); if showThinking is off the body
      // is a 6-line tail-preview (scrolls by); otherwise body shows in full.
      auto dimColor = theme.input_placeholder;
      auto& currReasoning = feed.reasoning;
      std::string rt;
      {
        std::lock_guard<std::mutex> lk(feed.m);
        rt = feed.reasoning;
      }
      // Elapsed + char count on the header line.
      float elapsed = std::chrono::duration<float>(
                          std::chrono::steady_clock::now() - turnStart)
                          .count();
      size_t estTokens = (currReasoning.size() + 3) / 4;
      std::string header =
          "Thinking… " + std::to_string((int)elapsed) + "s · " +
          prettyCount(estTokens) + " tok" +
          (showThinking ? "" : " (Ctrl+T to expand)");
      StyledText st;
      st.colored(header + "\n", dimColor);
      if (showThinking) {
        st.italic(rt);  // full body if expanded — dimmed via clear chunk
      } else {
        // Last 6 lines of the reasoning tail; italic dim like kimi-cli.
        std::vector<std::string> lines;
        std::istringstream is(rt);
        std::string ln;
        while (std::getline(is, ln)) lines.push_back(ln);
        const size_t N = 6;
        size_t start = lines.size() > N ? lines.size() - N : 0;
        if (start > 0) st.colored("…\n", dimColor);
        for (size_t i = start; i < lines.size(); ++i)
          st.colored(lines[i] + (i + 1 < lines.size() ? "\n" : ""),
                     dimColor);
      }
      thinkingPara->set_styled(st);
      fitPara(thinkingPara);
      any = true;
    }
    if (dirty && !liveReply.empty()) {
      if (!liveReplyPara) {
        liveReplyPara = appendPara(StyledText());
      }
      StyledText st;
      st.colored_bold("agent: ", theme.success).add(liveReply);
      liveReplyPara->set_styled(st);
      fitPara(liveReplyPara);
      any = true;
    }
    if (dirty) {
      std::lock_guard<std::mutex> lk(feed.m);
      feed.dirty = false;
    }
    // The transcript needs a redraw whenever content moved (fresh para, tail
    // re-pin, width refit). The status bar needs a redraw whenever we flushed
    // (token counters may have ticked) OR once per flush while busy (spinner).
    bool isBusy = busyNow.load();
    if (any || isBusy) {
      scrollTail();
      setStatus(isBusy, /*tickSpinner=*/isBusy);
      app.update();
    }
  };

  // Coalescing flush timer: redraws ≤~12.5Hz ONLY while the agent is busy —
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
                      &thinkingPara, &liveReplyPara, &liveConsumed, &turnStart,
                      &fitPara, &theme, &busyNow, &agent, &input,
                      &cfg, &pendingAsk, &prettyCount, &collapsedThink,
                      &showThinking, &startFlush, &stopFlush,
                      &tailLines](const agent::AgentEvent& ev) {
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
              &liveReplyPara, &liveConsumed, &turnStart, &fitPara, &theme,
              &busyNow, &agent, &input, &cfg, &pendingAsk, &prettyCount,
              &collapsedThink, &showThinking, &startFlush, &stopFlush,
              &tailLines, ev]() {
      switch (ev.type) {
        case agent::AgentEvent::ReplyChunk: {
          if (!liveConsumed && liveReplyPara) {
            // The live-styled paragraph already holds streamed text; the
            // first final chunk overwrites it (accurate final text), the
            // rest append as new lines. This gives unbroken stream→final.
            StyledText st;
            st.colored_bold("agent: ", Theme::current().success)
                .add(ev.text);
            liveReplyPara->set_styled(st);
            fitPara(liveReplyPara);
            liveConsumed = true;
          } else {
            appendLine("agent", ev.text);
          }
          break;
        }
        case agent::AgentEvent::Error:
          appendLine("!error", ev.text);
          break;
        case agent::AgentEvent::Info:
          appendLine("·info", ev.text);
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
          dlg->on_close = [&input]() { input->set_focus(true); };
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
            liveConsumed = false;
            turnStart = std::chrono::steady_clock::now();
          } else {
            // Turn complete: collapse the live thinking block to (header
            // with "Thought for Xs · N tokens") + a 2-line dimmed tail of the
            // reasoning (NOT fully collapsed — mimics kimi-cli and shows
            // preview so the operator can see at a glance what was thought,
            // without having to Ctrl+T to open).
            if (thinkingPara) {
              std::string rt;
              { std::lock_guard<std::mutex> lk(feed.m); rt = feed.reasoning; }
              float sec = std::chrono::duration<float>(
                              std::chrono::steady_clock::now() - turnStart)
                              .count();
              size_t estTok = (rt.size() + 3) / 4;
              std::ostringstream summary;
              summary << "Thought for " << (int)sec << "s · "
                      << prettyCount((long long)estTok)
                      << " tokens";
              StyledText st;
              st.colored(summary.str(), theme.input_placeholder);
              st.colored("\n", theme.input_placeholder);
              // Tail preview (last 2 non-empty lines) dimmed so it stays
              // glanceable; Ctrl+T expands to the full body.
              const std::string tail = tailLines(rt, 2);
              if (!tail.empty())
                st.colored("…\n" + tail, theme.input_placeholder);
              st.colored("(Ctrl+T toggles)", theme.input_placeholder);
              thinkingPara->set_styled(st);
              fitPara(thinkingPara);
              collapsedThink.push_back(
                  {thinkingPara, rt, summary.str(), tail});
              thinkingPara.reset();
            }
            // Turn finished → stop the flush timer (which would otherwise
            // force full-screen render 12.5x/s even in idle, the hot-loop bug).
            stopFlush();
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
  auto onEnter = [&]() {
    // Dialogs (model picker) own Enter while open — registered keys fire
    // before dialog dispatch, so bail out here when one is on screen.
    for (auto &d : app.dialog_stack)
      if (d->is_open) return;
    std::string text = input->get_value();
    if (text.empty()) return;
    input->set_value("");

    // Pending ask_user question — the input is the ANSWER, not a new prompt.
    if (pendingAsk.load()) {
      pendingAsk.store(false);
      appendLine("you", text);
      agent.answerAsk(text);
      app.update();
      return;
    }
    if (text == "/quit" || text == "/q") {
      app.quit();
      return;
    }
    if (text.rfind("/model ", 0) == 0) {
      std::string m = text.substr(7);
      agent.setModel(m);
      cfg.llama.model = m;
      setStatus(busyNow.load(), /*tickSpinner=*/false);
      appendLine("·cmd", "model set to " + m);
      app.update();
      return;
    }
    if (text == "/models") {
      // Fire-and-forget (mailbox-based): replies land back as
      // Info/ModelsFetched on the worker thread; appended below by the
      // post marshaling.
      appendLine("·info", "fetching models …");
      agent.fetchModels();
      app.update();
      return;
    }
    if (text.rfind("/session ", 0) == 0) {
      // Direct session switch: /session NAME (or "/session new" for a fresh
      // timestamped session).
      std::string name = text.substr(9);
      if (name.empty()) {
        appendLine("·cmd", "usage: /session <name> | new");
        app.update();
        return;
      }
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
      app.update();
      return;
    }
    if (text.rfind("/session delete ", 0) == 0) {
      // Delete a named session and its history. The active session cannot be
      // deleted — the agent keeps running with its in-memory sessionId_, so
      // erasing it underneath would orphan the live state. Guard against it
      // here (ContextManager::eraseSession does not).
      std::string name = text.substr(16);
      if (name.empty()) {
        appendLine("·cmd", "usage: /session delete <name>");
        app.update();
        return;
      }
      {
        // eraseSession() refuses to erase the session passed as its
        // protectedSessionId — pass the active session so the live agent
        // state is never orphaned by deleting the history out from under it.
        nexus::ContextManager reader(cfg.dbPath, agent.sessionName());
        bool ok = reader.eraseSession(name);
        appendLine(ok ? "·cmd" : "·error",
                   ok ? "session deleted: " + name
                      : "session not found: " + name);
      }
      app.update();
      return;
    }
    if (text == "/sessions") {
      // Open a picker with all sessions of this DB, newest first. Uses a
      // short-lived reader on cfg.dbPath (same file the Agent holds open).
      auto sessions = agent.sessionName();
      {
        nexus::ContextManager reader(cfg.dbPath);
        auto all = reader.listSessions();
        if (all.empty()) {
          appendLine("·info", "no sessions in DB yet");
          app.update();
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
        dlg->open();
        dlg->select(0);
      }
      app.update();
      return;
    }

    if (text == "/help") {
      appendLine("·help",
                 "/init | /compact | /models | /model <name> | /session <name> "
                 "| /session delete <name> | /sessions | /quit");
      appendLine("·help",
                 "tools: shell read_file write_file edit_file glob grep "
                 "web_search todo think remember ask_user");
      appendLine("·help",
                 "keys: PgUp/PgDn scroll · Ctrl+T toggle thinking · Esc/Ctrl+G "
                 "interrupt · Ctrl+S send");
      app.update();
      return;
    }
    if (text == "/init") {
      agent.initProject();
      appendLine("·cmd", "writing AGENTS.md…");
      app.update();
      return;
    }
    if (text == "/compact") {
      agent.compactNow();
      appendLine("·cmd", "compacting conversation context…");
      app.update();
      return;
    }

    // Any leading-"/" that reached here matched no command above — reject it
    // rather than silently sending a typo'd slash command to the model.
    if (!text.empty() && text[0] == '/') {
      appendLine("·error", "unknown command: " + text + " (try /help)");
      app.update();
      return;
    }

    appendLine("you", text);
    if (!agent.submit(text)) {
      appendLine("!error", "agent is shutting down");
    }
    app.update();
  };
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

  // Ctrl+S = "send now": submit the current input. Delegates to onEnter so it
  // shares the same dialog guard, pendingAsk answer routing, slash-command
  // dispatch, and submission path (avoids a divergent duplicate that bypassed
  // ask_user answers and swallowed commands).
  auto sendNow = [&]() { onEnter(); };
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

  // Toggle "show thinking" (Ctrl+T): delegates to a parallel lambda that
  // redoes the same paragraphs — call it so we land on a consistent state.
  auto toggleThinking = [&]() {
    showThinking = !showThinking;
    for (auto& blk : collapsedThink) {
      if (!blk.para) continue;
      StyledText st;
      st.colored(blk.summary + "\n", theme.input_placeholder);
      if (showThinking) {
        // expanded: full reasoning body, dimmed
        st.colored(blk.full, theme.input_placeholder);
      } else {
        // collapsed: 2-line dimmed tail preview + toggle hint
        if (!blk.tail.empty()) st.colored("…" + blk.tail,
                                          theme.input_placeholder);
        st.colored("(Ctrl+T toggles)", theme.input_placeholder);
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
               "| /sessions | /quit");
    appendLine("·help",
               "tools: shell read_file write_file edit_file glob grep "
               "web_search todo think remember ask_user");
    appendLine("·help",
               "keys: PgUp/PgDn scroll · Ctrl+T think · Esc/Ctrl+G interrupt "
               "· Ctrl+S send · Ctrl+P commands");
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
  appendLine("agent", "nexus-agent ready. " +
                          std::to_string(cfg.llama.providers.size()) +
                          " provider(s) configured.");
  // cpptui's App::run assigns initial focus BEFORE its first layout pass (all
  // widgets still measure 0x0), so collect_focusables finds nothing — the
  // input ends up unfocused and typing would do nothing. Focus it explicitly;
  // the focused flag persists through the loop.
  input->set_focus(true);
  agent.start();  // worker consumes submit()'s queue; UI loop owns main thread

  app.run(root);

  agent.stop();
  Logger::log("nexus-agent exiting", Logger::INFO, "main");
  return 0;
}
