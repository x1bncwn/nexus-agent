#ifndef NEXUS_TUI_CONTEXT_GAUGE_H
#define NEXUS_TUI_CONTEXT_GAUGE_H

#include <cstdio>
#include <string>

namespace nexus {

/// The context gauge's painted section: the text and the pressure
/// percentage (the status bar keeps the COLOR rule — percent >= 80 is an
/// error, >= 50 a warning).
struct ContextGauge {
  std::string text;  ///< the painted section (the LEADING space is part of
                     ///< it; there is NO trailing space — the operator's
                     ///< 2026-11-21 ruling: the gauge sits flush against
                     ///< its separator)
  int percent = 0;   ///< the pressure percentage (0 when the window is unknown)
};

/// The compact token counter: one decimal, no trailing ".0", no fp garbage
/// (21.500000K -> 21.5K). Rounds to nearest 0.1K. 1M+ -> "1.5M".
inline std::string prettyTokens(long long n) {
  if (n >= 1000000) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.1fM", n / 1000000.0);
    std::string s = buf;
    auto dot = s.find('.');
    if (dot != std::string::npos && s.substr(dot) == ".0M")
      s = s.substr(0, dot) + "M";
    return s;
  }
  if (n < 1000) return std::to_string(n);
  double k = n / 1000.0;
  char buf[24];
  std::snprintf(buf, sizeof(buf), "%.1fK", k);
  std::string s = buf;
  auto dot = s.find('.');
  if (dot != std::string::npos && s.substr(dot) == ".0K")
    s = s.substr(0, dot) + "K";
  return s;
}

/// The gauge's numbers for one view: its occupancy (the last response's full
/// context total — opencode `contextUsage()` parity) and its resolved window
/// (0 = unresolved).
struct GaugeNumbers {
  long long used = 0;
  long long maxContextTokens = 0;
};

/// The context gauge's text + percentage.
///
/// `used` is the FOCUSED VIEW's occupancy (the main's last response total, or
/// the focused child lane's) and `maxContextTokens` its resolved window (0 =
/// unresolved — the gauge shows "?" instead of a fake percentage).
inline ContextGauge formatContextGauge(long long used,
                                        long long maxContextTokens) {
  ContextGauge gauge;
  int pct = maxContextTokens > 0 ? (int)(used * 100 / maxContextTokens) : 0;
  if (pct > 99) pct = 99;
  char ctx[96];
  // The LEADING space keeps the gauge one cell off its "│" separator; the
  // TRAILING space is GONE (the operator's 2026-11-21 ruling: the gauge
  // sits as far right as it can go — flush against its separator — and the
  // dead pad cell pushed the whole right cluster one cell left).
  if (maxContextTokens > 0)
    std::snprintf(ctx, sizeof(ctx), " %s/%s %d%%", prettyTokens(used).c_str(),
                  prettyTokens(maxContextTokens).c_str(), pct);
  else
    std::snprintf(ctx, sizeof(ctx), " %s/?", prettyTokens(used).c_str());
  gauge.text = ctx;
  gauge.percent = pct;
  return gauge;
}

/// The gauge for the FOCUSED VIEW (the 2026-11-20 lane view): the focused
/// lane's own numbers when a lane is focused, the parent's otherwise.
///
/// The rule is PURE so it can be pinned without a terminal: a focused lane
/// NEVER shows the parent's occupancy (the live proof caught the stale
/// bar — the gauge is repainted on the focus change ✓ — and this helper
/// pins WHICH numbers the repaint reads ✓).
///
/// A focused lane with no usage yet reads "0/?" (honest — the lane's
/// occupancy is unknown), never the parent's.
inline ContextGauge formatFocusedGauge(bool laneFocused,
                                        const GaugeNumbers& parent,
                                        const GaugeNumbers& lane) {
  const GaugeNumbers& n = laneFocused ? lane : parent;
  return formatContextGauge(n.used, n.maxContextTokens);
}

}  // namespace nexus

#endif  // NEXUS_TUI_CONTEXT_GAUGE_H
