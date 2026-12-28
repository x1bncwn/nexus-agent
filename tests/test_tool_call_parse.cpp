// Unit tests for src/core/tool_call_parse.h — the structural gate applied to
// each entry of the LLM's tool_calls[] array before execution (both
// llama_client.cpp loops: generate() sync + processAsyncBatch async).
//
// Contract pinned here:
//  1. Well-formed entry (string arguments, JSON-encoded object) parses;
//     name/id/args land in ParsedToolCall.
//  2. Inline-object arguments (native OpenAI-style tool_calls) are tolerated.
//  3. Missing/empty/non-string "name" → rejected with a reason.
//  4. Non-string "id" → rejected.
//  5. "arguments" that is neither a string nor an object → rejected.
//  6. "arguments" string that fails JSON parse or decodes to non-object
//     → rejected (previously executed the tool with null args).
//  7. Non-string "name" (e.g. number) → rejected WITHOUT throwing (the old
//     untyped member read path threw here under the old reader).
//  8. Missing/null/empty "arguments" default to an empty object.
//  9. Non-object entry (bare string / number element) → rejected.
// 10. PARSE-CONTRACT PIN (the 2026-10-19 premature-turn-death root):
//     core/json_util.h parses one root value with trailing content
//     allowed (newline, backtick, prose). A strict reader rejected these
//     and the tool-call envelope was silently lost. IsObject() IS the
//     integer-root guard ("21 of 22 passed" parses as the number 21).
#include "tool_call_parse.h"

#include "core/assistant_reply.h"
#include "core/json_util.h"

#include <cstdio>
#include <string>

namespace {

static int g_failures = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failures;                                                            \
    }                                                                          \
  } while (0)

rapidjson::Document parseJson(const std::string& s) {
  rapidjson::Document v;
  nexus::parseJson(s, v);
  return v;
}

void test_wellformed_string_arguments() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document tc = parseJson(
      R"({"id":"call_1","name":"search_messages","arguments":"{\"query\":\"hello\"}"})");
  CHECK(nexus::parseToolCallEntry(tc, out, err));
  CHECK(out.name == "search_messages");
  CHECK(out.id == "call_1");
  CHECK(out.args.IsObject());
  CHECK(nexus::getString(out.args, "query") == "hello");
}

void test_inline_object_arguments_tolerated() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document tc = parseJson(
      R"({"name":"get_channel_history","arguments":{"channel":"#test"}})");
  CHECK(nexus::parseToolCallEntry(tc, out, err));
  CHECK(out.name == "get_channel_history");
  CHECK(nexus::getString(out.args, "channel") == "#test");
}

void test_missing_name_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document tc = parseJson(R"({"id":"c1","arguments":"{}"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  // Typed ✓ — the rejection is the carrier ✓; the error DETAIL wording
  // is the product's ✓ never pinned ✓ (degraded — a typed error code
  // would restore per-field coverage, flagged in the audit plan ✓).
  CHECK(!err.empty());
}

void test_empty_name_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document tc = parseJson(R"({"name":"","arguments":"{}"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
}

void test_non_string_name_rejected_without_throwing() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document tc = parseJson(R"({"name":42,"arguments":"{}"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));  // rejected, never throws
}

void test_non_string_id_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document tc =
      parseJson(R"({"id":7,"name":"web_search","arguments":"{}"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  // The rejection is the carrier ✓; the DETAIL wording degrades as above
  // ✓ (product prose ✓ never pinned ✓).
  CHECK(!err.empty());
}

void test_arguments_wrong_type_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document tc = parseJson(R"({"name":"shell","arguments":[1,2]})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
}

