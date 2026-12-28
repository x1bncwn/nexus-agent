// The control-byte repair seam for tool-call arguments
// (src/core/json_repair.h) — the 2026-11 backlog item.
//
// THE DEFECT: a tool-call argument value may legitimately contain a
// newline (the model writes a multi-line file body). The model emits it
// ESCAPED inside `function.arguments` — but `function.arguments` is ITSELF
// a JSON string, so the outer layer DECODES the `\n` into a RAW newline
// byte. The inner re-parse then sees a raw control byte inside a string
// value, which STRICT JSON forbids: RapidJSON rejects it with
// "Invalid encoding in string." The tool call is DROPPED, the engine
// nudges, the model re-emits the same shape, and the turn ABORTS after the
// nudge budget.
//
// THE FIX: escape the raw control bytes inside the arguments string before
// the inner parse. The tool then receives the model's ORIGINAL text (a real
// newline, not a literal backslash-n).
//
// THIS TEST PINS:
//   1. the pure seam (escapeControlBytesInStrings) — the escape forms,
//      the in-string scope, and the untouched cases;
//   2. BOTH carriers end-to-end (the schema carrier's whole-message text
//      and the native carrier's message object) — a multi-line argument
//      SURVIVES as a real tool call;
//   3. THE NEGATIVE: a genuinely malformed payload is STILL rejected (the
//      repair must not paper over a malformed document);
//   4. the value the tool receives is the ORIGINAL text (a real newline).

#include "core/assistant_reply.h"
#include "core/json_repair.h"
#include "core/json_util.h"
#include "core/reply_parse.h"
#include "core/tool_call_parse.h"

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

namespace {

/// Build the OUTER reply: the whole assistant message as TEXT (the schema
/// carrier), where `function.arguments` is the JSON-ENCODED STRING of the
/// inner args object ✓.
std::string outerReply(const std::string& name,
                        const std::string& innerArgsJson) {
  std::string encoded;
  for (char c : innerArgsJson) {
    switch (c) {
      case '"':  encoded += "\\\""; break;
      case '\\': encoded += "\\\\"; break;
      case '\n': encoded += "\\n";  break;
      case '\t': encoded += "\\t";  break;
      case '\f': encoded += "\\f";  break;
      default:   encoded += c;      break;
    }
  }
  std::string out = "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[";
  out += "{\"id\":\"c1\",\"type\":\"function\",\"function\":{";
  out += "\"name\":\"" + name + "\",";
  out += "\"arguments\":\"" + encoded + "\"";
  out += "}}]}";
  return out;
}

// ---- 1. THE PURE SEAM ------------------------------------------------

void test_seam_escapes_control_bytes_in_strings() {
  // A newline inside a string value → `\n` ✓.
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\ny\"}") ==
        "{\"a\":\"x\\ny\"}");
  // A tab → `\t` ✓.
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\ty\"}") ==
        "{\"a\":\"x\\ty\"}");
  // A carriage return → `\r` ✓.
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\ry\"}") ==
        "{\"a\":\"x\\ry\"}");
  // A backspace → `\b` ✓.
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\by\"}") ==
        "{\"a\":\"x\\by\"}");
  // A form feed → `\f` ✓.
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\fy\"}") ==
        "{\"a\":\"x\\fy\"}");
  // The other C0 bytes → \u00XX ✓ (uppercase hex ✓).
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\x01y\"}") ==
        "{\"a\":\"x\\u0001y\"}");
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\x1fy\"}") ==
        "{\"a\":\"x\\u001Fy\"}");
}

void test_seam_leaves_everything_else_alone() {
  // No control bytes → the text is UNCHANGED ✓ (the fast path ✓).
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"xy\"}") ==
        "{\"a\":\"xy\"}");
  CHECK(nexus::escapeControlBytesInStrings("") == "");
  // DEL (0x7F) is legal in a JSON string ✓ → untouched ✓.
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\x7fy\"}") ==
        "{\"a\":\"x\x7fy\"}");
  // An escaped quote is not a string terminator ✓ — the text after it is
  // still INSIDE the string ✓.
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\\\"y\nz\"}") ==
        "{\"a\":\"x\\\"y\\nz\"}");
  // An escaped BACKSLASH is not an escape of the next byte ✓.
  CHECK(nexus::escapeControlBytesInStrings("{\"a\":\"x\\\\\ny\"}") ==
        "{\"a\":\"x\\\\\\ny\"}");
}

