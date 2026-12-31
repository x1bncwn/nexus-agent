// The memory CAPTURE — the distiller's trigger + its watermark (the spec
// §5). The fact EXTRACTION itself is deterministic and lives in
// src/core/memory_extract.h ✓ (tests/test_memory_extract.cpp ✓); the
// end-to-end distill pass is pinned by tests/test_memory_condense_apply.cpp
// ✓.
//
// WHAT THIS PINS:
//   1. THE TRIGGER — every ≥5K tokens of growth AND 3 tool calls since the
//      watermark.
//   2. THE WATERMARK — the LOG IS THE WATERMARK: the last distill event's
//      covered seq. There is no second ledger to keep in sync.
//
// Pure logic: no DB, no network, no thread.
#include "../src/core/memory_capture.h"

#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

using nexus::SessionEvent;

static SessionEvent ev(long long seq, const std::string& type,
                       const std::string& data) {
  SessionEvent e;
  e.seq = seq;
  e.type = type;
  e.data = data;
  return e;
}

static std::string userMsg(const std::string& text) {
  return "{\"surfaceOp\":\"append\",\"role\":\"user\",\"message\":{\"content\":\"" +
         text + "\"}}";
}

static std::string toolCall(const std::string& name,
                            const std::string& args) {
  return "{\"turn\":1,\"step\":1,\"callId\":\"c1\",\"name\":\"" + name +
         "\",\"arguments\":\"" + args + "\"}";
}

int main() {
  using namespace nexus;

  // 1. THE WATERMARK ✓ — the log IS the watermark ✓ (the last distill
  //    event's covered seq ✓). No distill event → 0 ✓.
  {
    std::vector<SessionEvent> events;
    events.push_back(ev(1, "user/message", userMsg("hello")));
    events.push_back(ev(2, "memory/distill", "{\"coversSeq\":1,\"records\":2}"));
    events.push_back(ev(3, "user/message", userMsg("more")));
    events.push_back(ev(4, "memory/distill", "{\"coversSeq\":3,\"records\":1}"));
    CHECK(distillWatermark(events) == 3);
    CHECK(distillWatermark({}) == 0);
    // A garbage payload does not move the watermark ✓ (a corrupt event
    // must not rewind the capture to 0 — that would re-distill everything ✓).
    std::vector<SessionEvent> junk;
    junk.push_back(ev(1, "memory/distill", "not json"));
    CHECK(distillWatermark(junk) == 0);
  }

  // 2. THE GROWTH ✓ — only the events AFTER the watermark count ✓.
  {
    std::vector<SessionEvent> events;
    events.push_back(ev(1, "user/message", userMsg("old")));
    events.push_back(ev(2, "tool/call", toolCall("shell", "{}")));
    events.push_back(ev(3, "user/message", userMsg("new")));
    events.push_back(ev(4, "tool/call", toolCall("read_file", "{}")));
    events.push_back(ev(5, "tool/call", toolCall("grep", "{}")));
    const auto growth = captureGrowth(events, /*watermark=*/2);
    CHECK(growth.toolCalls == 2);       // the call at seq 2 is excluded ✓
    CHECK(growth.lastSeq == 5);         // the newest event ✓
    CHECK(growth.tokens > 0);
    // The watermark itself (seq 2) is EXCLUDED — fromSeq is inclusive, so
    // the caller must pass watermark+1 ✓ (the growth helper takes the
    // exclusive watermark and does the +1 itself ✓).
    const auto all = captureGrowth(events, /*watermark=*/0);
    CHECK(all.toolCalls == 3);
  }

  // 3. THE TRIGGER ✓ — ≥5K tokens AND ≥3 tool calls ✓. Either one alone is
  //    NOT enough ✓.
  {
    CaptureTrigger trigger;  // 5000 tokens + 3 tool calls ✓
    CaptureGrowth g;
    g.tokens = 6000;
    g.toolCalls = 3;
    CHECK(shouldDistill(g, trigger));
    g.toolCalls = 2;
    CHECK(!shouldDistill(g, trigger));   // too few tool calls ✓
    g.toolCalls = 3;
    g.tokens = 4999;
    CHECK(!shouldDistill(g, trigger));   // too few tokens ✓
    g.tokens = 5000;
    CHECK(shouldDistill(g, trigger));
  }

  // --- CONDENSE GATE (G1 Task 2 — the pure seam ✓) ------------------------
  // The deterministic scheduling gate: time + accumulation + kill switch.
  // This pins the SCHEDULING arithmetic ✓.
  {
    const long long kHour = 1000LL * 60LL * 60LL;
    const long long now = 1798000000000LL;  // a fixed point ✓
    nexus::CondensePolicy p;  // the defaults ✓: on, 24h, 16 records ✓
    // A FRESH store never fires ✓ (0 records < 16 — the first condense
    // waits for real accumulation ✓).
    CHECK(!nexus::condenseGateOpen(now, 0, 0, p));
    // A fresh store WITH real accumulation opens ✓ (never-run treats the
    // WHOLE store as "since" ✓).
    CHECK(nexus::condenseGateOpen(now, 0, 16, p));
    // 25h + 16 records → OPEN ✓.
    CHECK(nexus::condenseGateOpen(now, now - 25 * kHour, 16, p));
    // 1h → CLOSED regardless of the count ✓ (the time gate).
    CHECK(!nexus::condenseGateOpen(now, now - 1 * kHour, 100, p));
    // The KILL SWITCH off → CLOSED with everything else satisfied ✓.
    nexus::CondensePolicy off = p;
    off.enabled = false;
    CHECK(!nexus::condenseGateOpen(now, now - 25 * kHour, 100, off));
    // The thresholds' boundaries ✓: 15 CLOSED / 16 OPEN ✓; exactly 24h
    // OPEN / 23h CLOSED ✓ (the >= semantics ✓).
    CHECK(!nexus::condenseGateOpen(now, now - 25 * kHour, 15, p));
    CHECK(nexus::condenseGateOpen(now, now - 25 * kHour, 16, p));
    CHECK(nexus::condenseGateOpen(now, now - 24 * kHour, 16, p));
    CHECK(!nexus::condenseGateOpen(now, now - 23 * kHour, 16, p));
    // The accumulation is measured SINCE the last run ✓ — zero new
    // records never fires however old the watermark is ✓.
    CHECK(!nexus::condenseGateOpen(now, now - 25 * kHour, 0, p));
  }

  if (failures == 0) std::printf("memory_capture: all passed\n");
  return failures == 0 ? 0 : 1;
}
