// The child lane's settled-body rule (the 2026-10-30 live lane battery):
// which text the lane paints (and records) as the child's FINAL row.
//
// Why: the child's reply STREAM carries the manual-envelope transport's
// raw envelope JSON — one envelope per round (the tool round + the final
// round). The lane accumulated those deltas verbatim, so the settled row
// painted (and RECORDED) the raw envelope pair instead of the child's
// answer — the self-seeding history shape the hygiene gate exists to keep
// out of the transcript. The engine's Settled event carries the DECODED
// body; that is the display source.
//
// Pure logic only (no TUI, no network): the header under test is a pure
// function over two strings.
#include "tui/child_lane_text.h"

#include <cassert>
#include <cstdio>
#include <string>

using nexus::childSettledBody;

int main() {
  // The raw accumulation the live battery showed in the child's lane:
  // the tool round's envelope followed by the final round's envelope.
  const std::string rawEnvelope =
      "{\"messages\": [], \"tool_calls\": [{\"id\": \"call_lane_bg\", "
      "\"name\": \"shell\", \"arguments\": \"{}\"}]}"
      "{\"messages\": [{\"message\": \"background child reply\"}], "
      "\"tool_calls\": []}";

  // 1) The decoded body wins over the raw streamed accumulation.
  {
    const std::string body =
        childSettledBody("background child reply", rawEnvelope);
    assert(body == "background child reply");
  }

  // 2) No decoded body (the engine settled with nothing): the streamed
  //    PROSE is the fallback.
  {
    const std::string body = childSettledBody("", "just prose");
    assert(body == "just prose");
  }

  // 3) No decoded body and the stream carried the raw ENVELOPE: nothing
  //    is displayed — the raw shape never reaches the transcript.
  {
    const std::string body = childSettledBody("", rawEnvelope);
    assert(body.empty());
  }

  // 4) Neither source: empty.
  {
    assert(childSettledBody("", "").empty());
  }

  std::printf("test_child_lane_text: all assertions passed\n");
  return 0;
}
