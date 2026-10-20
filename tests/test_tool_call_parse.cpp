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
//     tc.get("name","").asString() path threw Json::Exception here).
//  8. Missing/null/empty "arguments" default to an empty object.
//  9. Non-object entry (bare string / number element) → rejected.
// 10. PARSE-CONTRACT PIN (the 2026-10-19 premature-turn-death root):
//     jsoncpp's DEFAULT CharReaderBuilder (NO failIfExtra) accepts a
//     valid JSON object with trailing content (newline, backtick, prose)
//     — the strict failIfExtra=true setting rejected these, and the
//     tool-call envelope was silently lost. The isObject() check IS
//     the integer-root guard; failIfExtra was overkill.
#include "tool_call_parse.h"

#include <json/json.h>

#include <cstdio>
#include <sstream>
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

Json::Value parseJson(const std::string& s) {
  Json::Value v;
  Json::CharReaderBuilder b;
  std::istringstream iss(s);
  std::string errs;
  Json::parseFromStream(b, iss, &v, &errs);
  return v;
}

void test_wellformed_string_arguments() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value tc = parseJson(
      R"({"id":"call_1","name":"search_messages","arguments":"{\"query\":\"hello\"}"})");
  CHECK(nexus::parseToolCallEntry(tc, out, err));
  CHECK(out.name == "search_messages");
  CHECK(out.id == "call_1");
  CHECK(out.args.isObject());
  CHECK(out.args["query"].asString() == "hello");
}

void test_inline_object_arguments_tolerated() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value tc = parseJson(
      R"({"name":"get_channel_history","arguments":{"channel":"#test"}})");
  CHECK(nexus::parseToolCallEntry(tc, out, err));
  CHECK(out.name == "get_channel_history");
  CHECK(out.args["channel"].asString() == "#test");
}

void test_missing_name_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value tc = parseJson(R"({"id":"c1","arguments":"{}"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  CHECK(err.find("name") != std::string::npos);
}

void test_empty_name_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value tc = parseJson(R"({"name":"","arguments":"{}"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
}

void test_non_string_name_rejected_without_throwing() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value tc = parseJson(R"({"name":42,"arguments":"{}"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));  // old code threw Json::Exception here
}

void test_non_string_id_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value tc =
      parseJson(R"({"id":7,"name":"web_search","arguments":"{}"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  CHECK(err.find("id") != std::string::npos);
}

void test_arguments_wrong_type_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value tc = parseJson(R"({"name":"shell","arguments":[1,2]})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
}

void test_arguments_bad_json_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value tc =
      parseJson(R"({"name":"shell","arguments":"{not json"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  CHECK(err.find("valid JSON") != std::string::npos);
}

void test_arguments_non_object_json_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value tc = parseJson(R"({"name":"shell","arguments":"[1,2]"})");
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  CHECK(err.find("object") != std::string::npos);
}

void test_missing_or_null_or_empty_arguments_default_object() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value missing = parseJson(R"({"name":"a"})");
  CHECK(nexus::parseToolCallEntry(missing, out, err));
  CHECK(out.args.isObject() && out.args.empty());

  Json::Value nul = parseJson(R"({"name":"b","arguments":null})");
  CHECK(nexus::parseToolCallEntry(nul, out, err));
  CHECK(out.args.isObject() && out.args.empty());

  Json::Value emptyStr = parseJson(R"({"name":"c","arguments":""})");
  CHECK(nexus::parseToolCallEntry(emptyStr, out, err));
  CHECK(out.args.isObject() && out.args.empty());
}

void test_non_object_entry_rejected() {
  nexus::ParsedToolCall out;
  std::string err;
  Json::Value bare = parseJson(R"("just a string")");
  CHECK(!nexus::parseToolCallEntry(bare, out, err));

  Json::Value num = parseJson("42");
  CHECK(!nexus::parseToolCallEntry(num, out, err));
}

// ---------- repairUnescapedArguments ----------
// Live failure (stealth/ox-alpha via OpenRouter, 2026-08-22): the model
// emitted arguments as a JSON string with UNESCAPED inner quotes, making the
// whole envelope unparseable and burning the nudge loop on a shape it would
// never fix.

void test_repairs_unescaped_arguments_envelope() {
  std::string raw =
      R"({"messages":[],"tool_calls":[{"id":"call_1","name":"get_current_time",)"
      R"("arguments":"{"timezone": "America/New_York"}"}]})";
  std::string repaired;
  CHECK(nexus::repairUnescapedArguments(raw, repaired));
  Json::Value env = parseJson(repaired);
  CHECK(env.isMember("tool_calls"));
  nexus::ParsedToolCall out;
  std::string err;
  CHECK(nexus::parseToolCallEntry(env["tool_calls"][0], out, err));
  CHECK(out.name == "get_current_time");
  CHECK(out.args["timezone"].asString() == "America/New_York");
}

void test_repair_handles_multiple_tool_calls() {
  std::string raw =
      R"({"messages":[],"tool_calls":[)"
      R"({"id":"a","name":"t1","arguments":"{"q":"x"}"},)"
      R"({"id":"b","name":"t2","arguments":"{"n":2}"}]})";
  std::string repaired;
  CHECK(nexus::repairUnescapedArguments(raw, repaired));
  Json::Value env = parseJson(repaired);
  CHECK(env["tool_calls"].size() == 2);
  CHECK(env["tool_calls"][1]["arguments"]["n"].asInt() == 2);
}

void test_repair_noop_on_valid_json_or_prose() {
  // Already-valid envelope (string arguments properly escaped) → untouched.
  std::string valid =
      R"({"messages":[{"message":"hi"}],"tool_calls":[]})";
  std::string out;
  CHECK(!nexus::repairUnescapedArguments(valid, out));

  // Prose with no candidate pattern → untouched.
  CHECK(!nexus::repairUnescapedArguments("I will call the tool now.", out));
}

