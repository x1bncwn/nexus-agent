#ifndef NEXUS_TUI_CONTEXT_GAUGE_H
#define NEXUS_TUI_CONTEXT_GAUGE_H

#include <cstdio>
#include <string>

namespace nexus {

/// The context gauge's painted section: the text and the pressure
/// percentage (the status bar keeps the COLOR rule — percent >= 80 is an
/// error, >= 50 a warning).
struct ContextGauge {
  std::string text;  ///< the painted section (leading/trailing spaces included)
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

/// The context gauge's text + percentage.
///
/// `used` is the FOCUSED VIEW's occupancy (the main's peak, or the focused
/// child lane's peak) and `maxContextTokens` its resolved window (0 =
/// unresolved — the gauge shows "?" instead of a fake percentage).
inline ContextGauge formatContextGauge(long long used,
                                        long long maxContextTokens) {
  ContextGauge gauge;
  int pct = maxContextTokens > 0 ? (int)(used * 100 / maxContextTokens) : 0;
  if (pct > 99) pct = 99;
  char ctx[96];
  if (maxContextTokens > 0)
    std::snprintf(ctx, sizeof(ctx), " %s/%s %d%% ", prettyTokens(used).c_str(),
                  prettyTokens(maxContextTokens).c_str(), pct);
  else
    std::snprintf(ctx, sizeof(ctx), " %s/? ", prettyTokens(used).c_str());
  gauge.text = ctx;
  gauge.percent = pct;
  return gauge;
}

}  // namespace nexus

#endif  // NEXUS_TUI_CONTEXT_GAUGE_H
