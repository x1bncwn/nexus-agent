#ifndef CPU_PROBE_H
#define CPU_PROBE_H

// Zero-cost-when-off CPU probes for the render path.
//
// Enable with NEXUS_CPU_PROBE=1 in the environment. The value must be
// non-empty and not "0": an exported EMPTY variable (or "0") means OFF,
// so a CTest entry can force the disabled mode without unsetting the
// variable.
//
// THE ZERO-COST CONTRACT (pinned by tests/test_cpu_probe.cpp): when the
// probe is OFF, a ScopeProbe does NOTHING — no clock read, no string
// copy, no map write. The scope's name is a BORROWED const char* (every
// call site passes a string literal), so the disabled path allocates
// nothing at all. The work counter (workCount()) makes the contract
// observable: it advances exactly once per ACTIVE scope, so "off" is
// provable rather than assumed.
//
// Threading: the stats map is guarded by statsMutex(). The call sites
// live on the render/UI thread, but flushProbes() may be called from a
// turn-end handler, so the lock is cheap insurance. The disabled path
// never touches the lock.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>

#include "core/logger.hpp"

namespace cpu_probe {

/// The env gate: ON iff NEXUS_CPU_PROBE is set to a non-empty value that
/// is not "0". Read once (the probe's mode cannot change mid-process).
inline bool enabled() {
  static const bool v = [] {
    const char* raw = std::getenv("NEXUS_CPU_PROBE");
    if (!raw || raw[0] == '\0') return false;
    if (raw[0] == '0' && raw[1] == '\0') return false;
    return true;
  }();
  return v;
}

using Clock = std::chrono::steady_clock;
using US = std::chrono::microseconds;

struct Stat {
  uint64_t total_us = 0;
  uint64_t count = 0;
};

inline std::map<std::string, Stat>& stats() {
  static std::map<std::string, Stat> s;
  return s;
}

/// The lock that guards stats(). Exposed so callers that inspect the map
/// outside the probe's own helpers can hold it.
inline std::mutex& statsMutex() {
  static std::mutex m;
  return m;
}

/// The named GAUGES — values (not timings) sampled at flush time. The
/// transcript's part count belongs here: the window walk's cost scales
/// with it, so a per-call timing is meaningless without it. Disabled: a
/// no-op (the map stays empty, nothing is allocated).
inline std::map<std::string, long long>& gauges() {
  static std::map<std::string, long long> g;
  return g;
}

/// Sample a gauge (a value, not a timing). Disabled: a no-op.
inline void setGauge(const char* name, long long value) {
  if (!enabled()) return;
  std::lock_guard<std::mutex> lock(statsMutex());
  gauges()[name] = value;
}

/// The last sampled value of a gauge (0 when unset).
inline long long gauge(const char* name) {
  std::lock_guard<std::mutex> lock(statsMutex());
  const auto it = gauges().find(name);
  return it == gauges().end() ? 0 : it->second;
}

/// The work counter: one increment per ACTIVE scope (i.e. per clock read).
/// Stays at zero forever when the probe is disabled — the observable proof
/// of the zero-cost contract.
inline std::atomic<uint64_t>& workCounter() {
  static std::atomic<uint64_t> n{0};
  return n;
}

/// The work count, read-only. See workCounter().
inline uint64_t workCount() {
  return workCounter().load(std::memory_order_relaxed);
}

class ScopeProbe {
 public:
  /// The name is BORROWED (the call sites pass string literals): the
  /// disabled path must not copy it.
  explicit ScopeProbe(const char* name) : name_(name), active_(enabled()) {
    if (!active_) return;
    workCounter().fetch_add(1, std::memory_order_relaxed);
    t0_ = Clock::now();
  }

  ~ScopeProbe() {
    if (!active_) return;
    const auto us = static_cast<uint64_t>(
        std::chrono::duration_cast<US>(Clock::now() - t0_).count());
    std::lock_guard<std::mutex> lock(statsMutex());
    auto& st = stats()[name_];
    st.total_us += us;
    st.count += 1;
  }

 private:
  const char* name_ = nullptr;
  Clock::time_point t0_{};
  bool active_ = false;
};

/// Write the accumulated per-name totals (and the sampled gauges) to the
/// per-run log and clear them. A no-op when the probe is disabled or
/// nothing was recorded.
inline void flushProbes(const char* module = "cpu_probe") {
  if (!enabled()) return;
  std::string msg;
  std::string gaugeMsg;
  {
    std::lock_guard<std::mutex> lock(statsMutex());
    auto& s = stats();
    if (!s.empty()) {
      msg = "CPU_PROBE ";
      bool first = true;
      for (auto& kv : s) {
        if (!first) msg += " | ";
        first = false;
        msg += kv.first + "=" + std::to_string(kv.second.total_us) + "us/" +
               std::to_string(kv.second.count) + "x";
      }
      s.clear();
    }
    auto& g = gauges();
    if (!g.empty()) {
      gaugeMsg = "CPU_GAUGE ";
      bool first = true;
      for (auto& kv : g) {
        if (!first) gaugeMsg += " | ";
        first = false;
        gaugeMsg += kv.first + "=" + std::to_string(kv.second);
      }
      g.clear();
    }
  }
  // Log outside the lock: Logger has its own mutex, and a log write
  // must never block a probe scope.
  if (!msg.empty()) Logger::log(msg, Logger::INFO, module);
  if (!gaugeMsg.empty()) Logger::log(gaugeMsg, Logger::INFO, module);
}

}  // namespace cpu_probe

#endif  // CPU_PROBE_H