void test_repair_abandons_result_that_still_fails_to_parse() {
  // A stray unmatched '{' outside the repair site keeps the body unbalanced
  // even after substitution — the helper must return false rather than hand
  // back a half-repaired string.
  std::string raw = "oops {\"arguments\":\"{\"a\":1}\"";
  std::string out;
  CHECK(!nexus::repairUnescapedArguments(raw, out));
}

// ---- Corrupted-emission gate (live 2026-10-16 session, DB rows 10115/10117):
// the model's envelope degraded to structural-tail-in-value shapes; jsoncpp's
// LENIENT reader parses them fine (raw newlines in strings), so without this
// gate the entries DISPATCH and the tool-results echo mirrors the garbage back
// to the model — a 64-round self-reinforcing loop to the iteration cap.
void test_corrupted_name_structural_chars_rejected() {
  // DB row 10115 shape: name swallowed the entry tail ("shell\"}" — the
  // decoded value jsoncpp hands the gate).
  Json::Value tc(Json::objectValue);
  tc["arguments"] = "{\"q\":1}";
  tc["id"] = "call_1";
  tc["name"] = "shell\"}";
  nexus::ParsedToolCall out;
  std::string err;
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  CHECK(err.find("structural") != std::string::npos);
}

void test_corrupted_id_structural_and_control_rejected() {
  // DB row 10117 shape: the decoded id carries the mirrored structural
  // tail, raw newlines, and the model's own "id2bad:" fragment — jsoncpp
  // parses the envelope leniently, so the GATE is the last line of
  // defense before dispatch + the results echo.
  Json::Value tc(Json::objectValue);
  tc["arguments"] = "{\"q\":1}";
  tc["name"] = "shell";
  tc["id"] = std::string("call_pane_ls\",\"name\":\"shell\"}]}\n\n") +
             "json}]}\n" + std::string("id2bad:");
  nexus::ParsedToolCall out;
  std::string err;
  CHECK(!nexus::parseToolCallEntry(tc, out, err));
  CHECK(err.find("structural") != std::string::npos);
}

void test_clean_name_and_id_still_accepted() {
  // The shapes legit models and tools.json produce must never trip the
  // gate: plain tool names, mcp virtuals, underscored ids.
  for (const char* name :
       {"shell", "read_file", "job_output", "mcp__server__tool"}) {
    Json::Value tc = parseJson(std::string("{\"id\":\"call_1\",\"name\":\"") +
                               name + "\",\"arguments\":\"{}\"}");
    nexus::ParsedToolCall out;
    std::string err;
    CHECK(nexus::parseToolCallEntry(tc, out, err));
    CHECK(out.name == name);
  }
  Json::Value tc =
      parseJson("{\"id\":\"call_pane_ls-2\",\"name\":\"shell\","
                "\"arguments\":\"{\\\"q\\\":\\\"caf\\u00e9\\\"}\"}");
  nexus::ParsedToolCall out;
  std::string err;
  CHECK(nexus::parseToolCallEntry(tc, out, err));
  CHECK(out.args["q"].asString() == "caf\u00e9");  // unicode payload is fine
}

// ---- PARSE-CONTRACT PIN (the 2026-10-19 turn-death root) ---------------
// jsoncpp's DEFAULT builder accepts valid JSON with trailing content;
// the isObject() check is the ONLY root-type guard. failIfExtra=true
// rejected valid envelope JSON with a trailing newline → the envelope
// branch skipped the calls → the lenient final-reply path accepted the
// same JSON → the turn closed with tool calls silently lost.
void test_parse_contract_trailing_content() {
  auto parseDefault = [](const std::string& raw, Json::Value* out) {
    Json::CharReaderBuilder b;  // NO failIfExtra — the default is lenient
    std::istringstream is(raw);
    std::string errs;
    return Json::parseFromStream(b, is, out, &errs);
  };
  Json::Value v;

  // Valid envelope + trailing newline → must PARSE (failIfExtra killed it)
  CHECK(parseDefault(
      "{\"messages\":[],\"tool_calls\":[]}\n", &v));
  CHECK(v.isObject());

  // Valid envelope + trailing backtick (code-fence closer) → must PARSE
  CHECK(parseDefault(
      "{\"messages\":[],\"tool_calls\":[]}`", &v));
  CHECK(v.isObject());

  // Valid envelope + trailing prose → must PARSE
  CHECK(parseDefault(
      "{\"messages\":[],\"tool_calls\":[]} some text after", &v));
  CHECK(v.isObject());

  // Integer-root (digit-leading prose) → parses as a NUMBER (jsoncpp's
  // lenient default) — the isObject() check is the guard that rejects
  // it. This is the exact crash shape from 2026-10-17.
  CHECK(parseDefault("21 of 22 passed...", &v));
  CHECK(!v.isObject());  // NOT an object — the caller MUST reject

  // Empty string → no parse
  CHECK(!parseDefault("", &v));

  // Bare number → parses as int, NOT an object
  CHECK(parseDefault("42", &v));
  CHECK(!v.isObject());

  // Bare string → parses as string, NOT an object
  CHECK(parseDefault("\"hello\"", &v));
  CHECK(!v.isObject());

  // Bare array → parses as array, NOT an object
  CHECK(parseDefault("[1,2,3]", &v));
  CHECK(!v.isObject());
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
  test_repairs_unescaped_arguments_envelope();
  test_repair_handles_multiple_tool_calls();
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
  std::printf("PASS: test_tool_call_parse (19 cases)\n");
  return 0;
}
