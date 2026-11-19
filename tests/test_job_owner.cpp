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
#include "tui/job_owner.h"

#include <cstdio>
#include <map>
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

int main() {
  const std::string mainSession = "s-20261116-120000";
  const std::string laneA = "s-20261116-120000-sub-1";
  const std::string laneB = "s-20261116-120000-sub-2";

  // The three views: the main's target + the two lanes' targets.
  nexus::JobRowMap mainRows;
  nexus::JobRowMap laneARows;
  nexus::JobRowMap laneBRows;
  mainRows["shell-1"] = 0;   // the main's own background job
  laneBRows["shell-2"] = 3;  // a job launched INSIDE the beta child
  laneARows["shell-3"] = 5;  // a job launched INSIDE the alpha child

  std::vector<std::string> sessions{mainSession, laneA, laneB};
  std::vector<nexus::JobRowMap*> maps{&mainRows, &laneARows, &laneBRows};
  std::vector<nexus::JobOwnerCandidate> candidates;
  for (std::size_t i = 0; i < sessions.size(); ++i)
    candidates.push_back({maps[i], &sessions[i]});

  // 1. THE MAIN'S OWN JOB → the main's view ✓ (the existing behavior ✓).
  {
    const auto owner = nexus::findJobOwner(candidates, "shell-1");
    CHECK(owner.index == 0);
    CHECK(owner.rowIndex == 0);
    CHECK(owner.session != nullptr && *owner.session == mainSession);
  }

  // 2. A CHILD'S JOB → the child's LANE ✓ (the gap the 2026-11-16 review
  //    found ✓ — the flip used to look in the MAIN's map only ✓).
  {
    const auto owner = nexus::findJobOwner(candidates, "shell-2");
    CHECK(owner.index == 2);
    CHECK(owner.rowIndex == 3);
    CHECK(owner.session != nullptr && *owner.session == laneB);
  }

  // 3. AN UNKNOWN JOB → NO owner ✓ (no flip ✓ — the row is not on screen ✓
  //    — a session switch dropped it ✓). The settle is then skipped ✓.
  {
    const auto owner = nexus::findJobOwner(candidates, "shell-99");
    CHECK(owner.index < 0);
    CHECK(owner.session == nullptr);
  }

  // 4. AN EMPTY ID → NO owner ✓ (a malformed event never flips a row ✓).
  {
    const auto owner = nexus::findJobOwner(candidates, "");
    CHECK(owner.index < 0);
  }

  // 5. NO CANDIDATES → NO owner ✓ (the main's target always exists ✓, but
  //    the helper must not assume it ✓).
  {
    const auto owner = nexus::findJobOwner({}, "shell-1");
    CHECK(owner.index < 0);
  }

  // 6. A CANDIDATE WITH A NULL MAP IS SKIPPED ✓ (a defensive path ✓).
  //    The null candidate (index 0) is skipped and the search CONTINUES
  //    ✓ — the alpha lane owns "shell-3" ✓, so the owner is candidate 1 ✓.
  {
    std::vector<nexus::JobOwnerCandidate> withNull;
    withNull.push_back({nullptr, &mainSession});
    withNull.push_back({&laneARows, &laneA});
    const auto owner = nexus::findJobOwner(withNull, "shell-3");
    CHECK(owner.index == 1);
    CHECK(owner.rowIndex == 5);
    CHECK(owner.session != nullptr && *owner.session == laneA);
  }

  // 7. DETERMINISM ✓ — the same inputs resolve the same way ✓ (the UI
  //    resolves on every settle ✓ — no hidden state ✓).
  {
    const auto a = nexus::findJobOwner(candidates, "shell-2");
    const auto b = nexus::findJobOwner(candidates, "shell-2");
    CHECK(a.index == b.index);
    CHECK(a.rowIndex == b.rowIndex);
  }

  if (failures == 0) std::printf("PASS: test_job_owner\n");
  return failures == 0 ? 0 : 1;
}
