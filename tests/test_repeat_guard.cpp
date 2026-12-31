// THE REPEAT GUARD — the advisory chain's pure pins: canonicalization,
// chain counts, exact-threshold firing, exclusion transparency, restart
// semantics, the preview bound.
//
// THE PINS are typed ✓: counts, canonical-form EQUALITY, reminder presence
// (empty/non-empty), arithmetic bounds, structural UTF-8 validity — the
// reminder WORDING is the product's ✓ never pinned ✓.
//
// Pure logic: no DB, no network, no thread.
#include "../src/core/repeat_guard.h"

#include <cstdio>
#include <string>

static int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

using nexus::canonicalArgsJson;
using nexus::kRepeatGuardArgsPreviewChars;
using nexus::RepeatGuard;
using nexus::repeatGuardExcluded;
using nexus::repeatGuardPreview;
using nexus::repeatGuardReminder;
using nexus::repeatGuardRestarts;

namespace {

/// Parse the fixture's args JSON ✓ (the test's own input ✓).
rapidjson::Document argsDoc(const std::string& json) {
  rapidjson::Document d;
  d.Parse(json.c_str());
  return d;
}

/// One observation ✓ — the guard advances, the reminder presence comes
/// back ✓.
std::string observe(RepeatGuard& g, const std::string& name,
                    const std::string& argsJson, bool succeeded = true) {
  const rapidjson::Document d = argsDoc(argsJson);
  return g.observe(name, d, succeeded);
}

/// A UTF-8 structural walk ✓ — every lead byte carries its continuation
/// count ✓ (the preview cut must never split a sequence ✓).
bool utf8Valid(const std::string& s) {
  std::size_t i = 0;
  while (i < s.size()) {
    const unsigned char b = static_cast<unsigned char>(s[i]);
    std::size_t need = 0;
    if (b < 0x80) {
      ++i;
      continue;
    } else if ((b & 0xE0) == 0xC0) {
      need = 1;
    } else if ((b & 0xF0) == 0xE0) {
      need = 2;
    } else if ((b & 0xF8) == 0xF0) {
      need = 3;
    } else {
      return false;  // a continuation byte out of place / an invalid lead ✓
    }
    for (std::size_t k = 1; k <= need; ++k) {
      if (i + k >= s.size()) return false;
      if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
    }
    i += need + 1;
  }
  return true;
}

void case_canonical() {
  // Key-order independence (flat) ✓ — the same call regardless of property
  // order ✓.
  CHECK(canonicalArgsJson(argsDoc("{\"a\":1,\"b\":2}")) ==
        canonicalArgsJson(argsDoc("{\"b\":2,\"a\":1}")));
  // Nested independence ✓ — the sort is DEEP ✓.
  CHECK(canonicalArgsJson(argsDoc("{\"b\":{\"y\":1,\"x\":2},\"a\":[1,{\"d\":4,\"c\":3}]}")) ==
        canonicalArgsJson(argsDoc("{\"a\":[1,{\"c\":3,\"d\":4}],\"b\":{\"x\":2,\"y\":1}}")));
  // Array order MATTERS ✓ — a different sequence is a different call ✓.
  CHECK(canonicalArgsJson(argsDoc("[1,2]")) != canonicalArgsJson(argsDoc("[2,1]")));
  // A different value is a different call ✓.
  CHECK(canonicalArgsJson(argsDoc("{\"a\":1}")) != canonicalArgsJson(argsDoc("{\"a\":2}")));
  // The empty object and the null document are deterministic ✓.
  CHECK(canonicalArgsJson(argsDoc("{}")) == "{}");
  {
    rapidjson::Document nullDoc;
    nullDoc.SetNull();
    CHECK(canonicalArgsJson(nullDoc) == "null");
  }
  // A quoted key/value stays distinct from its single-quoted twin ✓
  // (the escaping is deterministic ✓).
  CHECK(canonicalArgsJson(argsDoc("{\"a\\\"b\":1}")) !=
        canonicalArgsJson(argsDoc("{\"a'b\":1}")));
}

void case_chain_thresholds() {
  RepeatGuard g;
  const std::string args = "{\"command\":\"ls -la\"}";
  // Nine identical calls ✓ — a reminder fires at EXACTLY counts 3, 5, 8 ✓
  // (never between ✓, never past the last ✓).
  for (int count = 1; count <= 9; ++count) {
    const std::string reminder = observe(g, "shell", args);
    const bool fired = !reminder.empty();
    const bool expected = (count == 3 || count == 5 || count == 8);
    CHECK(fired == expected);
  }
  // A different tracked call REPLACES the chain ✓ — the count restarts ✓.
  RepeatGuard g2;
  CHECK(observe(g2, "shell", args).empty());            // A(1)
  CHECK(observe(g2, "shell", args).empty());            // A(2)
  CHECK(observe(g2, "shell", "{\"command\":\"pwd\"}").empty());  // B(1)
  CHECK(observe(g2, "shell", args).empty());            // A(1) again
  CHECK(observe(g2, "shell", args).empty());            // A(2)
  CHECK(!observe(g2, "shell", args).empty());           // A(3) fires ✓
  // The same tool with DIFFERENT args is a different identity ✓.
  RepeatGuard g3;
  CHECK(observe(g3, "shell", "{\"command\":\"ls\"}").empty());
  CHECK(observe(g3, "shell", "{\"command\":\"ls\"}").empty());
  CHECK(observe(g3, "shell", "{\"command\":\"ls -la /tmp\"}").empty());
  CHECK(observe(g3, "shell", "{\"command\":\"ls -la /tmp\"}").empty());
  CHECK(!observe(g3, "shell", "{\"command\":\"ls -la /tmp\"}").empty());
  // reset() starts fresh ✓.
  RepeatGuard g4;
  CHECK(observe(g4, "shell", args).empty());
  CHECK(observe(g4, "shell", args).empty());
  g4.reset();
  CHECK(observe(g4, "shell", args).empty());            // back to 1 ✓
  CHECK(observe(g4, "shell", args).empty());            // 2 ✓
  CHECK(!observe(g4, "shell", args).empty());           // 3 fires ✓
}

void case_excludes() {
  // An excluded tool NEVER fires ✓ (however many repeats ✓).
  RepeatGuard g;
  for (int i = 0; i < 10; ++i)
    CHECK(observe(g, "todo", "{\"action\":\"list\"}").empty());
  CHECK(observe(g, "think", "{\"thought\":\"x\"}").empty());
  // An excluded call between repeats neither resets NOR counts ✓ — the
  // chain spans it ✓ (bookkeeping cannot launder a loop ✓).
  RepeatGuard g2;
  const std::string args = "{\"pattern\":\"foo\"}";
  CHECK(observe(g2, "grep", args).empty());             // grep(1)
  CHECK(observe(g2, "todo", "{\"action\":\"update\"}").empty());  // transparent
  CHECK(observe(g2, "grep", args).empty());             // grep(2)
  CHECK(observe(g2, "think", "{\"thought\":\"y\"}").empty());     // transparent
  CHECK(!observe(g2, "grep", args).empty());            // grep(3) fires ✓
  // The set membership is a closed vocabulary ✓.
  CHECK(repeatGuardExcluded("todo"));
  CHECK(repeatGuardExcluded("think"));
  CHECK(!repeatGuardExcluded("shell"));
}

void case_restarts() {
  // A SUCCESSFUL restart-set call ENDS the chain without counting ✓.
  RepeatGuard g;
  const std::string shellArgs = "{\"command\":\"true\"}";
  CHECK(observe(g, "shell", shellArgs).empty());        // shell(1)
  CHECK(observe(g, "shell", shellArgs).empty());        // shell(2)
  CHECK(observe(g, "job_output", "{\"job_id\":\"shell-1\"}").empty());  // restart ✓
  CHECK(observe(g, "shell", shellArgs).empty());        // shell(1) again
  CHECK(observe(g, "shell", shellArgs).empty());        // shell(2)
  CHECK(!observe(g, "shell", shellArgs).empty());       // shell(3) fires ✓
  // A FAILED restart-set call COUNTS like any other ✓ — hammering a failing
  // wait still draws reminders ✓.
  RepeatGuard g2;
  const std::string jobArgs = "{\"job_id\":\"shell-9\"}";
  CHECK(observe(g2, "job_output", jobArgs, /*succeeded=*/false).empty());
  CHECK(observe(g2, "job_output", jobArgs, /*succeeded=*/false).empty());
  CHECK(!observe(g2, "job_output", jobArgs, /*succeeded=*/false).empty());
  // The set membership is a closed vocabulary ✓.
  CHECK(repeatGuardRestarts("job_output"));
  CHECK(repeatGuardRestarts("ask_user"));
  CHECK(repeatGuardRestarts("subagent_status"));
  CHECK(!repeatGuardRestarts("shell"));
}

void case_preview() {
  // Short input passes through whole ✓ (fixture-derived equality ✓).
  const std::string shortArgs(100, 'a');
  CHECK(repeatGuardPreview(shortArgs) == shortArgs);
  // The bound ✓ — a 10K-char input stays bounded ✓ (arithmetic ✓).
  const std::string big(10000, 'x');
  const std::string preview = repeatGuardPreview(big);
  CHECK(preview.size() <= kRepeatGuardArgsPreviewChars + 64);
  // The detailed reminder with huge args stays bounded ✓ (the cap bounds
  // the model-visible text ✓).
  const std::string detailed =
      repeatGuardReminder("shell", 8, nexus::canonicalArgsJson(argsDoc(
          "{\"data\":\"" + std::string(10000, 'y') + "\"}")));
  CHECK(!detailed.empty());
  CHECK(detailed.size() <= kRepeatGuardArgsPreviewChars + 1024);
  // A non-threshold count returns EMPTY ✓ (regardless of the args ✓).
  CHECK(repeatGuardReminder("shell", 4, big).empty());
  CHECK(repeatGuardReminder("shell", 1, big).empty());
  CHECK(repeatGuardReminder("shell", 9, big).empty());
  // The UTF-8 boundary ✓ — a multi-byte char straddling the cut never
  // splits ✓ (the preview stays valid UTF-8 ✓).
  {
    std::string straddling(499, 'x');
    straddling += "\xE2\x82\xAC";  // € — bytes at indices 499..501 ✓
    straddling += "tail";
    const std::string p = repeatGuardPreview(straddling);
    CHECK(utf8Valid(p));
    CHECK(p.size() <= kRepeatGuardArgsPreviewChars + 64);
  }
  {
    std::string straddling(498, 'x');
    straddling += "\xC3\xA9";  // é — bytes at indices 498..499 ✓
    straddling += "\xE2\x82\xACtail";
    const std::string p = repeatGuardPreview(straddling);
    CHECK(utf8Valid(p));
  }
  // The detailed reminder's preview stays valid UTF-8 ✓ end to end ✓.
  {
    std::string straddling(499, 'x');
    straddling += "\xE2\x82\xAC";
    const std::string detailed = repeatGuardReminder(
        "shell", 5, nexus::canonicalArgsJson(argsDoc(
            "{\"data\":\"" + straddling + "\"}")));
    CHECK(!detailed.empty());
    CHECK(utf8Valid(detailed));
  }
}

}  // namespace

int main() {
  case_canonical();
  case_chain_thresholds();
  case_excludes();
  case_restarts();
  case_preview();
  if (failures) {
    std::printf("%d FAILURE(S)\n", failures);
    return 1;
  }
  std::printf("repeat_guard: all cases passed\n");
  return 0;
}