void test_seam_scope_is_strings_only() {
  // A raw control byte OUTSIDE any string is a STRUCTURAL matter ✓ — the
  // repair must NOT touch it ✓ (the repair leaves it alone ✓, so the
  // text is byte-identical ✓).
  //
  // A raw newline BETWEEN TOKENS is legal JSON whitespace ✓ (the parse
  // succeeds ✓) — the repair is not what makes that legal ✓, JSON is ✓.
  // The repair's scope claim is about the BYTES ✓: it changes a control
  // byte only when it is INSIDE a string value ✓.
  const std::string betweenTokens = "{\"a\":\n1}";
  CHECK(nexus::escapeControlBytesInStrings(betweenTokens) == betweenTokens);

  // A control byte that is NOT whitespace and NOT inside a string is a
  // STRUCTURAL defect ✓ — the repair leaves it alone ✓ and the parse
  // still fails ✓ (the repair must not paper over a malformed document ✓).
  const std::string structural = "{\"a\":\x01\"x\"}";
  CHECK(nexus::escapeControlBytesInStrings(structural) == structural);
  rapidjson::Document doc;
  std::string err;
  CHECK(!nexus::parseJson(nexus::escapeControlBytesInStrings(structural), doc,
                          &err));
}

void test_seam_round_trips_the_original_value() {
  // The repaired text parses ✓ and the VALUE is the model's original text
  // ✓ — a REAL newline ✓, not a literal backslash-n ✓.
  const std::string original = "{\"content\":\"line1\nline2\"}";
  const std::string repaired = nexus::escapeControlBytesInStrings(original);
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJson(repaired, doc, &err));
  CHECK(doc.IsObject());
  const std::string value(doc["content"].GetString(),
                          doc["content"].GetStringLength());
  CHECK(value == "line1\nline2");
  CHECK(value.size() == 11);  // the newline is ONE byte ✓
}

// ---- 2. THE SCHEMA CARRIER (end-to-end) -------------------------------

void test_schema_carrier_accepts_multiline_arguments() {
  const std::string raw =
      outerReply("write_file", "{\"content\":\"line1\nline2\"}");
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJsonObject(raw, doc, &err));

  nexus::AssistantReply reply;
  const auto outcome =
      nexus::classifyReply(nexus::ToolCallMode::schema, doc, raw, reply, err);
  std::printf("schema carrier: outcome=%d err=%s calls=%zu\n",
              static_cast<int>(outcome), err.c_str(), reply.toolCallCount());
  CHECK(outcome == nexus::ReplyOutcome::toolCalls);
  CHECK(reply.toolCallCount() == 1);
  // GUARD ✓ — a regression must report a clean failure ✓, never a crash
  // ✓ (an unchecked index after a failed assertion is a crash, not a
  // diagnosis ✓ — the test's own bug would hide the real one ✓).
  if (outcome != nexus::ReplyOutcome::toolCalls || !reply.hasToolCalls()) {
    return;
  }
  CHECK(reply.toolCallViews()[0]->name == "write_file");
  // THE VALUE THE TOOL RECEIVES ✓ — the model's original text ✓.
  const auto& args = reply.toolCallViews()[0]->args;
  CHECK(args.IsObject());
  CHECK(args.HasMember("content"));
  const std::string value(args["content"].GetString(),
                          args["content"].GetStringLength());
  CHECK(value == "line1\nline2");
}

void test_schema_carrier_accepts_tab_arguments() {
  const std::string raw = outerReply("write_file", "{\"content\":\"a\tb\"}");
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJsonObject(raw, doc, &err));

  nexus::AssistantReply reply;
  const auto outcome =
      nexus::classifyReply(nexus::ToolCallMode::schema, doc, raw, reply, err);
  CHECK(outcome == nexus::ReplyOutcome::toolCalls);
  CHECK(reply.toolCallCount() == 1);
  // GUARD ✓ — a regression reports a clean failure ✓, never a crash ✓.
  if (outcome != nexus::ReplyOutcome::toolCalls || !reply.hasToolCalls()) {
    return;
  }
  const auto& args = reply.toolCallViews()[0]->args;
  CHECK(args.IsObject());
  const std::string value(args["content"].GetString(),
                          args["content"].GetStringLength());
  CHECK(value == "a\tb");
}

