#ifndef NEXUS_TUI_THINK_BLOCK_H
#define NEXUS_TUI_THINK_BLOCK_H

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "mini_highlight.h"
#include "transcript_layout.h"

namespace nexus {

/// The LIVE reasoning block's disclosure state (the operator's 2026-11-22
/// ruling: the ACTIVE reasoning block toggles on click — the header
/// collapses the body under it, the header brings it back).
///
/// The state machine is PURE so it can be pinned without a terminal:
///   - a fresh block is COLLAPSED (the body hidden under the header);
///   - the master (`/thinking`) SEEDS and RE-SYNCS it (`syncMaster`);
///   - the click flips it (`toggle`).
///
/// The parked blocks have their own per-block flag (the `ThinkBlock`'s
/// `expanded`) — the two are independent: the live block's click never
/// touches a parked block, and `/thinking` re-syncs both.
class LiveDisclosure {
 public:
  /// The block's own state: true = the body is shown under the header.
  bool expanded = false;

  /// The master's seed / re-sync (`/thinking`): the live block follows the
  /// master mode — the master owns the block until the operator clicks it.
  void syncMaster(bool showThinking) { expanded = showThinking; }

  /// The click: flip the block's own state.
  void toggle() { expanded = !expanded; }
};

/// The reasoning title/body split (opencode's reasoning-summary split,
/// `context/thinking.ts`): a leading bolded title block ("**Title**"
/// followed by a blank line) is the disclosure metadata; the rest is the
/// markdown body.
///
/// A bold block that is NOT followed by a blank line stays BODY (the model
/// wrote bold prose, not a title) — and a title with no body yields an
/// empty body. The text is trimmed at both ends.
inline std::pair<std::string, std::string> splitThinkTitle(
    const std::string& text) {
  std::string content = text;
  // trim leading ws
  size_t b = content.find_first_not_of(" \t\r\n");
  if (b != std::string::npos) content = content.substr(b);
  std::string title;
  if (content.rfind("**", 0) == 0) {
    size_t close = content.find("**", 2);
    if (close != std::string::npos && close > 2) {
      std::string t = content.substr(2, close - 2);
      if (t.find_first_of("*\n") == std::string::npos) {
        size_t after = close + 2;
        // must be followed by blank line or end-of-text
        if (after >= content.size() ||
            content.compare(after, 2, "\n\n") == 0 ||
            content.substr(after).find_first_not_of(" \t\r\n") ==
                std::string::npos) {
          title = t;
          size_t bodyStart = content.find("\n\n", after);
          content = bodyStart == std::string::npos
                        ? ""
                        : content.substr(bodyStart + 2);
        }
      }
    }
  }
  // trim trailing ws (trimEnd parity)
  size_t e = content.find_last_not_of(" \t\r\n");
  content = e == std::string::npos ? "" : content.substr(0, e + 1);
  return std::make_pair(title, content);
}

/// Toggle the PARKED thought block that owns `para` (the per-block
/// disclosure — the 2026-11-22 bundle, Task 5).
///
/// The PARAGRAPH identity resolves the block (the row's identity ✓ — the
/// click handler carries the paragraph ✓); the OTHER blocks' flags are
/// untouched ✓ (the blocks are independent ✓ — one block's click never
/// opens another ✓).
///
/// The helper only flips the flag and returns the index ✓ — the REBUILD
/// stays in the app (it needs the painters ✓).
///
/// TEMPLATE, not a plain function: `ThinkBlock` lives in
/// `src/tui/paint_target.h`, which INCLUDES this header ✓ — a plain
/// function would need that include back (an include CYCLE ✓). The
/// template is the SAME helper ✓ — no second truth ✓.
///
/// @param blocks the target's parked thought blocks.
/// @param para the clicked block's paragraph (null -> -1 ✓).
/// @return the toggled block's index, or -1 when the paragraph is unknown.
template <typename BlockT>
int toggleThinkBlock(std::vector<BlockT>& blocks,
                      const std::shared_ptr<Paragraph>& para) {
  if (!para) return -1;
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    if (blocks[i].para != para) continue;
    blocks[i].expanded = !blocks[i].expanded;
    return (int)i;
  }
  return -1;
}

/// The parked thought block's text: the settled header ("∴ + Thought:
/// <title> · <duration>" collapsed / "∴ - Thought: …" expanded) plus the
/// body when the block is expanded.
///
/// The header and the body share ONE paragraph and the separator newline
/// rides with the header span — without it the header and the first body
/// line merge into one row ("∴ - Thought: 1m 51sThe user is…") at settle.
///
/// `body` is the TITLE-STRIPPED body (the canonical split — `splitThinkTitle`
/// on the raw text); `sec` < 0 means the duration is UNKNOWN (the header
/// omits the timer rather than painting a fake 0ms).
inline StyledText buildThinkBlockText(const std::string& title, float sec,
                                      const std::string& body, bool expanded,
                                      const MiniTheme& mini, Color dim,
                                      const Color* background) {
  const std::string header = buildThinkHeaderDone(title, sec, expanded);
  StyledText st;
  const bool withBody = expanded && !body.empty();
  st.colored(withBody ? header + "\n" : header, dim);
  if (withBody) {
    // Expanded: subtle markdown (0.6-alpha mix toward the background —
    // opencode's thinkingOpacity). No italics anywhere.
    appendSpans(st, renderMarkdown(body, mini, dim, background, 0.6));
  }
  return st;
}

/// The separator BETWEEN two rendered reasoning blocks: ONE newline span
/// (the blank line the model's paragraphs are separated by).
///
/// WHY IT IS NEEDED (the 2026-12-13 live audit — see
/// `plans/reference-notes/reasoning-block-separator.md`): the live body
/// renders each closed markdown block SEPARATELY (the amortization cache
/// renders a closed block exactly once) and concatenates the results. The
/// blank line that separated two blocks in the source text is the EARLIER
/// block's TRAILING newline — and `nexus::renderMarkdown` emits a trailing
/// newline for a block that ends with "\n\n". A trailing newline is a line
/// TERMINATOR, not a separator: the paragraph layout drops it, so the live
/// body lost every blank line and read as one blob, while the settled body
/// (one `renderMarkdown` pass over the whole text) kept them.
///
/// The separator belongs at the JOIN: the first block carries none, every
/// block after it carries one.
inline StyledText thinkBlockSeparator() {
  StyledText st;
  st.add("\n");
  return st;
}

}  // namespace nexus

#endif  // NEXUS_TUI_THINK_BLOCK_H