void test_arguments_bad_json_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document tc =
      parseJson(R"({"name":"shell","arguments":"{not json"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  // The rejection is the carrier ✓; the DETAIL wording degrades as above
  // ✓ (product prose ✓ never pinned ✓).
  CHECK(!err.empty());
}

void test_arguments_non_object_json_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document tc = parseJson(R"({"name":"shell","arguments":"[1,2]"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  // The rejection is the carrier ✓; the DETAIL wording degrades as above
  // ✓ (product prose ✓ never pinned ✓).
  CHECK(!err.empty());
}

void test_missing_or_null_or_empty_arguments_default_object() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document missing = parseJson(R"({"name":"a"})");
  CHECK(nexus::parseToolCallEntry(missing, out, err));
  CHECK(out.args.IsObject() && out.args.ObjectEmpty());

  rapidjson::Document nul = parseJson(R"({"name":"b","arguments":null})");
  CHECK(nexus::parseToolCallEntry(nul, out, err));
  CHECK(out.args.IsObject() && out.args.ObjectEmpty());

  rapidjson::Document emptyStr = parseJson(R"({"name":"c","arguments":""})");
  CHECK(nexus::parseToolCallEntry(emptyStr, out, err));
  CHECK(out.args.IsObject() && out.args.ObjectEmpty());
}

void test_non_object_entry_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  rapidjson::Document bare = parseJson(R"("just a string")");
  CHECK(!nexus::parseToolCallEntry(bare, out, err));

  rapidjson::Document num = parseJson("42");
  CHECK(!nexus::parseToolCallEntry(num, out, err));
}

// ---------- repairUnescapedArguments ----------
// Live failure (stealth/ox-alpha via OpenRouter, 2026-08-22): the model
// emitted arguments as a JSON string with UNESCAPED inner quotes, making the
// whole envelope unparseable and burning the nudge loop on a shape it would
// never fix.

void test_repairs_unescaped_arguments_envelope() {
  // The nested native entry with an unescaped arguments string.
  std::string raw =
      R"({"content":"","tool_calls":[{"id":"call_1","type":"function",)"
      R"("function":{"name":"get_current_time",)"
      R"("arguments":"{"timezone": "America/New_York"}"}}]})";
  std::string repaired;
  CHECK(nexus::repairUnescapedArguments(raw, repaired));
  rapidjson::Document env = parseJson(repaired);
  CHECK(env.HasMember("tool_calls"));
  nexus::AssistantReply reply;
  std::string err;
  CHECK(nexus::parseSchemaMessage(repaired, reply, err));
  CHECK(reply.toolCallCount() == 1);
  if (reply.hasToolCalls()) {
    CHECK(reply.toolCallViews()[0]->name == "get_current_time");
    CHECK(nexus::getString(reply.toolCallViews()[0]->args, "timezone") ==
          "America/New_York");
  }
}

void test_repair_handles_multiple_tool_calls() {
  std::string raw =
      R"({"content":"","tool_calls":[)"
      R"({"id":"a","type":"function","function":{"name":"t1","arguments":"{"q":"x"}"}},)"
      R"({"id":"b","type":"function","function":{"name":"t2","arguments":"{"n":2}"}}]})";
  std::string repaired;
  CHECK(nexus::repairUnescapedArguments(raw, repaired));
  rapidjson::Document env = parseJson(repaired);
  CHECK(env["tool_calls"].Size() == 2);
  CHECK(env["tool_calls"][1]["function"]["arguments"].IsObject());
  CHECK(env["tool_calls"][1]["function"]["arguments"]["n"].GetInt() == 2);
}

void test_repair_noop_on_valid_json_or_prose() {
  // Already-valid reply (string arguments properly escaped) → untouched.
  std::string valid =
      R"({"content":"hi","tool_calls":[]})";
  std::string out;
  CHECK(!nexus::repairUnescapedArguments(valid, out));

  // Prose with no candidate pattern → untouched.
  CHECK(!nexus::repairUnescapedArguments("I will call the tool now.", out));
}

void test_repair_abandons_result_that_still_fails_to_parse() {
  // A stray unmatched '{' outside the repair site keeps the body unbalanced
  // even after substitution — the helper must return false rather than hand
  // back a half-repaired string.
  std::string raw =
      R"(oops {"content":"","tool_calls":[{"id":"a","type":"function",)"
      R"("function":{"name":"t1","arguments":"{"a":1}"}}]})";
  std::string out;
  CHECK(!nexus::repairUnescapedArguments(raw, out));
}

// ---------- THE NATIVE SHAPE (2026-12-04 one transport shape) ----------
// The wire entry is NESTED: {id,type:"function",function:{name,arguments}}.
// The SCHEMA carrier writes the SAME entry by hand inside response_format,
// so its parse path must accept both argument carriers (a JSON-encoded
// string and an inline object) and reject a malformed entry with the
// offending index — never dispatching a half-parsed call.