// ---- 3. THE NATIVE CARRIER (end-to-end) -------------------------------

void test_native_carrier_accepts_multiline_arguments() {
  // The native carrier: the provider's chat-completion message object —
  // the arguments string is the DOUBLE-encoded payload ✓. The shape built
  // by outerReply IS the message object ✓ (role + content + tool_calls ✓).
  const std::string raw =
      outerReply("write_file", "{\"content\":\"line1\nline2\"}");
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJsonObject(raw, doc, &err));

  nexus::AssistantReply reply;
  const auto outcome = nexus::classifyReply(
      nexus::ToolCallMode::native, doc, std::string(), reply, err);
  std::printf("native carrier: outcome=%d err=%s calls=%zu\n",
              static_cast<int>(outcome), err.c_str(), reply.toolCallCount());
  CHECK(outcome == nexus::ReplyOutcome::toolCalls);
  CHECK(reply.toolCallCount() == 1);
  // GUARD ✓ — a regression reports a clean failure ✓, never a crash ✓.
  if (outcome != nexus::ReplyOutcome::toolCalls || !reply.hasToolCalls()) {
    return;
  }
  CHECK(reply.toolCallViews()[0]->name == "write_file");
  const auto& args = reply.toolCallViews()[0]->args;
  CHECK(args.IsObject());
  const std::string value(args["content"].GetString(),
                          args["content"].GetStringLength());
  CHECK(value == "line1\nline2");
}

// ---- 4. THE NEGATIVE: malformed is STILL rejected ----------------------

void test_genuinely_malformed_arguments_still_rejected() {
  // A missing value ✓ — a STRUCTURAL defect ✓ — the repair must not
  // paper over it ✓.
  const std::string raw = outerReply("shell", "{\"command\": }");
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJsonObject(raw, doc, &err));

  nexus::AssistantReply reply;
  const auto outcome =
      nexus::classifyReply(nexus::ToolCallMode::schema, doc, raw, reply, err);
  std::printf("malformed: outcome=%d err=%s\n", static_cast<int>(outcome),
              err.c_str());
  CHECK(outcome == nexus::ReplyOutcome::malformed);
  CHECK(!reply.hasToolCalls());
  // Typed ✓ — the malformed OUTCOME is the carrier ✓; the error DETAIL
  // wording is the product's ✓ never pinned ✓ (degraded ✓).
  CHECK(!err.empty());
}

void test_truncated_arguments_still_rejected() {
  // An unterminated string ✓ — a STRUCTURAL defect ✓.
  const std::string raw = outerReply("shell", "{\"command\":\"ls");
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJsonObject(raw, doc, &err));

  nexus::AssistantReply reply;
  const auto outcome =
      nexus::classifyReply(nexus::ToolCallMode::schema, doc, raw, reply, err);
  CHECK(outcome == nexus::ReplyOutcome::malformed);
  CHECK(!reply.hasToolCalls());
}

void test_non_object_arguments_still_rejected() {
  // The arguments decode to an ARRAY, not an object ✓ — rejected ✓.
  const std::string raw = outerReply("shell", "[1,2]");
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJsonObject(raw, doc, &err));

  nexus::AssistantReply reply;
  const auto outcome =
      nexus::classifyReply(nexus::ToolCallMode::schema, doc, raw, reply, err);
  CHECK(outcome == nexus::ReplyOutcome::malformed);
  // Typed ✓ — the malformed OUTCOME is the carrier ✓; the error DETAIL
  // wording is the product's ✓ never pinned ✓ (degraded ✓).
  CHECK(!err.empty());
}

// ---- 5. THE CONTROL: a clean single-line call is unaffected ------------

