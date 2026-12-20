// The background job's STRUCTURED notices (2026-11-13): the launch
// envelope's job id, and the settled row's line.
//
// The contract under test: the job's lifecycle rides as DATA end to end —
// nothing in the event path matches a message's prose (the operator's
// ruling, 2026-11-13).
#include "core/job_notice.h"
#include "core/tool_output.h"

#include <cstdio>
#include <string>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

int main() {
  // THE LAUNCH ENVELOPE: the id comes out of the structured envelope.
  {
    const std::string env =
        "{\"background\":true,\"job_id\":\"shell-1\",\"status\":\"running\","
        "\"message\":\"Background job shell-1 started\"}";
    CHECK(nexus::backgroundJobIdOf(env) == "shell-1");
  }

  // NOT a launch envelope: a foreground shell result carries no id.
  {
    const std::string env =
        "{\"exit_code\":0,\"stdout\":\"hi\",\"stderr\":\"\"}";
    CHECK(nexus::backgroundJobIdOf(env).empty());
  }

  // A plain-text result: no envelope, no id (never invented).
  {
    CHECK(nexus::backgroundJobIdOf("Error: nope").empty());
    CHECK(nexus::backgroundJobIdOf("").empty());
    CHECK(nexus::backgroundJobIdOf("[]").empty());
    CHECK(nexus::backgroundJobIdOf("null").empty());
  }

  // A malformed envelope: background:true but no id → no id (never a
  // guess, never a partial match).
  {
    CHECK(nexus::backgroundJobIdOf("{\"background\":true}").empty());
    CHECK(
        nexus::backgroundJobIdOf("{\"background\":true,\"job_id\":7}")
            .empty());
    CHECK(
        nexus::backgroundJobIdOf("{\"background\":false,\"job_id\":\"x\"}")
            .empty());
  }

  // THE SETTLED LINE: the completion names its OWN job, and carries the
  // reason when there is one.
  {
    CHECK(nexus::jobSettledLine("shell-1", "completed", "exit code: 0") ==
          "background job shell-1 — completed (exit code: 0)");
    CHECK(nexus::jobSettledLine("shell-2", "killed", "") ==
          "background job shell-2 — killed");
    CHECK(nexus::jobSettledLine("shell-3", "failed", "spawn failed") ==
          "background job shell-3 — failed (spawn failed)");
  }

  // THE BINARY GATE (2026-12-12, the I3 fix): the settle notice's tails are
  // gated — a BINARY tail becomes the honest marker ✓ (the raw bytes never
  // reach the provider ✓ — the 422 class ✓) and a TEXT tail rides verbatim
  // ✓ (the notice stays readable ✓).
  {
    std::string binary;
    for (int i = 0; i < 7; ++i) binary.push_back(static_cast<char>(0x01));
    const std::string gated = nexus::textOnlyOrBinaryMarker(binary);
    CHECK(gated.find("[binary output omitted") != std::string::npos);
    CHECK(gated.find(binary) == std::string::npos);
    CHECK(gated.find('\001') == std::string::npos);
    // The TEXT tail is untouched ✓.
    CHECK(nexus::textOnlyOrBinaryMarker("ordinary text") == "ordinary text");
    // An empty tail stays empty ✓ (no marker for nothing ✓).
    CHECK(nexus::textOnlyOrBinaryMarker("").empty());
  }

  if (failures == 0) std::printf("PASS: test_job_notice\n");
  return failures == 0 ? 0 : 1;
}
