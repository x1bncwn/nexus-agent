// LaneInput: the input line's MODE in the focused view.
//
// The operator's 2026-11-22 ruling: the input line is READ-ONLY while a
// child lane is focused — we cannot prompt a subagent directly. The
// decision is PURE so it can be pinned without a terminal: the mode, the
// two placeholder strings, and the parent's draft (stashed on the way in,
// restored on the way back — the draft is NEVER lost).
#include <cstdio>
#include <string>

#include "tui/lane_input.h"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

int main() {
  // --- the MODE: a focused lane is read-only; the main is editable ------
  CHECK(nexus::inputModeFor(false) == nexus::InputMode::Editable);
  CHECK(nexus::inputModeFor(true) == nexus::InputMode::ReadOnly);

  // --- the PLACEHOLDERS: distinct, and the read-only one says so ------
  const char* editable = nexus::inputPlaceholder(nexus::InputMode::Editable);
  const char* readOnly = nexus::inputPlaceholder(nexus::InputMode::ReadOnly);
  // Typed ✓ — the placeholders are DISTINCT ✓ and both NON-EMPTY ✓.
  // The read-only placeholder's WORDING ("read-only") is the product's ✓
  // never pinned ✓ (degraded per the categorical rule — a typed
  // placeholder-vocabulary channel would restore it, flagged in the audit
  // plan ✓).
  CHECK(std::string(editable) != std::string(readOnly));
  CHECK(!std::string(readOnly).empty());
  CHECK(!std::string(editable).empty());

  // --- the DRAFT: stashed on the way in, restored on the way back -------
  {
    nexus::InputDraft draft;
    CHECK(draft.saved().empty());
    draft.stash("the parent's half-typed prompt");
    CHECK(draft.saved() == "the parent's half-typed prompt");
    // A second stash replaces the first (the latest draft wins).
    draft.stash("a newer draft");
    CHECK(draft.saved() == "a newer draft");
    draft.clear();
    CHECK(draft.saved().empty());
  }

  // --- the DRAFT: an empty stash is still a stash (the restore is a
  //     restore, not a leftover) ----------------------------------------
  {
    nexus::InputDraft draft;
    draft.stash("");
    CHECK(draft.saved().empty());
    draft.clear();
    CHECK(draft.saved().empty());
  }

  if (failures == 0) std::printf("lane_input: ALL PASS\n");
  return failures == 0 ? 0 : 1;
}