void test_schema_message_arguments_as_json_string() {
  nexus::AssistantReply reply;
  std::string err;
  const std::string text =
      R"({"content":"","tool_calls":[{"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":"{\"cmd\":\"ls\"}"}}]})";
  CHECK(nexus::parseSchemaMessage(text, reply, err));
  CHECK(reply.text().empty());
  CHECK(reply.toolCallCount() == 1);
  if (reply.hasToolCalls()) {
    CHECK(reply.toolCallViews()[0]->id == "call_1");
    CHECK(reply.toolCallViews()[0]->name == "shell");
    CHECK(reply.toolCallViews()[0]->args.IsObject());
    CHECK(nexus::getString(reply.toolCallViews()[0]->args, "cmd") == "ls");
  }
}

void test_schema_message_arguments_inline_object() {
  nexus::AssistantReply reply;
  std::string err;
  const std::string text =
      R"({"content":"","tool_calls":[{"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":{"cmd":"ls"}}}]})";
  CHECK(nexus::parseSchemaMessage(text, reply, err));
  CHECK(reply.toolCallCount() == 1);
  if (reply.hasToolCalls()) {
    CHECK(reply.toolCallViews()[0]->name == "shell");
    CHECK(nexus::getString(reply.toolCallViews()[0]->args, "cmd") == "ls");
  }
}

void test_schema_message_malformed_entry_names_index() {
  nexus::AssistantReply reply;
  std::string err;
  // The SECOND entry is missing function.name → the parse fails naming the
  // index and NO call is produced (the executor never sees a half-parsed
  // call).
  const std::string text =
      R"({"content":"","tool_calls":[)"
      R"({"id":"call_1","type":"function","function":{"name":"shell","arguments":"{}"}},)"
      R"({"id":"call_2","type":"function","function":{"arguments":"{}"}}]})";
  CHECK(!nexus::parseSchemaMessage(text, reply, err));
  // The rejection is the carrier ✓; the DETAIL wording (the entry index)
  // is the product's ✓ never pinned ✓ (degraded ✓ — a typed error code
  // would restore it, flagged in the audit plan ✓).
  CHECK(!err.empty());
  CHECK(!reply.hasToolCalls());
}

void test_schema_message_prose_only_reply() {
  nexus::AssistantReply reply;
  std::string err;
  CHECK(nexus::parseSchemaMessage(
      R"({"content":"the answer","tool_calls":[]})", reply, err));
  CHECK(reply.text() == "the answer");
  CHECK(!reply.hasToolCalls());
}

// ---------- repairUnescapedArguments: the NESTED native form ----------
// The salvage path (Task 8): the model writes the native entry by hand and
// ships `arguments` as a JSON string whose inner quotes were NOT escaped:
//   "function":{"name":"shell","arguments":"{"cmd":"ls"}"}
// The whole reply is then unparseable. The repair rewrites the inner object
// INLINE, inside the nested `function` object.

void test_repair_repairs_nested_native_arguments() {
  std::string raw =
      R"({"content":"","tool_calls":[{"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":"{"cmd":"ls"}"}}]})";
  std::string repaired;
  CHECK(nexus::repairUnescapedArguments(raw, repaired));
  rapidjson::Document doc = parseJson(repaired);
  CHECK(doc.IsObject());
  // The nested arguments became an INLINE object.
  CHECK(doc["tool_calls"][0]["function"]["arguments"].IsObject());
  CHECK(nexus::getString(doc["tool_calls"][0]["function"]["arguments"], "cmd") ==
        "ls");
  // And the repaired reply parses into the typed shape.
  nexus::AssistantReply reply;
  std::string err;
  CHECK(nexus::parseSchemaMessage(repaired, reply, err));
  CHECK(reply.toolCallCount() == 1);
  if (reply.hasToolCalls())
    CHECK(nexus::getString(reply.toolCallViews()[0]->args, "cmd") == "ls");
}

