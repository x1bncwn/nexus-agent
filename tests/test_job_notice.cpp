// The background job's STRUCTURED notices (2026-11-13): the launch
// envelope's job id, and the settled row's line.
//
// The contract under test: the job's lifecycle rides as DATA end to end —
// nothing in the event path matches a message's prose (the operator's
// ruling, 2026-11-13).
#include "core/job_notice.h"
#include "core/json_util.h"
#include "core/tool_output.h"

#include <algorithm>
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
    // FIXTURE-INPUT FIDELITY ✓ (the operator's policy addition,
    // 2026-12-27): the id the parser returns against the SAME envelope's
    // job_id member parsed INDEPENDENTLY ✓ — runtime-vs-runtime, no
    // literal pin ✓.
    rapidjson::Document expect;
    CHECK(nexus::parseJsonObject(env, expect));
    CHECK(expect.IsObject() && expect.HasMember("job_id") &&
          expect["job_id"].IsString());
    const std::string expectId(expect["job_id"].GetString(),
                               expect["job_id"].GetStringLength());
    CHECK(!expectId.empty());
    CHECK(nexus::backgroundJobIdOf(env) == expectId);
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

  // THE SETTLED LINE: every outcome produces a line (non-empty ✓) —
  // the wording is the product's, never a pin ✓ (the governing rule).
  {
    CHECK(!nexus::jobSettledLine("shell-1", "completed", "exit code: 0").empty());
    CHECK(!nexus::jobSettledLine("shell-2", "killed", "").empty());
    CHECK(!nexus::jobSettledLine("shell-3", "failed", "spawn failed").empty());
  }

  // THE BINARY GATE (2026-12-12, the I3 fix): the settle notice's tails are
  // gated — a BINARY tail becomes the honest marker ✓ (the raw bytes never
  // reach the provider ✓ — the 422 class ✓) and a TEXT tail rides verbatim
  // ✓ (the notice stays readable ✓).
  {
    std::string binary;
    for (int i = 0; i < 7; ++i) binary.push_back(static_cast<char>(0x01));
    const std::string gated = nexus::textOnlyOrBinaryMarker(binary);
    // Typed facts ✓ (the governing rule): the gate's output is
    // non-empty, VALID UTF-8 ✓ (a product property — text-safe ✓) and
    // carries NO C0 control bytes ✓ (a format-invariant scan — the 0x01
    // fixture cannot ride ✓).
    CHECK(!gated.empty());
    CHECK(nexus::tool_output_detail::isValidUtf8(gated));
    CHECK(std::none_of(gated.begin(), gated.end(), [](char c) {
      const unsigned char u = static_cast<unsigned char>(c);
      return u < 0x20 && c != '\n' && c != '\t';
    }));
    // The TEXT tail passes through ✓ — its SIZE is preserved ✓ numeric
    // (a marker replacement would differ ✓) and stays valid UTF-8 ✓.
    const std::string textIn = "ordinary text";
    const std::string textOut = nexus::textOnlyOrBinaryMarker(textIn);
    CHECK(textOut.size() == textIn.size());
    CHECK(nexus::tool_output_detail::isValidUtf8(textOut));
    // An empty tail stays empty ✓ (no marker for nothing ✓).
    CHECK(nexus::textOnlyOrBinaryMarker("").empty());
  }

  if (failures == 0) std::printf("PASS: test_job_notice\n");
  return failures == 0 ? 0 : 1;
}
