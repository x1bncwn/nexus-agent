// The steer COALESCING (kimi-code parity, 2026-11-15).
//
// The operator's rapid Ctrl+S presses are ONE intent: a flood of separate
// user turns reorders the conversation and reads as spam to the model. The
// reference semantics: consecutive operator steers merge into ONE user
// message (the texts joined by "\n\n").
//
// A NOTICE (a job/subagent settle — the environment speaking) stays its
// own developer message and BREAKS the operator run: the environment's
// words must never be merged into the operator's.
//
// Thread-safety: pure functions over their arguments.
#ifndef NEXUS_STEER_COALESCE_H
#define NEXUS_STEER_COALESCE_H

#include <string>
#include <utility>
#include <vector>

namespace nexus {

/// One steer as it arrives: the text, whether it is a NOTICE (the
/// environment speaking), and the notice's UI label.
struct SteerInput {
  std::string text;
  bool notice = false;
  std::string label;
};

/// One coalesced steer group — one message on the wire.
struct SteerGroup {
  std::string text;
  bool notice = false;
  std::string label;
};

/// Coalesce a drained steer batch into the messages it becomes.
///
/// Consecutive OPERATOR steers merge into one group (the texts joined by
/// "\n\n"); a NOTICE is its own group and breaks the operator run.
inline std::vector<SteerGroup> coalesceSteers(
    const std::vector<SteerInput>& in) {
  std::vector<SteerGroup> out;
  out.reserve(in.size());
  for (const auto& s : in) {
    if (!s.notice && !out.empty() && !out.back().notice) {
      out.back().text += "\n\n";
      out.back().text += s.text;
      continue;
    }
    SteerGroup g;
    g.text = s.text;
    g.notice = s.notice;
    g.label = s.label;
    out.push_back(std::move(g));
  }
  return out;
}

}  // namespace nexus

#endif  // NEXUS_STEER_COALESCE_H
