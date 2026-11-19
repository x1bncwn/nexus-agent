// The per-target live state (the 2026-11-16 child-lane parity).
//
// THE CONTRACT THIS PINS (the final review's C1 — a blocker ✓): the park
// (collapseThinking) settles the segment the TARGET streamed ✓. The
// shared painters call the park from common code ✓, so the park MUST read
// and clear the CURRENT TARGET's text ✓ — reading the main's feed instead
// made a LANE's park clear the MAIN's live reasoning ✓ (the main lane's
// reasoning vanished mid-turn ✓ — the operator's live report ✓).
//
// Pure logic: no TUI, no network.
#include "../src/tui/paint_target.h"

#include <cstdio>
#include <string>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

int main() {
  // 1. Two targets' segment texts are INDEPENDENT ✓ — a lane's text and
  //    the main's text never share storage ✓.
  nexus::PaintLiveState mainLive;
  nexus::PaintLiveState laneLive;
  mainLive.reasoning = "the parent's reasoning";
  laneLive.reasoning = "the child's reasoning";
  CHECK(mainLive.reasoning != laneLive.reasoning);

  // 2. Taking ONE target's text leaves the OTHER untouched ✓ (the C1
  //    contract: a lane's park must not consume the main's reasoning ✓).
  const std::string taken = nexus::takeSegmentText(laneLive);
  CHECK(taken == "the child's reasoning");
  CHECK(laneLive.reasoning.empty());
  CHECK(mainLive.reasoning == "the parent's reasoning");

  // 3. Taking the main's text leaves it empty ✓ and is idempotent ✓ (a
  //    second take yields nothing ✓ — no stale text is parked ✓).
  const std::string takenMain = nexus::takeSegmentText(mainLive);
  CHECK(takenMain == "the parent's reasoning");
  CHECK(mainLive.reasoning.empty());
  CHECK(nexus::takeSegmentText(mainLive).empty());

  // 4. The live state carries the trio + the clock + the amortization ✓
  //    (the main's and the lane's are separate copies ✓).
  nexus::PaintLiveState a;
  nexus::PaintLiveState b;
  a.thinkHeaderPara = std::make_shared<nexustui::Paragraph>(nexustui::StyledText());
  CHECK(a.thinkHeaderPara != nullptr);
  CHECK(b.thinkHeaderPara == nullptr);
  CHECK(!a.liveConsumed && !b.liveConsumed);
  a.replyParkArmed = false;
  CHECK(b.replyParkArmed);
  a.reasonRenderedUpTo = "prefix";
  CHECK(b.reasonRenderedUpTo.empty());

  if (failures == 0) std::printf("paint_target: all passed\n");
  return failures == 0 ? 0 : 1;
}
