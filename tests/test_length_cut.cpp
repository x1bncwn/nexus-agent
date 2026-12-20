// Unit tests for src/core/length_cut.h — the length-cut exhaustion
// contract (2026-10-19 plan A.3, step 3): a finish_reason=="length" cut
// (or a stream that died before [DONE]) past the continuation budget is
// surfaced honestly, never silently accepted. Pure logic, no JSON library,
// no client state — pins standalone like test_envelope_text.cpp.
#include "length_cut.h"

#include <cstdio>
#include <string>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

// ---- 1. the exhaustion gate --------------------------------------------------
void test_exhaustion_gate() {
  // Exhausted: a cut at/after the default budget of 3.
  CHECK(nexus::lengthCutExhausted("length", false, 3));
  CHECK(nexus::lengthCutExhausted("length", false, 4));
  CHECK(nexus::lengthCutExhausted("length", false, 100));
  // The no-terminal stream cut (died before [DONE]) counts as a cut too.
  CHECK(nexus::lengthCutExhausted("", true, 3));
  CHECK(nexus::lengthCutExhausted("stop", true, 5));  // cut flag dominates

  // NOT exhausted: budget not yet spent — the engine still auto-continues.
  CHECK(!nexus::lengthCutExhausted("length", false, 0));
  CHECK(!nexus::lengthCutExhausted("length", false, 1));
  CHECK(!nexus::lengthCutExhausted("length", false, 2));
  CHECK(!nexus::lengthCutExhausted("", true, 2));

  // No cut at all: never exhausted regardless of the counter.
  CHECK(!nexus::lengthCutExhausted("stop", false, 3));
  CHECK(!nexus::lengthCutExhausted("", false, 9));
  CHECK(!nexus::lengthCutExhausted("content_filter", false, 9));

  // Custom budget seam (the engine's bound is data, not hardcoded here).
  CHECK(nexus::lengthCutExhausted("length", false, 2, 2));
  CHECK(!nexus::lengthCutExhausted("length", false, 1, 2));
}

// ---- 2. the honest message ----------------------------------------------------
void test_message() {
  const std::string msg = nexus::lengthCutExhaustedMessage(3);
  // States the true cause and the fix.
  CHECK(msg.find("max_tokens") != std::string::npos);
  CHECK(msg.find("inference.max_tokens") != std::string::npos);
  // States the spent continuation count.
  CHECK(msg.find("after 3 in-turn continuations") != std::string::npos);
  // States the consequence — the text may be incomplete (the honesty).
  CHECK(msg.find("incomplete") != std::string::npos);
  // The count is formattable for any budget.
  CHECK(nexus::lengthCutExhaustedMessage(0).find("after 0") !=
        std::string::npos);
  CHECK(nexus::lengthCutExhaustedMessage(12).find("after 12") !=
        std::string::npos);
}

}  // namespace

int main() {
  test_exhaustion_gate();
  test_message();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_length_cut\n",
                 g_failures);
    return 1;
  }
  std::printf("PASS: test_length_cut (2 suites)\n");
  return 0;
}