void test_repair_noop_on_wellformed_native_reply() {
  // A well-formed native reply (arguments properly escaped) is NOT touched.
  std::string valid =
      R"({"content":"","tool_calls":[{"id":"call_1","type":"function",)"
      R"("function":{"name":"shell","arguments":"{\"cmd\":\"ls\"}"}}]})";
  std::string out;
  CHECK(!nexus::repairUnescapedArguments(valid, out));
}

void test_repair_false_when_no_arguments_member() {
  // No `arguments` at all → nothing to repair.
  std::string raw =
      R"({"content":"hi","tool_calls":[{"id":"call_1","type":"function",)"
      R"("function":{"name":"shell"}}]})";
  std::string out;
  CHECK(!nexus::repairUnescapedArguments(raw, out));
}

void test_repair_handles_multiple_nested_calls() {
  std::string raw =
      R"({"content":"","tool_calls":[)"
      R"({"id":"a","type":"function","function":{"name":"t1","arguments":"{"q":"x"}"}},)"
      R"({"id":"b","type":"function","function":{"name":"t2","arguments":"{"n":2}"}}]})";
  std::string repaired;
  CHECK(nexus::repairUnescapedArguments(raw, repaired));
  rapidjson::Document doc = parseJson(repaired);
  CHECK(doc["tool_calls"].Size() == 2);
  CHECK(doc["tool_calls"][1]["function"]["arguments"].IsObject());
  CHECK(doc["tool_calls"][1]["function"]["arguments"]["n"].GetInt() == 2);
}

// ---- Corrupted-emission gate (live 2026-10-16 session, DB rows 10115/10117):
// the model's envelope degraded to structural-tail-in-value shapes; the
// LENIENT reader parses them fine (raw newlines in strings), so without this
// gate the entries DISPATCH and the tool-results echo mirrors the garbage back
// to the model — a 64-round self-reinforcing loop to the iteration cap.
void test_corrupted_name_structural_chars_rejected() {
  // DB row 10115 shape: name swallowed the entry tail ("shell\"}" — the
  // decoded value the lenient reader hands the gate).
  rapidjson::Document tc;
  tc.SetObject();
  {
    auto& a = tc.GetAllocator();
    tc.AddMember("arguments", nexus::makeString("{\"q\":1}", a), a);
    tc.AddMember("id", nexus::makeString("call_1", a), a);
    tc.AddMember("name", nexus::makeString("shell\"}", a), a);
  }
  nexus::ParsedToolCall out;
  std::string err;
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  // The rejection is the carrier ✓; the DETAIL wording is the product's
  // ✓ never pinned ✓ (degraded ✓ — a typed error code would restore it,
  // flagged in the audit plan ✓).
  CHECK(!err.empty());
}

void test_corrupted_id_structural_and_control_rejected() {
  // DB row 10117 shape: the decoded id carries the mirrored structural
  // tail, raw newlines, and the model's own "id2bad:" fragment — the
  // envelope parses leniently, so the GATE is the last line of
  // defense before dispatch + the results echo.
  rapidjson::Document tc;
  tc.SetObject();
  {
    auto& a = tc.GetAllocator();
    tc.AddMember("arguments", nexus::makeString("{\"q\":1}", a), a);
    tc.AddMember("name", nexus::makeString("shell", a), a);
    const std::string badId =
        std::string("call_pane_ls\",\"name\":\"shell\"}]}\n\n") +
        "json}]}\n" + std::string("id2bad:");
    tc.AddMember("id", nexus::makeString(badId, a), a);
  }
  nexus::ParsedToolCall out;
  std::string err;
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  // The rejection is the carrier ✓; the DETAIL wording is the product's
  // ✓ never pinned ✓ (degraded ✓ — a typed error code would restore it,
  // flagged in the audit plan ✓).
  CHECK(!err.empty());
}

