/**
 * Unit tests for src/core/response_schema.h — the response-format gate.
 *
 * The manual-envelope transport (providers that opt out of native tool
 * calling) depends on this gate: a reply is accepted only if it is BOTH
 * structurally an envelope AND (when valijson is available) valid against
 * the response_format schema. The gate used to live as a static function
 * inside llama_client.cpp with no direct coverage; these tests pin it.
 */
#include "core/response_schema.h"

#include <json/json.h>

#include <cstdio>
#include <sstream>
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

/// The default response schema — the manual-envelope contract
/// (schemas/default.json).
Json::Value defaultResponseFormat() {
  const std::string schemaJson = R"({
    "type": "json_schema",
    "json_schema": {
      "name": "nexus_reply",
      "strict": true,
      "schema": {
        "type": "object",
        "additionalProperties": false,
        "properties": {
          "messages": {
            "type": "array",
            "items": {
              "type": "object",
              "additionalProperties": false,
              "properties": { "message": { "type": "string" } },
              "required": ["message"]
            }
          },
          "tool_calls": {
            "type": "array",
            "items": {
              "type": "object",
              "additionalProperties": false,
              "properties": {
                "id":        { "type": "string" },
                "name":      { "type": "string" },
                "arguments": { "type": "string" }
              },
              "required": ["id", "name", "arguments"]
            }
          }
        },
        "required": ["messages", "tool_calls"]
      }
    }
  })";
  Json::Value v;
  std::istringstream is(schemaJson);
  std::string errs;
  Json::CharReaderBuilder rb;
  CHECK(Json::parseFromStream(rb, is, &v, &errs));
  return v;
}

/// A well-formed envelope passes.
void test_valid_envelope() {
  const Json::Value rf = defaultResponseFormat();
  CHECK(nexus::validateResponseAgainstSchema(
      R"({"messages":[{"message":"hi"}],"tool_calls":[]})", rf));
}

/// A tool-call-only envelope passes — the agent is working, not replying.
void test_tool_only_envelope() {
  const Json::Value rf = defaultResponseFormat();
  CHECK(nexus::validateResponseAgainstSchema(
      R"({"messages":[],"tool_calls":[{"id":"c1","name":"shell","arguments":"{}"}]})",
      rf));
}

/// The structural gate: no content, no JSON, a non-object root, and a
/// blank-only message all fail.
void test_structural_failures() {
  const Json::Value rf = defaultResponseFormat();
  CHECK(!nexus::validateResponseAgainstSchema("", rf));
  CHECK(!nexus::validateResponseAgainstSchema("not json", rf));
  CHECK(!nexus::validateResponseAgainstSchema("[]", rf));
  CHECK(!nexus::validateResponseAgainstSchema(
      R"({"messages":[{"message":"  "}],"tool_calls":[]})", rf));
}

/// With no schema, the structural check alone decides.
void test_no_schema_is_structural_only() {
  CHECK(nexus::validateResponseAgainstSchema(
      R"({"messages":[{"message":"hi","extra":1}],"tool_calls":[]})",
      Json::Value(Json::nullValue)));
}

#ifdef HAVE_VALIJSON
/// Structurally valid, schema-INVALID: an extra member inside a message (the
/// schema sets additionalProperties:false). The valijson gate must reject it
/// — the structural check alone would accept it.
void test_schema_rejects_extra_member() {
  const Json::Value rf = defaultResponseFormat();
  CHECK(!nexus::validateResponseAgainstSchema(
      R"({"messages":[{"message":"hi","extra":1}],"tool_calls":[]})", rf));
}

/// Schema-invalid at the top level too: an unknown member beside the two
/// required arrays.
void test_schema_rejects_unknown_top_member() {
  const Json::Value rf = defaultResponseFormat();
  CHECK(!nexus::validateResponseAgainstSchema(
      R"({"messages":[],"tool_calls":[],"surprise":1})", rf));
}
#endif

}  // namespace

int main() {
  test_valid_envelope();
  test_tool_only_envelope();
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
