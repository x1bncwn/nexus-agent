/**
 * Unit tests for src/core/envelope_text.h — the NATIVE-carrier prose gate.
 *
 * WHAT DIED (2026-12-04, one transport shape): looksLikeToolCallEnvelope,
 * sanitizeAssistantProse and extractReadableAssistantText. The reply is
 * TYPED now (core/assistant_reply.h), so there is no envelope JSON left
 * to sniff, sanitize or decode — the engine owns the prose string.
 *
 * WHAT SURVIVES:
 *  1. parseJsonObject — the typed-parse gate (core/json_util.h): a JSON
 *     OBJECT is part of every structured payload's definition; a
 *     scalar/array root parses as FAILURE, never a value that reaches
 *     member access (the live 2026-10-17 crash: digit-leading prose
 *     parsed as the integer 21). Trailing content after valid JSON is
 *     TOLERATED.
 *  2. opensWithBrace — the native-final structural gate: on the native
 *     carrier the reply channel is PROSE, so a brace-rooted reply is a
 *     leaked tool call. NATIVE-ONLY (the schema carrier's reply IS JSON).
 */
#include "envelope_text.h"

#include "core/json_util.h"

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

/// Parse helper: captures the parsed object when `capture` is non-null.
bool okParse(const std::string& s, rapidjson::Document* capture = nullptr) {
  rapidjson::Document local;
  rapidjson::Document& dst = capture ? *capture : local;
  return nexus::parseJsonObject(s, dst);
}

/// 1. typed-parse gate
void test_parse_object_gate() {
  rapidjson::Document v;

  // Object-or-failure: scalar and array roots never reach member access.
  CHECK(!okParse(""));
  CHECK(!okParse("21 of 22 passed..."));  // integer root (2026-10-17 crash)
  CHECK(!okParse("42"));
  CHECK(!okParse("\"hello\""));
  CHECK(!okParse("[1,2,3]"));
  // Truncated object (no closing brace) — parse FAILURE.
  CHECK(!okParse("{\"messages\":[],\"tool_calls\":[]"));

  // A valid object parses.
  CHECK(okParse("{\"a\":1}", &v));
  CHECK(v.IsObject() && v["a"].GetInt() == 1);

  // Trailing content is TOLERATED (the failIfExtra regression,
  // 2026-10-19): a valid object + newline / backtick / prose still
  // parses as the object — the strict gate killed valid tool-call
  // rounds with the calls silently lost.
  const std::string obj = "{\"content\":\"hi\",\"tool_calls\":[]}";
  CHECK(okParse(obj + "\n", &v));
  CHECK(v.IsObject() && v.HasMember("tool_calls"));
  CHECK(okParse(obj + "`", &v));
  CHECK(v.IsObject());
  CHECK(okParse(obj + " some prose", &v));
  CHECK(v.IsObject());
}

/// 2. the native-final structural gate
void test_native_final_structural_gate() {
  // THE RULE (2026-10-24, "no hacks" ruling): on the native transport
  // the reply channel is PROSE — a final reply NEVER OPENS WITH '{'.
  // One character rule, no key lists, no parsing: it subsumes every
  // brace-rooted dialect, complete or truncated, seen or unseen.

  // The FULL envelope dialect → caught.
  CHECK(nexus::opensWithBrace(
      "{\"messages\":[],\"tool_calls\":[]}"));
  // The COLLAPSED entry dialect (live 2026-10-22 16:18:11) → caught.
  CHECK(nexus::opensWithBrace(
      "{\"bin\":\"sh\",\"args\":[\"-c\",\"cmake --build build\"],"
      "\"background\":true,\"id\":\"c1d0d6b8\",\"type\":\"shell\"}"));
  // The BARE-ARGUMENTS dialect (live 2026-10-24) — no envelope keys, no
  // id/type — only the character rule can see it.
  CHECK(nexus::opensWithBrace(
      "{\"bin\":\"sh\",\"args\":[\"-c\",\"cmake --build build "
      "--clean-first --target tests\"],\"background\":true}"));
  // TRUNCATED bare arguments (the length-cut leak the day's dialect
  // guards missed — the rule truncation cannot dodge).
  CHECK(nexus::opensWithBrace(
      "{\"bin\":\"sh\",\"args\":[\"-c\",\"cmake --b"));
  // Leading whitespace before the brace → still caught.
  CHECK(nexus::opensWithBrace(" \n\t{\"messages\":[]"));

  // Prose passes the gate.
  CHECK(!nexus::opensWithBrace("Here is the answer."));
  CHECK(!nexus::opensWithBrace(""));
  CHECK(!nexus::opensWithBrace("   \n\t "));
  CHECK(!nexus::opensWithBrace("21 of 22 passed"));
  // Fenced JSON in prose starts with a backtick — a model handing the
  // user JSON WRAPPED in prose passes.
  CHECK(!nexus::opensWithBrace("```json\n{\"a\":1}\n```"));
}

}  // namespace

int main() {
  test_parse_object_gate();
  test_native_final_structural_gate();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_envelope_text\n",
                 g_failures);
    return 1;
  }
  std::printf("PASS: test_envelope_text (2 suites)\n");
  return 0;
}
