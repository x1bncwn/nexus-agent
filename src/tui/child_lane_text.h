#ifndef NEXUS_CHILD_LANE_TEXT_H
#define NEXUS_CHILD_LANE_TEXT_H

/// The child lane's settled-body rule (the 2026-10-30 live lane battery):
/// which text the lane paints (and records) as the child's FINAL row.
///
/// Why: the child's reply STREAM carries the manual-envelope transport's
/// raw envelope JSON — one envelope per round (the tool round + the final
/// round). The lane accumulated those deltas verbatim, so the settled row
/// painted (and RECORDED) the raw envelope pair instead of the child's
/// answer — the self-seeding history shape the hygiene gate exists to keep
/// out of the transcript. The engine's Settled event carries the DECODED
/// body; that is the display source.
///
/// Contract: header-only, pure, no I/O — the unit test pins it standalone.

#include <string>

namespace nexus {

/// The child's settled body: the engine's DECODED text when it has one,
/// else the streamed text when that is PROSE (not an envelope shape),
/// else EMPTY (nothing is displayed — the raw envelope never reaches the
/// transcript).
///
/// `decoded` is the Settled event's text (the engine already decoded the
/// envelope); `streamed` is the lane's accumulated reply deltas.
inline std::string childSettledBody(const std::string& decoded,
                                    const std::string& streamed) {
  if (!decoded.empty()) return decoded;
  // The streamed fallback is safe only when it is NOT envelope-shaped:
  // a brace-rooted stream is the manual-envelope transport's raw shape.
  const std::size_t b = streamed.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  if (streamed[b] == '{') return "";
  return streamed;
}

}  // namespace nexus

#endif  // NEXUS_CHILD_LANE_TEXT_H
