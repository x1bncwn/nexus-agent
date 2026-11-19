// The steer COALESCING (kimi-code parity, 2026-11-15). Pure logic — no
// network, no TUI.
//
// The operator's rapid Ctrl+S presses are ONE intent: consecutive operator
// steers merge into ONE user message (the texts joined by "\n\n"). A NOTICE
// (a job/subagent settle — the environment speaking) stays its own
// developer message and BREAKS the operator run.
#include "../src/core/steer_coalesce.h"

#include <cstdio>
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

namespace {

using nexus::SteerInput;

void test_single_operator_steer() {
  const auto g = nexus::coalesceSteers({{"do the thing", false, ""}});
  CHECK(g.size() == 1);
  CHECK(g[0].text == "do the thing");
  CHECK(!g[0].notice);
}

void test_consecutive_operator_steers_merge() {
  const auto g = nexus::coalesceSteers({
      {"first", false, ""},
      {"second", false, ""},
      {"third", false, ""},
  });
  CHECK(g.size() == 1);
  CHECK(g[0].text == "first\n\nsecond\n\nthird");
}

void test_notice_breaks_the_operator_run() {
  const auto g = nexus::coalesceSteers({
      {"before", false, ""},
      {"[job done]", true, "background job completed"},
      {"after", false, ""},
  });
  CHECK(g.size() == 3);
  CHECK(g[0].text == "before");
  CHECK(g[0].notice == false);
  CHECK(g[1].notice == true);
  CHECK(g[1].label == "background job completed");
  CHECK(g[2].text == "after");
  CHECK(g[2].notice == false);
}

void test_notices_never_merge() {
  const auto g = nexus::coalesceSteers({
      {"n1", true, "one"},
      {"n2", true, "two"},
  });
  CHECK(g.size() == 2);
  CHECK(g[0].label == "one");
  CHECK(g[1].label == "two");
}

void test_operator_run_around_notices_merges_per_run() {
  const auto g = nexus::coalesceSteers({
      {"a", false, ""},
      {"b", false, ""},
      {"n", true, "notice"},
      {"c", false, ""},
      {"d", false, ""},
  });
  CHECK(g.size() == 3);
  CHECK(g[0].text == "a\n\nb");
  CHECK(g[1].notice);
  CHECK(g[2].text == "c\n\nd");
}

void test_empty_batch() {
  const auto g = nexus::coalesceSteers({});
  CHECK(g.empty());
}

}  // namespace

int main() {
  test_single_operator_steer();
  test_consecutive_operator_steers_merge();
  test_notice_breaks_the_operator_run();
  test_notices_never_merge();
  test_operator_run_around_notices_merges_per_run();
  test_empty_batch();
  if (failures > 0) {
    std::printf("steer_coalesce: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("steer_coalesce: all passed\n");
  return 0;
}
