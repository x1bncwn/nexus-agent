#ifndef NEXUS_MEMORY_CONDENSE_H
#define NEXUS_MEMORY_CONDENSE_H

/** @file memory_condense.h
 *  @brief The CONDENSE action shape ✓ — the decider's output vocabulary.
 *
 *  The condense pass is DETERMINISTIC ✓ (memory_condense_decide.h ✓):
 *  decideCondense emits DELETE-ONLY actions over the store's chain heads ✓
 *  and the apply path in memory_capture.cpp applies them under the
 *  deterministic guards ✓ (unknown-id drop, >50%-destructive whole-pass
 *  reject, the backup veto ✓). There is NO LLM call on this path ✓ and NO
 *  prompt/parse seam ✓.
 *
 *  The guards are the safety net ✓: deterministic code never deletes
 *  memory content on its own judgment ✓.
 */

#include <string>

namespace nexus {

/// One condense action ✓ — DELETE-ONLY ✓: the decider emits no other kind
/// ✓.
struct CondenseAction {
  std::string kind;    ///< "delete" ✓ (the decider's sole action ✓).
  std::string id;      ///< the record's content-addressed id ✓ (a chain
                       ///< head ✓ — the apply path resolves it ✓).
  std::string reason;  ///< the rule behind the delete ✓ (the audit trail ✓).
};

}  // namespace nexus

#endif  // NEXUS_MEMORY_CONDENSE_H
