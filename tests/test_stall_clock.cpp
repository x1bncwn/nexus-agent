/**
 * Unit tests for src/core/stall_clock.h — the per-request stall clock.
 *
 * Two zombie guards read one clock: curl's LOW_SPEED_TIME (bytes off the
 * wire) and the appdata watchdog (visible deltas). Both count from the same
 * arming instant and share one silence budget, so the math lives in one
 * place.
 */
#include "core/stall_clock.h"

#include <cassert>
#include <chrono>

int main() {
  using clk = std::chrono::steady_clock;
  const auto t0 = clk::time_point{};

  nexus::StallClock c;
  c.arm(60000, t0);
  assert(c.budgetMs == 60000);
  assert(c.elapsedMs(t0) == 0);
  assert(c.remainingMs(t0) == 60000);

  // A touch resets the silence window — keepalives defeat the byte counter,
  // so the clock must follow every byte, not every visible delta.
  const auto t1 = t0 + std::chrono::milliseconds(1000);
  c.touch(t1);
  assert(c.elapsedMs(t1) == 0);
  assert(c.elapsedMs(t0 + std::chrono::milliseconds(1500)) == 500);
  assert(c.remainingMs(t0 + std::chrono::milliseconds(1500)) == 59500);

  // The budget floors at 1ms so the reader never reports "expired" twice
  // (the dispatch loop compares against <= 1). The window runs from the LAST
  // touch, so this clock's budget ends at t0 + 1000 + 60000.
  const auto t2 = t0 + std::chrono::milliseconds(60001);
  assert(c.remainingMs(t2) == 999);

  // An untouched clock expires exactly one budget after it was armed.
  nexus::StallClock c2;
  c2.arm(60000, t0);
  assert(c2.remainingMs(t0 + std::chrono::milliseconds(60000)) == 1);
  assert(c2.remainingMs(t0 + std::chrono::milliseconds(60001)) == 1);

  // Re-arming starts a fresh window with a fresh budget.
  c.arm(120000, t2);
  assert(c.budgetMs == 120000);
  assert(c.elapsedMs(t2) == 0);
  assert(c.remainingMs(t2) == 120000);

  return 0;
}
