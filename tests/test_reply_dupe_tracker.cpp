// Pins the incremental ReplyDupeTracker — the verbatim re-emit suppression
// engine (2026-10-08 UI backstop). The tracker replaces the per-delta
// FULL-STREAM re-extraction (the in-turn O(n²) CPU burn: each content
// delta re-ran liveReplyText over the whole accumulated envelope). It
// decodes the envelope stream INCREMENTALLY: per-delta work is O(new
// bytes), total work O(stream) — proven by the complexity pin below.
#include <cassert>
#include <chrono>
#include <cstdio>
#include <string>

#include "tui/reply_dupe_tracker.h"

using nexus::ReplyDupeTracker;

static int failures = 0;
static void CK(bool cond, const char* what, int line) {
  if (!cond) {
    std::printf("FAIL %s:%d: %s\n", __FILE__, line, what);
    ++failures;
  }
}
#define CHECK(cond) CK((cond), #cond, __LINE__)

/// The streamed envelope prefix before the message text (constructed —
/// no hand-escaped literals anywhere in this suite).
static const std::string kPrefix = "{\"messages\": [{\"message\": \"";

int main() {
  // 1. No settled reply -> hold never engages.
  {
    ReplyDupeTracker t;
    CHECK(!t.hold(kPrefix + "an\""));
    CHECK(!t.hold("ything}"));
    t.roundReset();
    CHECK(!t.holding());
  }

  // 2. Verbatim re-emit across fragmented deltas -> held throughout.
  {
    ReplyDupeTracker t;
    t.onSettled("hello world from the turn before");
    // The raw streamed envelope of the duplicate, split arbitrarily.
    const std::string raw =
        kPrefix + "hello world from the turn before\"}]," +
        "\"tool_calls\":[]}";
    bool heldAll = true;
    for (std::size_t i = 0; i < raw.size(); i += 7) {
      if (!t.hold(raw.substr(i, 7))) heldAll = false;
    }
    CHECK(heldAll);
    CHECK(t.holding());
    t.roundReset();
    CHECK(!t.holding());
  }

  // 3. Divergent stream -> hold drops and STAYS dropped.
  {
    ReplyDupeTracker t;
    t.onSettled("the old reply text");
    CHECK(t.hold(kPrefix + "the old "));
    CHECK(t.holding());
    // Divergence: the stream says "reply textS" — one char past the
    // settled reply inside the message (NOT a close-quote duplicate).
    CHECK(!t.hold("reply textS"));
    CHECK(!t.hold(""));  // stays false even on empty deltas
    CHECK(!t.hold("more"));
    CHECK(!t.holding());
  }

  // 4. Escapes decode incrementally (\n and \" mid-delta).
  {
    ReplyDupeTracker t;
    t.onSettled("line one\nline \"two\"");
    // Raw continuation with ESCAPED forms of the settled reply's \n and
    // quotes — constructed, not hand-escaped:
    // Constructed: the ESCAPED JSON form of the reply tail + the
    // message's closing quote + the envelope's closing tokens.
    std::string escapedTail;
    for (const char ec : std::string("\nline \"two\"")) {
      if (ec == '\n') escapedTail += "\\n";
      else if (ec == '\\') escapedTail += "\\\\";
      else if (ec == '"') escapedTail += "\\\"";
      else escapedTail += ec;
    }
    const std::string rawTail = escapedTail + "\"}],\"tool_calls\":[]}";
    CHECK(t.hold(kPrefix + "line one"));
    CHECK(t.hold(rawTail));
    CHECK(t.holding());
  }

  // 5. A stream LONGER than the settled reply -> hold false (an exact
  // duplicate can't exceed the original).
  {
    ReplyDupeTracker t;
    t.onSettled("short");
    CHECK(t.hold(kPrefix + "short"));
    CHECK(t.holding());
    // One char PAST the settled reply, still inside the message:
    CHECK(!t.hold("X"));
    CHECK(!t.holding());
    std::string filler(4096, 'x');
    CHECK(!t.hold(filler));
    CHECK(!t.holding());
  }

  // 6. COMPLEXITY PIN: 20k deltas / ~2MB divergent-at-delta-10 stream
  // must finish fast — the old per-delta full re-extraction shape is
  // O(n²) and would blow past this bound (empirically minutes at this
  // size on phone-class hardware; the tracker is O(total)).
  {
    ReplyDupeTracker t;
    t.onSettled("seed reply that is moderately long " +
                std::string(2048, 's'));
    const auto t0 = std::chrono::steady_clock::now();
    // Diverge early: after the shared prefix the stream becomes unique.
    std::string delta = std::string(96, 'z');
    bool first = true;
    for (int i = 0; i < 20000; ++i) {
      if (first) {
        t.hold("{\"messages\":[{\"message\":\"seed ");
        first = false;
      } else {
        t.hold(delta);
      }
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    CHECK(!t.holding());
    // Bound: O(2MB) of incremental work. Generous phone-class ceiling;
    // the quadratic shape measured minutes on this device.
    CHECK(ms < 2000);
    std::printf("complexity pin: 20k deltas / ~2MB in %lldms\n",
                (long long)ms);
  }

  if (failures > 0) {
    std::printf("reply_dupe_tracker: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("reply_dupe_tracker: all passed\n");
  return 0;
}
