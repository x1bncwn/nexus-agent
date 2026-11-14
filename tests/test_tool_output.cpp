// The tool-output truncation (2026-11-14): the MODEL's copy of a tool
// result is bounded ✓ — the LOG keeps the full output ✓ (the record is
// complete ✓).
//
// The measurement that set the cap (the operator's rule: measure before
// changing ✓): the live sessions' tool results — 76 results / 296.6 KiB
// (max 25.2 KiB) and 32 results / 113.8 KiB (max 39.1 KiB) ✓. opencode's
// 50 KiB cap would have saved NOTHING here ✓; 16 KiB saves 5-20% ✓; 8 KiB
// saves 22-38% ✓. The cap is 16 KiB ✓ (the job registry's settled retain
// is the same 16 KiB ✓ — one number for "what the model may hold" ✓).
#include "core/tool_output.h"

#include <json/json.h>

#include <cstdio>
#include <sstream>
#include <string>

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

namespace {

std::string repeat(const std::string& unit, int times) {
  std::string out;
  for (int i = 0; i < times; ++i) out += unit;
  return out;
}

/// The tool's stdout field of a shell envelope ✓.
std::string shellEnvelope(const std::string& stdout) {
  Json::Value env;
  env["exit_code"] = 0;
  env["stdout"] = stdout;
  env["stderr"] = "";
  Json::StreamWriterBuilder wb;
  wb["indentation"] = "";
  return Json::writeString(wb, env);
}

}  // namespace

int main() {
  using namespace nexus;

  // 1. A SMALL result rides untouched ✓ (the common case ✓ — no work,
  // no marker ✓).
  {
    const std::string small = shellEnvelope("hello");
    CHECK(truncateToolResult(small) == small);
  }

  // 2. A JSON envelope's stdout is truncated IN PLACE ✓ — the envelope
  //    stays VALID JSON ✓ (the metadata survives ✓).
  {
    const std::string big = shellEnvelope(repeat("x", 40 * 1024));
    const std::string out = truncateToolResult(big);
    CHECK(out.size() < big.size());
    Json::Value parsed;
    Json::CharReaderBuilder rb;
    std::string errs;
    std::istringstream is(out);
    CHECK(Json::parseFromStream(rb, is, &parsed, &errs));
    CHECK(parsed.isObject());
    CHECK(parsed.isMember("exit_code"));
    CHECK(parsed.isMember("stdout"));
    // The stdout is capped ✓ and the marker names the cut ✓.
    const std::string stdout = parsed["stdout"].asString();
    CHECK(stdout.size() <= ToolOutputLimits().maxBytes + 256);
    CHECK(stdout.find("[output truncated") != std::string::npos);
    // The OTHER fields survive ✓.
    CHECK(parsed["exit_code"].asInt() == 0);
  }

  // 3. A PLAIN-TEXT result is cut at the cap ✓ with the marker ✓.
  {
    const std::string big = repeat("y", 40 * 1024);
    const std::string out = truncateToolResult(big);
    CHECK(out.size() < big.size());
    CHECK(out.find("[output truncated") != std::string::npos);
  }

  // 4. The LINE cap binds ✓ (many short lines ✓).
  {
    const std::string big = repeat("line\n", 5000);
    const std::string out = truncateToolResult(big);
    CHECK(out.size() < big.size());
    CHECK(out.find("[output truncated") != std::string::npos);
  }

  // 5. The caps are CONFIGURABLE ✓ (the operator can tighten them ✓).
  {
    ToolOutputLimits tight;
    tight.maxBytes = 100;
    tight.maxLines = 1000;
    const std::string out = truncateToolResult(repeat("z", 500), tight);
    CHECK(out.size() < 500);
    CHECK(out.find("[output truncated") != std::string::npos);
  }

  // 6. The spill path rides IN the truncated text ✓ (the shell tool's own
  //    marker ✓) — the model is told where the rest lives ✓.
  {
    const std::string withSpill =
        shellEnvelope(repeat("q", 40 * 1024) +
                       "\n[output truncated; full output: /tmp/spill.log]");
    const std::string out = truncateToolResult(withSpill);
    CHECK(out.find("/tmp/spill.log") != std::string::npos);
  }

  if (failures == 0) std::printf("PASS: test_tool_output\n");
  return failures == 0 ? 0 : 1;
}
