/**
 * Unit tests for src/core/envelope_text.h — the envelope-text contract
 * extracted from llama_client.cpp so it pins standalone (2026-10-19
 * turn-death plan, steps 2/4/5). Three families:
 * 
 * 1. parseJsonObject — the typed-parse gate: a JSON OBJECT is part of
 * every structured payload's definition; a scalar/array root parses
 * as FAILURE, never a value that reaches member access (the live
 * 2026-10-17 crash: digit-leading prose parsed as the integer 21).
 * Trailing content after valid JSON is TOLERATED (the failIfExtra
 * regression rejected VALID tool-call envelopes; the round died as
 * final-turn with the calls silently lost).
 * 2. looksLikeToolCallEnvelope — the native-final prefix guard: an
 * envelope-shaped reply (complete OR truncated mid-token) is a
 * tool-call retry-intent, NEVER a prose answer. Shape-keyed (first
 * non-whitespace '{' + a tool-call key) so truncation cannot dodge
 * it — the 17:08:16 / 17:42:48 turn-death shapes.
 * 3. sanitizeAssistantProse / extractReadableAssistantText — history
 * hygiene: envelope-shaped prose NEVER persists as assistant text
 * (the self-seeding loop breaker); a short honest marker replaces
 * it and everything else passes through verbatim.
 */
#include "envelope_text.h"

#include <json/json.h>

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

const char* kLeakMarker =
    "[tool-call envelope leaked as text — see transcript, not a reply]";
/// Tool-call-only rounds yield EMPTY — never a placeholder string. The
/// old "[tool-call turn — no prose reply]" marker polluted history until
/// the model parroted it back as live output (operator ruling
/// 2026-10-24: "we should never get this message"). Callers skip
/// painting/recording empty replies.
void test_tool_only_round_is_empty() {
  // Tool-call-only envelope → EMPTY (the marker is dead).
  CHECK(nexus::extractReadableAssistantText(
            "{\"messages\":[],\"tool_calls\":[{\"id\":\"c1\","
            "\"name\":\"shell\",\"arguments\":\"{}\"}]}").empty());
  // No messages member at all → EMPTY, not the raw shape.
  CHECK(nexus::extractReadableAssistantText(
            "{\"tool_calls\":[{\"id\":\"c1\",\"name\":\"shell\"}]}").empty());
}

/// Parse helper: captures the parsed object when `capture` is non-null.
bool okParse(const std::string& s, Json::Value* capture = nullptr) {
  Json::Value local;
  Json::Value& dst = capture ? *capture : local;
  return nexus::parseJsonObject(s, dst);
}

/// 1. typed-parse gate
void test_parse_object_gate() {
  Json::Value v;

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
  CHECK(v.isObject() && v["a"].asInt() == 1);

  // Trailing content is TOLERATED (the failIfExtra regression,
  // 2026-10-19): a valid envelope + newline / backtick / prose still
  // parses as the object — the strict gate killed valid tool-call
  // rounds with the calls silently lost.
  const std::string env = "{\"messages\":[],\"tool_calls\":[]}";
  CHECK(okParse(env + "\n", &v));
  CHECK(v.isObject() && v.isMember("tool_calls"));
  CHECK(okParse(env + "`", &v));
  CHECK(v.isObject());
  CHECK(okParse(env + " some prose", &v));
  CHECK(v.isObject());
}

