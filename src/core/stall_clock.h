#ifndef NEXUS_STALL_CLOCK_H
#define NEXUS_STALL_CLOCK_H

#include <algorithm>
#include <chrono>

namespace nexus {

/** The per-request stall clock: one silence budget, two readers.
 *
 *  curl's LOW_SPEED_TIME counts bytes off the wire, and the appdata
 *  watchdog counts THE SAME bytes: SseWriteCallback touches the clock on
 *  ANY byte off the wire (keepalives included) and foldSseEvent does NOT
 *  touch it at all — visible deltas are NOT what resets the window. Both
 *  guards start at the same arming instant and share the same budget
 *  (Provider::stallTimeoutS), so the math lives here once and the two
 *  guards can never drift apart.
 *
 *  The byte rule is deliberate (2026-09-26/27): NIM reasoning TTFB is
 *  minute-scale zero-byte silence, and the 08:20 kimi-k3 stall had
 *  provider keepalives defeating the low-speed guard — the window must
 *  reset on traffic, not on parsed content.
 *
 *  The state is per-STREAM, not per-process: a child's stream must never
 *  disarm or refresh its parent's watch.
 */
struct StallClock {
  long long budgetMs = 60000;                        // the silence budget
  std::chrono::steady_clock::time_point armedAt{};    // when the attempt went out
  std::chrono::steady_clock::time_point lastTouch{};  // the last byte/delta

  /// Start (or restart) the window with a fresh budget.
  void arm(long long budgetMs, std::chrono::steady_clock::time_point now) {
    this->budgetMs = budgetMs;
    armedAt = now;
    lastTouch = now;
  }

  /// The clock restarts its window — ANY byte off the wire counts.
  void touch(std::chrono::steady_clock::time_point now) { lastTouch = now; }

  /// Milliseconds since the last activity (the arming instant at worst).
  long long elapsedMs(std::chrono::steady_clock::time_point now) const {
    const auto last = std::max(armedAt, lastTouch);
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - last)
        .count();
  }

  /// Milliseconds left in the budget — floored at 1 so the reader never
  /// reports "expired" twice. An unarmed clock (budget 0) reads as the
  /// 60s default, the same fallback the readers carried before.
  long long remainingMs(std::chrono::steady_clock::time_point now) const {
    const long long budget = budgetMs > 0 ? budgetMs : 60000;
    const long long remain = budget - elapsedMs(now);
    return remain < 1 ? 1 : remain;
  }
};

}  // namespace nexus

#endif  // NEXUS_STALL_CLOCK_H
