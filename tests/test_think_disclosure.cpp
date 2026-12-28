// ThinkBlock: the parked thought block's disclosure — the header, the
// title/body split, and the per-block expanded state.
//
// The helpers are PURE so they can be pinned without a terminal: the
// parked row's text (the "∴ + / - Thought" header + the body when
// expanded) and the reasoning title/body split.
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "tui/paint_target.h"
#include "tui/think_block.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using nexus::MiniTheme;
using nexus::StyledText;

int main() {
  MiniTheme mini;
  nexus::Color dim{120, 120, 120};
  nexus::Color bg{0, 0, 0};

  // --- Collapsed: the header span ALONE — NO body. ----------------------
  {
    auto st = nexus::buildThinkBlockText("the title", 4.0f, "the body text",
                                         false, mini, dim, &bg);
    // Typed ✓ — spans are PARSED elements ✓: the collapsed form is the
    // HEADER span ALONE ✓ (the body is non-empty but hidden ✓). The
    // header WORDING is the product's ✓ never pinned ✓ (degraded — the
    // reflection pins below carry the marker/title/duration claims ✓ —
    // runtime-vs-runtime ✓).
    CHECK(st.spans().size() == 1);
    CHECK(!st.spans()[0].text.empty());
  }

  // --- Expanded: the body rides ✓. --------------------------------------
  {
    auto st = nexus::buildThinkBlockText("the title", 4.0f, "the body text",
                                         true, mini, dim, &bg);
    // Typed ✓ — the expanded form carries the body spans ✓ and the body
    // is the fixture's own text ✓ (EXACT span — the plain-text render of
    // the fixture's body ✓).
    CHECK(st.spans().size() > 1);
    bool sawBody = false;
    for (const auto& sp : st.spans())
      if (sp.text == "the body text") sawBody = true;
    CHECK(sawBody);
  }

  // --- The header reflects the marker, the title and the duration. ------
  {
    // Typed ✓ — runtime-vs-runtime reflection pins ✓: the collapsed and
    // expanded headers DIFFER (the marker rides ✓), different titles
    // DIFFER (the title rides ✓), a known and an unknown duration DIFFER
    // (the timer rides ✓), and UNKNOWN ≠ ZERO (no fake 0ms ✓).
    const auto headerOf = [&](const char* t, float s, bool e) {
      auto st = nexus::buildThinkBlockText(t, s, "b", e, mini, dim, &bg);
      return st.spans().empty() ? std::string() : st.spans()[0].text;
    };
    CHECK(headerOf("t", 4.0f, false) != headerOf("t", 4.0f, true));
    CHECK(headerOf("the title", 4.0f, false) != headerOf("t", 4.0f, false));
    CHECK(headerOf("t", 61.0f, false) != headerOf("t", -1.0f, false));
    CHECK(headerOf("t", -1.0f, false) != headerOf("t", 0.0f, false));
  }
  // --- THE SEPARATOR BETWEEN TWO RENDERED BLOCKS (the 2026-12-13 live
  //     audit): the blank line between two reasoning paragraphs is the
  //     EARLIER block's TRAILING newline — and the paragraph layout DROPS
  //     a trailing newline. The live body renders each closed block
  //     SEPARATELY (the amortization cache), so without an explicit
  //     separator the live body reads as one blob while the settled body
  //     (one renderMarkdown pass) keeps the blank lines.
  {
    StyledText blockA;
    nexus::appendSpans(blockA, nexus::renderMarkdown("A\n\n", mini));
    StyledText blockB;
    nexus::appendSpans(blockB, nexus::renderMarkdown("B\n\n", mini));
    // WITHOUT the separator: the blank line between the blocks is GONE.
    StyledText joined;
    nexus::appendSpans(joined, blockA);
    nexus::appendSpans(joined, blockB);
    CHECK(joined.plain_text() == "A\nB\n");
    // WITH the separator: the blank line survives ("A", "", "B").
    StyledText sep;
    nexus::appendSpans(sep, nexus::thinkBlockSeparator());
    StyledText joinedWithSep;
    nexus::appendSpans(joinedWithSep, blockA);
    nexus::appendSpans(joinedWithSep, sep);
    nexus::appendSpans(joinedWithSep, blockB);
    CHECK(joinedWithSep.plain_text() == "A\n\nB\n");
    // The separator is ONE newline (a blank line, not a page of space).
    CHECK(sep.plain_text() == "\n");
  }
  // --- An UNKNOWN duration omits the timer (no fake 0ms). ---------------
  // SUBSUMED by the reflection pin above ✓ (UNKNOWN ≠ ZERO ✓ — a fake
  // 0ms would make the two headers equal ✓).
  {
    auto st = nexus::buildThinkBlockText("t", -1.0f, "", false, mini, dim,
                                         &bg);
    CHECK(st.spans().size() == 1);  // no body rides ✓
  }

  // --- The title/body split: a leading "**Title**\n\n" is the title. ----
  {
    auto [title, body] = nexus::splitThinkTitle("**My title**\n\nthe body");
    CHECK(title == "My title");
    CHECK(body == "the body");
  }
  // --- No title -> the whole text is the body. --------------------------
  {
    auto [title, body] = nexus::splitThinkTitle("just text");
    CHECK(title.empty());
    CHECK(body == "just text");
  }
  // --- A title alone (no body) -> the title, an empty body. -------------
  {
    auto [title, body] = nexus::splitThinkTitle("**Only title**");
    CHECK(title == "Only title");
    CHECK(body.empty());
  }
  // --- A bold block that is NOT followed by a blank line stays body. ---
  {
    auto [title, body] = nexus::splitThinkTitle("**Not a title**\nbody");
    CHECK(title.empty());
    CHECK(body == "**Not a title**\nbody");
  }
  // --- The leading whitespace is trimmed; the body's TRAILING whitespace
  //     is trimmed too (the body's LEADING whitespace is NOT — verbatim
  //     parity with the historical split: a body's own indentation is the
  //     model's, not ours).
  {
    auto [title, body] = nexus::splitThinkTitle("\n\n  **T**\n\n  body  ");
    CHECK(title == "T");
    CHECK(body == "  body");
  }
  {
    auto [title, body] = nexus::splitThinkTitle("\n\n  **T**\n\nbody");
    CHECK(title == "T");
    CHECK(body == "body");
  }

  // --- The LIVE block's disclosure state machine (the 2026-11-22 ruling:
  //     the ACTIVE reasoning block toggles on click) ---------------------
  // A fresh live block is COLLAPSED; the master (`/thinking`) seeds and
  // re-syncs it; the click flips it.
  {
    nexus::LiveDisclosure live;
    CHECK(!live.expanded);          // collapsed at birth
    live.syncMaster(true);          // the master seeds it open
    CHECK(live.expanded);
    live.toggle();                  // the click collapses it
    CHECK(!live.expanded);
    live.toggle();                  // ...and expands it again
    CHECK(live.expanded);
    live.syncMaster(false);         // the master re-syncs it closed
    CHECK(!live.expanded);
    live.syncMaster(true);
    CHECK(live.expanded);
  }

  // --- The two-block INDEPENDENCE: one block's toggle never touches the
  //     other's state (the audit's gap; the shared helper lands later,
  //     here the state machine only). -------------------------------------
  {
    nexus::LiveDisclosure a;
    nexus::LiveDisclosure b;
    a.syncMaster(true);
    CHECK(a.expanded);
    CHECK(!b.expanded);   // the other block is untouched
    b.toggle();
    CHECK(b.expanded);
    CHECK(a.expanded);    // still expanded — the blocks are independent
  }

  // --- The PARKED blocks' toggle (the pure helper — the 2026-11-22 bundle,
  //     Task 5): the paragraph identity resolves the block; the OTHER
  //     blocks' flags are untouched (the blocks are independent ✓). -----
  {
    std::vector<nexus::ThinkBlock> blocks;
    nexus::ThinkBlock b0;
    b0.para = std::make_shared<nexus::Paragraph>(nexus::StyledText("one"));
    nexus::ThinkBlock b1;
    b1.para = std::make_shared<nexus::Paragraph>(nexus::StyledText("two"));
    blocks.push_back(b0);
    blocks.push_back(b1);

    // Block 0's paragraph -> index 0, and ONLY block 0 flips ✓.
    CHECK(nexus::toggleThinkBlock(blocks, blocks[0].para) == 0);
    CHECK(blocks[0].expanded);
    CHECK(!blocks[1].expanded);

    // Block 1's paragraph -> index 1 ✓ (and block 0 stays as it was ✓).
    CHECK(nexus::toggleThinkBlock(blocks, blocks[1].para) == 1);
    CHECK(blocks[1].expanded);
    CHECK(blocks[0].expanded);

    // A SECOND toggle of block 0 collapses it again (the flag flips ✓).
    CHECK(nexus::toggleThinkBlock(blocks, blocks[0].para) == 0);
    CHECK(!blocks[0].expanded);
    CHECK(blocks[1].expanded);

    // An UNKNOWN paragraph -> -1 and NOTHING changes ✓.
    auto stranger = std::make_shared<nexus::Paragraph>(nexus::StyledText("x"));
    CHECK(nexus::toggleThinkBlock(blocks, stranger) == -1);
    CHECK(!blocks[0].expanded);
    CHECK(blocks[1].expanded);
  }

  if (failures) std::printf("think_disclosure: %d failure(s)\n", failures);
  else std::printf("think_disclosure: OK\n");
  return failures ? 1 : 0;
}