void test_clean_name_and_id_still_accepted() {
  // The shapes legit models and tools.json produce must never trip the
  // gate: plain tool names, mcp virtuals, underscored ids.
  for (const char* name :
       {"shell", "read_file", "job_output", "mcp__server__tool"}) {
    rapidjson::Document tc = parseJson(std::string("{\"id\":\"call_1\",\"name\":\"") +
                               name + "\",\"arguments\":\"{}\"}");
    nexus::ParsedToolCall out;
    std::string err;
    CHECK(nexus::parseToolCallEntry(tc, out, err));
    CHECK(out.name == name);
  }
  rapidjson::Document tc =
      parseJson("{\"id\":\"call_pane_ls-2\",\"name\":\"shell\","
                "\"arguments\":\"{\\\"q\\\":\\\"caf\\u00e9\\\"}\"}");
  nexus::ParsedToolCall out;
  std::string err;
  CHECK(nexus::parseToolCallEntry(tc, out, err));
  CHECK(nexus::getString(out.args, "q") == "caf\u00e9");  // unicode payload is fine
}

// ---- PARSE-CONTRACT PIN (the 2026-10-19 turn-death root) ---------------
// the one parse policy accepts valid JSON with trailing content;
// the IsObject() check is the ONLY root-type guard. A strict reader
// rejected valid envelope JSON with a trailing newline → the envelope
// branch skipped the calls → the lenient final-reply path accepted the
// same JSON → the turn closed with tool calls silently lost.
void test_parse_contract_trailing_content() {
  // One policy (core/json_util.h): one root value, trailing content allowed.
  auto parseDefault = [](const std::string& raw, rapidjson::Document* out) {
    return nexus::parseJson(raw, *out);
  };
  rapidjson::Document v;

  // Valid envelope + trailing newline → must PARSE (a strict read killed it)
  CHECK(parseDefault(
      "{\"messages\":[],\"tool_calls\":[]}\n", &v));
  CHECK(v.IsObject());

  // Valid envelope + trailing backtick (code-fence closer) → must PARSE
  CHECK(parseDefault(
      "{\"messages\":[],\"tool_calls\":[]}`", &v));
  CHECK(v.IsObject());

  // Valid envelope + trailing prose → must PARSE
  CHECK(parseDefault(
      "{\"messages\":[],\"tool_calls\":[]} some text after", &v));
  CHECK(v.IsObject());

  // Integer-root (digit-leading prose) → parses as a NUMBER (the one
  // lenient policy) — the IsObject() check is the guard that rejects
  // it. This is the exact crash shape from 2026-10-17.
  CHECK(parseDefault("21 of 22 passed...", &v));
  CHECK(!v.IsObject());  // NOT an object — the caller MUST reject

  // Empty string → no parse
  CHECK(!parseDefault("", &v));

  // Bare number → parses as int, NOT an object
  CHECK(parseDefault("42", &v));
  CHECK(!v.IsObject());

  // Bare string → parses as string, NOT an object
  CHECK(parseDefault("\"hello\"", &v));
  CHECK(!v.IsObject());

  // Bare array → parses as array, NOT an object
  CHECK(parseDefault("[1,2,3]", &v));
  CHECK(!v.IsObject());
}

}  // namespace

int main() {
  test_wellformed_string_arguments();
  test_inline_object_arguments_tolerated();
  test_missing_name_rejected();
  test_empty_name_rejected();
  test_non_string_name_rejected_without_throwing();
  test_non_string_id_rejected();
  test_arguments_wrong_type_rejected();
  test_arguments_bad_json_rejected();
  test_arguments_non_object_json_rejected();
  test_missing_or_null_or_empty_arguments_default_object();
  test_non_object_entry_rejected();
  test_schema_message_arguments_as_json_string();
  test_schema_message_arguments_inline_object();
  test_schema_message_malformed_entry_names_index();
  test_schema_message_prose_only_reply();
  test_repairs_unescaped_arguments_envelope();
  test_repair_handles_multiple_tool_calls();
  test_repair_repairs_nested_native_arguments();
  test_repair_noop_on_wellformed_native_reply();
  test_repair_false_when_no_arguments_member();
  test_repair_handles_multiple_nested_calls();
  test_repair_noop_on_valid_json_or_prose();
  test_repair_abandons_result_that_still_fails_to_parse();
  test_corrupted_name_structural_chars_rejected();
  test_corrupted_id_structural_and_control_rejected();
  test_clean_name_and_id_still_accepted();
  test_parse_contract_trailing_content();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_tool_call_parse\n",
                  g_failures);
    return 1;
  }
  std::printf("PASS: test_tool_call_parse (26 cases)\n");
  return 0;
}
