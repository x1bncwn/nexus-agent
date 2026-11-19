// The background job's OWNER resolution (2026-11-16).
//
// THE CONTRACT THIS PINS: a background job's settle event arrives on the
// PARENT's event path (one job registry for the whole process ✓) but the
// ROW it flips lives in the LAUNCHING view's target ✓ — the main's or a
// child lane's ✓ (the lane's tool rows go through the shared painters ✓,
// so the lane's target owns the lane's launch row ✓).
//
// The settle carries the job's id as structured data ✓ (never prose ✓) and
// the UI resolves the OWNING view by that id ✓ — the same "the transcript
// flips the row whose id matches" contract src/core/job_notice.h states ✓,
// extended from "the current view" to "the view that owns the row" ✓.
//
// Pure logic: no TUI, no network.
#ifndef NEXUS_TUI_JOB_OWNER_H
#define NEXUS_TUI_JOB_OWNER_H

#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace nexus {

/// A view's job-id → expandable-row-index map (the PaintTarget's jobRows
/// shape ✓ — kept as a template so this header stays free of the TUI's
/// widget types ✓).
using JobRowMap = std::map<std::string, std::size_t>;

/// One candidate view: its job-row map + the session id it belongs to.
struct JobOwnerCandidate {
  JobRowMap* rows = nullptr;
  const std::string* session = nullptr;
};

/// The view that owns a job's row.
struct JobOwner {
  /// The candidate's index in the search list (-1 = no owner ✓).
  int index = -1;
  /// The row's index in the owner's expandable list ✓ (0 when unknown ✓).
  std::size_t rowIndex = 0;
  /// The owning view's session id (nullptr when unknown ✓).
  const std::string* session = nullptr;
};

/// Find the view that owns the job's launch row ✓ — the FIRST candidate
/// whose map holds the id ✓.
///
/// WHY FIRST-MATCH: the job id is unique per registry ✓ (the registry
/// numbers its jobs "shell-1", "shell-2", … ✓), so at most ONE view can
/// hold it ✓ — the first match IS the owner ✓. The search order is the
/// main's target first, then the lanes ✓ (the main's jobs are the common
/// case ✓ and the main's map is the cheapest to check ✓).
///
/// Pure: no UI state, no globals ✓ — the caller passes the candidates it
/// owns ✓ (the UI thread builds them per settle ✓).
inline JobOwner findJobOwner(const std::vector<JobOwnerCandidate>& candidates,
                              const std::string& jobId) {
  JobOwner owner;
  if (jobId.empty()) return owner;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    const auto& c = candidates[i];
    if (!c.rows) continue;
    auto it = c.rows->find(jobId);
    if (it == c.rows->end()) continue;
    owner.index = (int)i;
    owner.rowIndex = it->second;
    owner.session = c.session;
    return owner;
  }
  return owner;
}

}  // namespace nexus

#endif  // NEXUS_TUI_JOB_OWNER_H