/// 2. the native-final prefix guard
void test_prefix_guard_catches_truncated_leaks() {
  // The 17:42:48 death shape: a clean envelope CUT MID-TOKEN inside the
  // second call (len=258). Parse-keyed checks miss it; the shape-keyed
  // guard must catch it so nativeFinal (which requires
  // !looksLikeToolCallEnvelope) can never close the turn on it.
  const std::string truncated =
      "{\"messages\":[],\"tool_calls\":[{\"id\":\"call_1\","
      "\"name\":\"skill\",\"arguments\":\"{\\\"name\\\":\\\"nexus-tui\\\"}\"},"
      "{\"id\":\"call_2\",\"na";
  CHECK(nexus::looksLikeToolCallEnvelope(truncated));

  // Complete envelope → guarded (a leak, not a reply).
  CHECK(nexus::looksLikeToolCallEnvelope(
      "{\"messages\":[],\"tool_calls\":[]}"));
  // Leading whitespace before the brace → still guarded.
  CHECK(nexus::looksLikeToolCallEnvelope(
      " \n {\"messages\":[{\"message\":\"hi\"}],\"tool_calls\":[]}"));
  // Truncated after only the messages key.
  CHECK(nexus::looksLikeToolCallEnvelope("{\"messages\":[{\"mes"));

  // NOT envelope-shaped: prose, digit-leading prose, a tool-call key
  // mentioned without a brace start, brace-led plain JSON, empty.
  CHECK(!nexus::looksLikeToolCallEnvelope("Here is the answer."));
  CHECK(!nexus::looksLikeToolCallEnvelope("21 of 22 passed"));
  CHECK(!nexus::looksLikeToolCallEnvelope(
      "I'd write \"tool_calls\" here."));
  CHECK(!nexus::looksLikeToolCallEnvelope("{\"result\":\"ok\"}"));
  CHECK(!nexus::looksLikeToolCallEnvelope(""));
}

/// 3. history hygiene
void test_sanitize_never_seeds_envelope_shapes() {
  // Truncated leak → the marker, never the raw JSON.
  CHECK(nexus::sanitizeAssistantProse(
            "{\"messages\":[],\"tool_calls\":[{\"na") == kLeakMarker);
  // Complete leak → the marker too.
  CHECK(nexus::sanitizeAssistantProse(
            "{\"messages\":[],\"tool_calls\":[]}") == kLeakMarker);
  // Plain prose and error-path strings pass through VERBATIM — we
  // never silently lose a row by failing to parse.
  CHECK(nexus::sanitizeAssistantProse("Error: connection failed") ==
        "Error: connection failed");
  CHECK(nexus::sanitizeAssistantProse("Regular answer text") ==
        "Regular answer text");
  CHECK(nexus::sanitizeAssistantProse("").empty());
  CHECK(nexus::sanitizeAssistantProse("   \n\t ").empty());
}

void test_extract_readable_text() {
  // Clean envelope → messages joined by "\n".
  CHECK(nexus::extractReadableAssistantText(
            "{\"messages\":[{\"message\":\"hello\"},{\"message\":\"world\"}],"
            "\"tool_calls\":[]}") == "hello\nworld");
  // Tool-call-only envelope → EMPTY (the placeholder is dead — the
  // "we should never get this message" ruling, 2026-10-24).
  CHECK(nexus::extractReadableAssistantText(
            "{\"messages\":[],\"tool_calls\":[{\"id\":\"c1\","
            "\"name\":\"shell\",\"arguments\":\"{}\"}]}").empty());
  // Object JSON without messages → passthrough verbatim (row kept).
  CHECK(nexus::extractReadableAssistantText("{\"result\":\"ok\"}") ==
        "{\"result\":\"ok\"}");
  // Error-path / raw-text strings → verbatim.
  CHECK(nexus::extractReadableAssistantText("Error: boom") == "Error: boom");
  // Unparseable truncated leak → the LEAK marker, never raw JSON.
  CHECK(nexus::extractReadableAssistantText(
            "{\"messages\":[],\"tool_calls\":[{\"na") == kLeakMarker);
  // Nested leak inside one message → that piece becomes the marker.
  CHECK(nexus::extractReadableAssistantText(
            "{\"messages\":[{\"message\":"
            "\"{\\\"messages\\\":[],\\\"tool_calls\\\":[]}\"}],"
            "\"tool_calls\":[]}") == kLeakMarker);
  // Empty → empty.
  CHECK(nexus::extractReadableAssistantText("").empty());
}

/// 2b. the native-final structural gate (subsumes 2 on the native path)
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
  test_prefix_guard_catches_truncated_leaks();
  test_native_final_structural_gate();
  test_sanitize_never_seeds_envelope_shapes();
  test_tool_only_round_is_empty();
  test_extract_readable_text();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_envelope_text\n",
                 g_failures);
    return 1;
  }
  std::printf("PASS: test_envelope_text (6 suites)\n");
  return 0;
}