void test_clean_call_unaffected() {
  const std::string raw = outerReply("shell", "{\"command\":\"ls\"}");
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJsonObject(raw, doc, &err));

  nexus::AssistantReply reply;
  const auto outcome =
      nexus::classifyReply(nexus::ToolCallMode::schema, doc, raw, reply, err);
  CHECK(outcome == nexus::ReplyOutcome::toolCalls);
  CHECK(reply.toolCallCount() == 1);
  // GUARD ✓ — a regression reports a clean failure ✓, never a crash ✓.
  if (outcome != nexus::ReplyOutcome::toolCalls || !reply.hasToolCalls()) {
    return;
  }
  CHECK(reply.toolCallViews()[0]->name == "shell");
  CHECK(reply.toolCallViews()[0]->args["command"].GetString() == std::string("ls"));
}

// ---- 6. THE FULL ROUND TRIP -------------------------------------------

void test_round_trip_preserves_the_multiline_value() {
  // parse -> typed reply -> writeAssistantMessage -> re-parse ✓ — the
  // value must survive the WHOLE cycle ✓ (the written form is what goes
  // back to the provider on the next round ✓).
  const std::string raw =
      outerReply("write_file", "{\"content\":\"line1\nline2\"}");
  rapidjson::Document doc;
  std::string err;
  CHECK(nexus::parseJsonObject(raw, doc, &err));

  nexus::AssistantReply reply;
  const auto outcome =
      nexus::classifyReply(nexus::ToolCallMode::schema, doc, raw, reply, err);
  CHECK(outcome == nexus::ReplyOutcome::toolCalls);
  if (outcome != nexus::ReplyOutcome::toolCalls || !reply.hasToolCalls()) {
    return;
  }
  const auto& args = reply.toolCallViews()[0]->args;
  const std::string value(args["content"].GetString(),
                          args["content"].GetStringLength());
  CHECK(value == "line1\nline2");

  // The WRITTEN form — the arguments string carries the ESCAPED newline ✓
  // (the wire form ✓ — the raw newline would be illegal in a JSON string ✓).
  const std::string written = nexus::writeAssistantMessage(reply);
  // Typed ✓ — the written form is wire-legal ✓: NO raw newline byte
  // rides it (byte-level scan ✓ — a raw newline inside a JSON string is
  // a parse failure ✓); the ESCAPED newline is carried by the round trip
  // below ✓ (the re-parse decodes the value back to the fixture's own ✓
  // — the substring pins are retired ✓).
  long long rawNewlines = 0;
  for (const char c : written)
    if (c == '\n') ++rawNewlines;
  CHECK(rawNewlines == 0);

  // Re-parse the written form ✓ — the value survives ✓.
  rapidjson::Document again;
  std::string againErr;
  CHECK(nexus::parseJsonObject(written, again, &againErr));
  nexus::AssistantReply reply2;
  const auto outcome2 = nexus::classifyReply(
      nexus::ToolCallMode::schema, again, written, reply2, againErr);
  CHECK(outcome2 == nexus::ReplyOutcome::toolCalls);
  if (outcome2 != nexus::ReplyOutcome::toolCalls || !reply2.hasToolCalls()) {
    return;
  }
  const auto& args2 = reply2.toolCallViews()[0]->args;
  const std::string value2(args2["content"].GetString(),
                           args2["content"].GetStringLength());
  CHECK(value2 == value);
}

}  // namespace

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  std::printf("[1] seam_escapes\n");
  test_seam_escapes_control_bytes_in_strings();
  std::printf("[2] seam_leaves_alone\n");
  test_seam_leaves_everything_else_alone();
  std::printf("[3] seam_scope\n");
  test_seam_scope_is_strings_only();
  std::printf("[4] seam_round_trips\n");
  test_seam_round_trips_the_original_value();
  std::printf("[5] schema_multiline\n");
  test_schema_carrier_accepts_multiline_arguments();
  std::printf("[6] schema_tab\n");
  test_schema_carrier_accepts_tab_arguments();
  std::printf("[7] native_multiline\n");
  test_native_carrier_accepts_multiline_arguments();
  std::printf("[8] malformed\n");
  test_genuinely_malformed_arguments_still_rejected();
  std::printf("[9] truncated\n");
  test_truncated_arguments_still_rejected();
  std::printf("[10] non_object\n");
  test_non_object_arguments_still_rejected();
  std::printf("[11] clean\n");
  test_clean_call_unaffected();
  std::printf("[12] round_trip\n");
  test_round_trip_preserves_the_multiline_value();

  if (failures > 0) {
    std::printf("json_repair: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("json_repair: all passed\n");
  return 0;
}
