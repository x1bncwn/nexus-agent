/**
 * Unit tests for src/core/response_schema.h — the response-format gate.
 *
 * The SCHEMA carrier (the model writes the reply inside response_format)
 * depends on this gate: a reply is accepted only if it is BOTH structurally
 * the NATIVE assistant message (assistant_reply.h: content string +
 * tool_calls array, with real content or at least one call) AND (when
 * valijson is available) valid against the response_format schema. The old
 * private envelope ({"messages":[…],…}) is no longer a valid reply.
 */
#include "core/response_schema.h"

#include "core/assistant_reply.h"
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

/// The default response schema (schemas/default.json's shape): the native
/// assistant message, straight from the one definition in assistant_reply.h.
rapidjson::Document defaultResponseFormat() {
  rapidjson::Document rf;
  rf.SetObject();
  auto& a = rf.GetAllocator();
  rf.AddMember("type", nexus::makeString("json_schema", a), a);
  rapidjson::Value js(rapidjson::kObjectType);
  js.AddMember("name", nexus::makeString("nexus_reply", a), a);
  js.AddMember("strict", nexus::makeBool(true), a);
  rapidjson::Value schema;
  schema.CopyFrom(nexus::assistantMessageSchema(), a);
  js.AddMember("schema", schema, a);
  rf.AddMember("json_schema", js, a);
  return rf;
}

/// A prose-only native reply passes (the calls array is empty).
void test_valid_native_reply() {
  const rapidjson::Document rf = defaultResponseFormat();
  CHECK(nexus::validateResponseAgainstSchema(
      R"({"content":"hi","tool_calls":[]})", rf));
}

/// A tool-call-only reply passes — the agent is working, not replying.
void test_tool_only_reply() {
  const rapidjson::Document rf = defaultResponseFormat();
  CHECK(nexus::validateResponseAgainstSchema(
      R"({"content":"","tool_calls":[{"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":"{}"}}]})",
      rf));
}

/// The OLD private envelope is not the native shape — rejected even though
/// it used to be the manual carrier's contract.
void test_old_envelope_rejected() {
  const rapidjson::Document rf = defaultResponseFormat();
  CHECK(!nexus::validateResponseAgainstSchema(
      R"({"messages":[{"message":"hi"}],"tool_calls":[]})", rf));
}

/// `content` AND `tool_calls` are both required (strict mode).
void test_missing_tool_calls_rejected() {
  const rapidjson::Document rf = defaultResponseFormat();
  CHECK(!nexus::validateResponseAgainstSchema(R"({"content":"hi"})", rf));
}

/// The structural gate: no content, no JSON, a non-object root, and a
/// degenerate both-empty reply all fail.
void test_structural_failures() {
  const rapidjson::Document rf = defaultResponseFormat();
  CHECK(!nexus::validateResponseAgainstSchema("", rf));
  CHECK(!nexus::validateResponseAgainstSchema("not json", rf));
  CHECK(!nexus::validateResponseAgainstSchema("[]", rf));
  CHECK(!nexus::validateResponseAgainstSchema(
      R"({"content":"  ","tool_calls":[]})", rf));
}

/// With no schema, the structural check alone decides (extra members are
/// not the structural check's business).
void test_no_schema_is_structural_only() {
  CHECK(nexus::validateResponseAgainstSchema(
      R"({"content":"hi","tool_calls":[],"extra":1})",
      rapidjson::Value(rapidjson::kNullType)));
}

#ifdef HAVE_VALIJSON
/// Structurally valid, schema-INVALID: an extra member inside `function`
/// (the schema sets additionalProperties:false). The valijson gate must
/// reject it — the structural check alone would accept it.
void test_schema_rejects_extra_member() {
  const rapidjson::Document rf = defaultResponseFormat();
  CHECK(!nexus::validateResponseAgainstSchema(
      R"({"content":"","tool_calls":[{"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":"{}","extra":1}}]})",
      rf));
}

/// Schema-invalid at the top level too: an unknown member beside the two
/// required members.
void test_schema_rejects_unknown_top_member() {
  const rapidjson::Document rf = defaultResponseFormat();
  CHECK(!nexus::validateResponseAgainstSchema(
      R"({"content":"hi","tool_calls":[],"surprise":1})", rf));
}
#endif

}  // namespace

int main() {
  test_valid_native_reply();
  test_tool_only_reply();
  test_old_envelope_rejected();
  test_missing_tool_calls_rejected();
  test_structural_failures();
  test_no_schema_is_structural_only();
#ifdef HAVE_VALIJSON
  test_schema_rejects_extra_member();
  test_schema_rejects_unknown_top_member();
#endif

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_response_schema\n",
                 g_failures);
    return 1;
  }
  std::printf("PASS: test_response_schema\n");
  return 0;
}
