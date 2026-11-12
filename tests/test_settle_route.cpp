// Settle-notice routing (2026-11-11): where a settle notice goes.
//
// The rule: a notice that arrives while a turn is LIVE steers INTO that
// turn (the model sees it at the next step boundary, before any prompt
// queued behind it — a queued turn may depend on the result). An idle agent
// gets the notice as the next prompt.
//
// Pure logic: the routing is a decision over two injected sinks, so no
// agent, model, or network is needed.

#include <cstdio>
#include <string>
#include <vector>

#include "settle_route.h"

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

namespace {

struct Routed {
  std::vector<std::string> steered;
  std::vector<std::string> prompted;
};

Routed route(bool turnLive, const std::string& notice) {
  Routed r;
  nexus::routeSettleNotice(
      turnLive, [&r](const std::string& s) { r.steered.push_back(s); },
      [&r](const std::string& s) { r.prompted.push_back(s); }, notice);
  return r;
}

}  // namespace

int main() {
  // A live turn: the notice JOINS the turn (steer), and the mailbox is
  // untouched — the notice must not queue behind other prompts.
  {
    Routed r = route(true, "[background job shell-1 finished]\nok");
    CHECK(r.steered.size() == 1);
    CHECK(r.prompted.empty());
    CHECK(r.steered.size() == 1 &&
          r.steered[0] == "[background job shell-1 finished]\nok");
  }

  // An idle agent: the notice becomes the next prompt (the pre-port
  // behavior — the mailbox).
  {
    Routed r = route(false, "[background job shell-2 finished]\nok");
    CHECK(r.prompted.size() == 1);
    CHECK(r.steered.empty());
    CHECK(r.prompted.size() == 1 &&
          r.prompted[0] == "[background job shell-2 finished]\nok");
  }

  // Exactly one sink fires, in both directions.
  {
    Routed live = route(true, "n");
    Routed idle = route(false, "n");
    CHECK(live.steered.size() + live.prompted.size() == 1);
    CHECK(idle.steered.size() + idle.prompted.size() == 1);
  }

  // The notice text rides verbatim (no reformatting, no truncation here).
  {
    const std::string body = "status: completed\n[output truncated; full "
                             "output: /tmp/spill]\nuse job_output to stream "
                             "more.";
    Routed r = route(true, body);
    CHECK(r.steered.size() == 1 && r.steered[0] == body);
  }

  if (failures == 0) std::printf("OK test_settle_route\n");
  return failures == 0 ? 0 : 1;
}
