// Unit tests for the pure build-request-body helper. This is the seam
// between the rotator (which picks a Provider) and curl_easy_perform (which
// sends the body): no curl, no mutex, no i/o. Asserts that per-provider
// toggles flow into the request JSON correctly:
//   - max_tokens_param ("max_tokens" | "max_completion_tokens" | "max_output_tokens")
//   - send_top_k
//   - send_repetition_penalty
//   - send_presence_penalty
//   - send_response_format (response_format ALWAYS ships when configured+non-null)
//   - tools/tool_choice are NEVER emitted (manual tool-call design — the
//     model learns tool vocabulary from the system prompt and emits tool
//     calls inside the strict response_format envelope). The `tools` and
//     `sendToolChoice` parameters are kept on the signature for caller API
//     stability but are ignored.
#include "../src/core/build_request_body.h"

#include "core/assistant_reply.h"

#include <cstdio>
#include <string>

static int g_failures = 0;

#define CHECK(cond)                                                                          \
  do {                                                                                       \
    if (!(cond)) {                                                                           \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
      ++g_failures;                                                                          \
    }                                                                                        \
  } while (0)

#define CHECK_EQ(a, b)                                                                       \
  do {                                                                                       \
    auto _a = (a);                                                                           \
    auto _b = (b);                                                                           \
    if (!(_a == _b)) {                                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s != %s (%s vs %s)\n", __FILE__, __LINE__, #a, #b, \
                   "see-code", "see-code");                                                  \
      ++g_failures;                                                                          \
    }                                                                                        \
  } while (0)

namespace {

nexus::Provider defaultProvider() {
  nexus::Provider p;
  p.name = "test";
  p.apiUrl = "https://example.test/v1/chat/completions";
  p.apiKey = "ignored-here";
  p.model = "test-model";
  // The defaults from provider.h: temperature=0.2, topP=0.7, topK=20,
  // maxTokens=8192, presencePenalty=0.0, frequencyPenalty=0.0,
  // repetitionPenalty=1.0, seed=-1, maxTokensParam="max_tokens",
  // sendTopK=true, sendRepetitionPenalty=true, sendPresencePenalty=true,
  // sendFrequencyPenalty=true, sendSeed=false, sendResponseFormat=true.
  return p;
}

/// The SCHEMA carrier: the model writes the same native assistant message
/// inside response_format. Everything else is identical to the default.
nexus::Provider schemaProvider() {
  nexus::Provider p = defaultProvider();
  p.toolCallMode = nexus::ToolCallMode::schema;
  return p;
}

rapidjson::Document sampleMessages() {
  rapidjson::Document msgs;
  msgs.SetArray();
  auto& a = msgs.GetAllocator();
  rapidjson::Value m1(rapidjson::kObjectType);
  m1.AddMember("role", nexus::makeString("system", a), a);
  m1.AddMember("content", nexus::makeString("hi", a), a);
  msgs.PushBack(m1, a);
  rapidjson::Value m2(rapidjson::kObjectType);
  m2.AddMember("role", nexus::makeString("user", a), a);
  m2.AddMember("content", nexus::makeString("yo", a), a);
  msgs.PushBack(m2, a);
  return msgs;
}

rapidjson::Document sampleTools() {
  rapidjson::Document tools;
  tools.SetArray();
  auto& a = tools.GetAllocator();
  rapidjson::Value t(rapidjson::kObjectType);
  t.AddMember("type", nexus::makeString("function", a), a);
  rapidjson::Value fn(rapidjson::kObjectType);
  fn.AddMember("name", nexus::makeString("ping", a), a);
  t.AddMember("function", fn, a);
  tools.PushBack(t, a);
  return tools;
}

rapidjson::Document sampleResponseFormat() {
  rapidjson::Document rf;
  rf.SetObject();
  auto& a = rf.GetAllocator();
  rf.AddMember("type", nexus::makeString("json_schema", a), a);
  rapidjson::Value js(rapidjson::kObjectType);
  js.AddMember("name", nexus::makeString("reply", a), a);
  rf.AddMember("json_schema", js, a);
  return rf;
}

// Convenience: serialize for debug-print equality isn't worth it. We probe
// fields by HasMember + value.
bool hasField(const rapidjson::Value& v, const std::string& k) {
  return v.IsObject() && v.HasMember(k.c_str());
}

} // namespace

static void test_default_provider_emits_all_fields() {
  auto p = defaultProvider();
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/true);
  CHECK_EQ(req["model"].GetString(), std::string("test-model"));
  CHECK(hasField(req, "messages"));
  CHECK_EQ(req["messages"].Size(), 2u);
  // ONE request, two carriers: the tools catalog + tool_choice ship in BOTH
  // modes whenever sendTools allows and the array is non-empty.
  CHECK(hasField(req, "tools"));
  CHECK(nexus::getString(req, "tool_choice") == "auto");
  CHECK(hasField(req, "temperature"));
  CHECK(hasField(req, "top_p"));
  CHECK(!hasField(req, "top_k"));   // DEFAULT OFF (operator ruling 2026-10-20)
  CHECK(hasField(req, "max_tokens"));     // default param name
  CHECK(!hasField(req, "max_completion_tokens"));
  CHECK(!hasField(req, "presence_penalty"));   // DEFAULT OFF
  CHECK(!hasField(req, "frequency_penalty"));   // DEFAULT OFF
  CHECK(!hasField(req, "repetition_penalty")); // DEFAULT OFF
  // sendSeed defaults to false, so `seed` MUST NOT ship by default — even when
  // p.seed holds the conventional -1 "let server pick" sentinel. Providers
  // whose schema would reject seed need it gated off by default.
  CHECK(!hasField(req, "seed"));
  CHECK(hasField(req, "stream"));
  // The default mode is NATIVE: response_format (the schema carrier's one
  // extra field) is suppressed.
  CHECK(!hasField(req, "response_format"));
}

static void test_send_tool_choice_false_emits_none() {
  auto p = defaultProvider();
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/false);
  // sendToolChoice=false selects tool_choice "none"; the catalog still ships.
  CHECK(hasField(req, "tools"));
  CHECK(nexus::getString(req, "tool_choice") == "none");
}

static void test_no_tools_array_implies_no_tool_choice_field() {
  auto p = defaultProvider();
  rapidjson::Value noTools;  // null
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), noTools,
                                          rapidjson::Value{}, /*sendToolChoice=*/true);
  // tools/tool_choice are never emitted regardless of input shape.
  CHECK(!hasField(req, "tools"));
  CHECK(!hasField(req, "tool_choice"));
}

static void test_native_tools_ships_tools_and_drops_envelope() {
  auto p = defaultProvider();
  p.toolCallMode = nexus::ToolCallMode::native;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/true);
  // Industry-standard native path: the server structures tool_calls.
  CHECK(hasField(req, "tools"));
  CHECK(req["tools"].Size() == 1);
  CHECK(nexus::getString(req, "tool_choice") == "auto");
  // THE no-envelope rule: response_format is the manual-mode contract —
  // shipping it alongside native tools would force the model's prose
  // reply back through the JSON envelope the native path just removed.
  CHECK(!hasField(req, "response_format"));
}

static void test_native_tools_sendToolChoice_none() {
  auto p = defaultProvider();
  p.toolCallMode = nexus::ToolCallMode::native;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/false);
  CHECK(nexus::getString(req, "tool_choice") == "none");
}

static void test_native_without_tools_array_drops_envelope() {
  auto p = defaultProvider();
  p.toolCallMode = nexus::ToolCallMode::native;
  rapidjson::Value noTools;  // no ToolManager / a summary call
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), noTools,
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/true);
  CHECK(!hasField(req, "tools"));
  CHECK(!hasField(req, "tool_choice"));
  // The mode decides the carrier, not the presence of tools: a native-mode
  // request NEVER ships response_format (the reply is prose/native calls).
  CHECK(!hasField(req, "response_format"));
}

static void test_send_top_k_false_suppresses_top_k() {
  auto p = defaultProvider();
  p.sendTopK = false;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!hasField(req, "top_k"));
}

static void test_send_repetition_penalty_false_suppresses_field() {
  auto p = defaultProvider();
  p.sendRepetitionPenalty = false;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!hasField(req, "repetition_penalty"));
}

static void test_send_presence_penalty_false_suppresses_field() {
  auto p = defaultProvider();
  p.sendPresencePenalty = false;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!hasField(req, "presence_penalty"));
}

// frequency_penalty: OpenAI-standard numeric field (range -2..2 on most
// servers). GLM-5.2 accepts it; some OpenAI-compatible shims may reject it,
// so it's gated by `sendFrequencyPenalty` (default true). When enabled, the
// numeric value propagates verbatim — including fractional values.
static void test_send_frequency_penalty_false_suppresses_field() {
  auto p = defaultProvider();
  p.sendFrequencyPenalty = false;
  p.frequencyPenalty = 0.5f;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!hasField(req, "frequency_penalty"));
}

static void test_frequency_penalty_value_propagates() {
  auto p = defaultProvider();
  p.sendFrequencyPenalty = true;  // DEFAULT OFF — opt in for the value pin
  p.frequencyPenalty = 0.75f;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(hasField(req, "frequency_penalty"));
  // The knob is a double on the wire; the read-back round-trips exactly.
  CHECK_EQ(req["frequency_penalty"].GetDouble(), 0.75);
}

// seed is OpenAI-standard and GLM-5.2 supports it; some OpenAI-compatible
// shims reject it. Default: NEVER emit seed. When sendSeed=true AND seed>=0
// (the "let server pick" sentinel -1 still suppresses emission), emit it.
static void test_send_seed_true_with_seed_set_emits_field() {
  auto p = defaultProvider();
  p.sendSeed = true;
  p.seed = 42;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(hasField(req, "seed"));
  CHECK_EQ(req["seed"].GetInt(), 42);
}

static void test_send_seed_true_but_seed_neg1_suppresses_field() {
  auto p = defaultProvider();
  p.sendSeed = true;
  p.seed = -1; // conventional "let server pick" sentinel
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!hasField(req, "seed"));
}

static void test_max_tokens_param_completion_tokens() {
  auto p = defaultProvider();
  p.maxTokensParam = "max_completion_tokens";
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!hasField(req, "max_tokens"));
  CHECK(hasField(req, "max_completion_tokens"));
  CHECK_EQ(req["max_completion_tokens"].GetInt(), 8192);
}

static void test_max_tokens_param_output_tokens() {
  auto p = defaultProvider();
  p.maxTokensParam = "max_output_tokens";
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!hasField(req, "max_tokens"));
  CHECK(!hasField(req, "max_completion_tokens"));
  CHECK(hasField(req, "max_output_tokens"));
}

static void test_empty_max_tokens_param_falls_back_to_max_tokens() {
  auto p = defaultProvider();
  p.maxTokensParam = ""; // degenerate but defensive
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(hasField(req, "max_tokens"));
}

static void test_send_response_format_false_suppresses_field_even_when_provided() {
  auto p = schemaProvider();
  p.sendResponseFormat = false;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/false);
  CHECK(!hasField(req, "response_format"));
}

static void test_send_response_format_true_with_null_input_suppresses_field() {
  auto p = schemaProvider();
  p.sendResponseFormat = true;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!hasField(req, "response_format"));
}

// The SCHEMA carrier ships response_format AND the tools catalog: the model
// writes the same native assistant message the server would have structured,
// so it needs the same catalog the native carrier sends.
static void test_response_format_ships_when_tools_present() {
  auto p = schemaProvider();
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/true);
  // Both channels ship: the catalog AND the reply schema.
  CHECK(hasField(req, "tools"));
  CHECK(nexus::getString(req, "tool_choice") == "auto");
  CHECK(hasField(req, "response_format"));
}

// Same carrier with sendToolChoice=false: tool_choice "none", the schema
// still ships.
static void test_response_format_ships_when_tools_present_choice_none() {
  auto p = schemaProvider();
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/false);
  CHECK(hasField(req, "tools"));
  CHECK(nexus::getString(req, "tool_choice") == "none");
  CHECK(hasField(req, "response_format"));
}

// Plain-chat turn (no tools): response_format ships when configured. This is
// the follow-up / nudge contract under the schema carrier.
static void test_response_format_ships_when_no_tools_and_schema_active() {
  auto p = schemaProvider();
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/false);
  CHECK(!hasField(req, "tools"));
  CHECK(!hasField(req, "tool_choice"));
  CHECK(hasField(req, "response_format"));
}

// An empty `tools` array ships no catalog, but the reply schema still ships:
// it describes the reply shape whether or not tools exist.
static void test_response_format_ships_when_tools_array_is_empty() {
  auto p = schemaProvider();
  rapidjson::Value emptyTools(rapidjson::kArrayType);
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), emptyTools,
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/true);
  CHECK(!hasField(req, "tools"));
  CHECK(!hasField(req, "tool_choice"));
  CHECK(hasField(req, "response_format"));
}

// The schema carrier's response_format IS the native assistant-message
// schema (assistant_reply.h) — the builder passes it through untouched.
static void test_schema_mode_response_format_is_native_message_schema() {
  auto p = schemaProvider();
  rapidjson::Document rf;
  rf.SetObject();
  auto& a = rf.GetAllocator();
  rf.AddMember("type", nexus::makeString("json_schema", a), a);
  rapidjson::Value js(rapidjson::kObjectType);
  js.AddMember("name", nexus::makeString("default", a), a);
  rapidjson::Value sch;
  sch.CopyFrom(nexus::assistantMessageSchema(), a);
  js.AddMember("schema", sch, a);
  rf.AddMember("json_schema", js, a);
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                          rf, /*sendToolChoice=*/true);
  CHECK(hasField(req, "response_format"));
  const auto& got = req["response_format"]["json_schema"]["schema"];
  CHECK(nexus::serializeJson(got) ==
        nexus::serializeJson(nexus::assistantMessageSchema()));
  CHECK(got["properties"].HasMember("content"));
  CHECK(got["properties"].HasMember("tool_calls"));
  // The old private envelope is GONE from the reply schema.
  CHECK(!got["properties"].HasMember("messages"));
}

// send_tools=false in SCHEMA mode: no catalog, but the reply schema still
// ships (it describes the reply shape, not the tools).
static void test_send_tools_false_schema_mode_keeps_response_format() {
  auto p = schemaProvider();
  p.sendTools = false;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                          sampleResponseFormat(),
                                          /*sendToolChoice=*/true);
  CHECK(!hasField(req, "tools"));
  CHECK(!hasField(req, "tool_choice"));
  CHECK(hasField(req, "response_format"));
}

static void test_provider_model_propagates() {
  auto p = defaultProvider();
  p.model = "nim-llama-3-70b";
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK_EQ(req["model"].GetString(), std::string("nim-llama-3-70b"));
}

// `stream` ships true only when BOTH the call-site asks (stream param) and
// the provider gate allows (p.sendStream, default true). Streaming also
// carries stream_options.include_usage=true so SSE senders include a usage
// footer — without it the status bar gets no token count.
static void test_stream_follows_param_and_provider_gate() {
  auto p = defaultProvider();
  // wire-time default: no streaming requested -> false even though provider allows it
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                            rapidjson::Value{}, /*sendToolChoice=*/false,
                                            /*stream=*/false);
  CHECK_EQ(req["stream"].GetBool(), false);
  CHECK(!req.HasMember("stream_options"));
  // request it: gate allows (default true) -> true
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, /*sendToolChoice=*/false,
                                /*stream=*/true);
  CHECK_EQ(req["stream"].GetBool(), true);
  CHECK(req["stream_options"]["include_usage"].GetBool());
  // provider gate closed -> never streams even when requested
  p.sendStream = false;
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, /*sendToolChoice=*/false,
                                /*stream=*/true);
  CHECK_EQ(req["stream"].GetBool(), false);
  CHECK(!req.HasMember("stream_options"));
}

// send_tools=false is the escape hatch for a provider that 400s on the
// catalog: no tools, no tool_choice — in EITHER mode.
static void test_send_tools_false_suppresses_fields() {
  auto p = defaultProvider();
  p.sendTools = false;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                            sampleResponseFormat(),
                                            /*sendToolChoice=*/true);
  CHECK(!hasField(req, "tools"));
  CHECK(!hasField(req, "tool_choice"));
}

static void test_native_tools_on_emits_tools_and_auto_choice() {
  auto p = defaultProvider();
  p.toolCallMode = nexus::ToolCallMode::native;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                            sampleResponseFormat(),
                                            /*sendToolChoice=*/true);
  CHECK(hasField(req, "tools"));
  CHECK_EQ(req["tools"].Size(), 1u);
  CHECK_EQ(req["tools"][0]["type"].GetString(), std::string("function"));
  CHECK_EQ(req["tool_choice"].GetString(), std::string("auto"));
  // The envelope is DROPPED under native tools (superseded by
  // test_native_tools_ships_tools_and_drops_envelope — 2026-10-16 ruling:
  // no model-specific envelope machinery; prose is the final reply).
  CHECK(!hasField(req, "response_format"));
}

static void test_native_tools_choice_false_means_none() {
  auto p = defaultProvider();
  p.toolCallMode = nexus::ToolCallMode::native;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), sampleTools(),
                                            sampleResponseFormat(),
                                            /*sendToolChoice=*/false);
  CHECK_EQ(req["tool_choice"].GetString(), std::string("none"));
}

static void test_native_tools_empty_tools_array_emits_nothing() {
  auto p = defaultProvider();
  p.toolCallMode = nexus::ToolCallMode::native;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(),
                                            rapidjson::Value(rapidjson::kArrayType),
                                            sampleResponseFormat(),
                                            /*sendToolChoice=*/true);
  CHECK(!hasField(req, "tools"));
  CHECK(!hasField(req, "tool_choice"));
}

// Regression (2026-08-22 OpenRouter/Stealth 400): knobs stored as float32
// widened to double on serialization produced decimal artifacts like
// top_p=0.949999988079071, which the upstream rejected with HTTP 400
// "Provider returned error". Knobs are double now AND the wire serializer
// emits the shortest round-trip form (a 17-digit writer would render even a
// clean double 0.95 as "0.94999999999999996"). Assert on the exact wire
// string via serializeRequestBody — the artifact only appears at write time.
static void test_knob_serialization_has_no_float_artifacts() {
  auto p = defaultProvider();
  p.temperature = 0.95;
  p.topP = 0.95;
  p.frequencyPenalty = 1.0;
  p.repetitionPenalty = 0.8;
  // These knobs are DEFAULT OFF (operator ruling 2026-10-20: opencode ships
  // none of them for glm-5.3; sending by default was request noise). The
  // serialization pin still verifies precision — opt in for the test.
  p.sendFrequencyPenalty = true;
  p.sendRepetitionPenalty = true;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  // STRUCTURAL ✓ (the operator's absolute rule): PARSE the wire, read the
  // NUMBERS, compare by exact value equality ✓. The float-artifact class
  // FAILS the equality — a widened float32 (0.949999988079071) is a
  // DIFFERENT double than 0.95 ✓; a substring search over the wire proves
  // nothing and is GONE ✓.
  const std::string wire = nexus::serializeRequestBody(req);
  rapidjson::Document wd;
  CHECK(wd.Parse(wire.c_str()).HasParseError() == false);
  if (!wd.HasParseError()) {
    CHECK(wd.HasMember("temperature") && wd["temperature"].IsNumber());
    CHECK_EQ(wd["temperature"].GetDouble(), 0.95);
    CHECK(wd.HasMember("top_p") && wd["top_p"].IsNumber());
    CHECK_EQ(wd["top_p"].GetDouble(), 0.95);
    CHECK(wd.HasMember("repetition_penalty") &&
          wd["repetition_penalty"].IsNumber());
    CHECK_EQ(wd["repetition_penalty"].GetDouble(), 0.8);
  }
}

// Thinking-mode control (VERIFIED live on NIM 2026-09-08): DeepSeek streams
// reasoning_content ONLY when chat_template_kwargs.enable_thinking=true is
// shipped. Default ON — the field must ship {"enable_thinking": true} by
// default, and flip to false when disable_thinking is set.
static void test_disable_thinking_ships_chat_template_kwargs() {
  auto p = defaultProvider();
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(req.HasMember("chat_template_kwargs"));  // default ON
  CHECK_EQ(req["chat_template_kwargs"]["enable_thinking"].GetBool(), true);

  p.disableThinking = true;
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                              rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(req.HasMember("chat_template_kwargs"));
  CHECK(req["chat_template_kwargs"].IsObject());
  CHECK_EQ(req["chat_template_kwargs"]["enable_thinking"].GetBool(), false);

  p.disableThinking = false;
  p.enableThinking = false;
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                              rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!req.HasMember("chat_template_kwargs"));  // both off -> absent
}

// Reasoning knobs: reasoning_effort ships when set (free-form string). The
// budget ships at the WIRES PATH named by reasoningBudgetParam — "" = never
// send (a wrong field name is an instant 400 "Unsupported parameter",
// verified live against NIM glm-5.3); bare = flat top-level; dotted =
// nested (vLLM chat_template_kwargs pass-through).
/// Task 4 + the operator's ruling (2026-12-26): reasoning carriage is
/// UNIVERSAL — an assistant message's `reasoning_content` ALWAYS rides the
/// wire. There is NO per-provider knob: `reasoning_content` is part of the
/// assistant reply the provider emitted, so threading it back is accepted (or
/// harmlessly ignored) by the OpenAI-compatible shape — a provider does not
/// reject its own emitted shape. The wire-occupancy estimator counts it.
static void test_reasoning_content_always_rides() {
  auto msgs = sampleMessages();
  auto& a = msgs.GetAllocator();
  rapidjson::Value am(rapidjson::kObjectType);
  am.AddMember("role", nexus::makeString("assistant", a), a);
  am.AddMember("content", nexus::makeString("the answer", a), a);
  am.AddMember("reasoning_content", nexus::makeString("the thinking", a), a);
  msgs.PushBack(am, a);

  auto p = defaultProvider();
  rapidjson::Document req = nexus::buildRequestBody(
      p, msgs, rapidjson::Value{}, rapidjson::Value{}, /*sendToolChoice=*/false);
  bool rode = false;
  bool contentSurvives = false;
  for (const auto& m : req["messages"].GetArray())
    if (m.IsObject() && nexus::getString(m, "role") == "assistant") {
      if (nexus::getString(m, "reasoning_content") == "the thinking") rode = true;
      if (nexus::getString(m, "content") == "the answer") contentSurvives = true;
    }
  CHECK(rode);
  CHECK(contentSurvives);
}

static void test_reasoning_knobs() {
  auto p = defaultProvider();
  pid_t orig = 0; (void)orig;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                          rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!req.HasMember("reasoning_effort"));
  CHECK(!req.HasMember("reasoning_budget"));

  p.reasoningEffort = "high";
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, false);
  CHECK(nexus::getString(req, "reasoning_effort") == "high");

  // Budget with NO param: value alone must NOT emit any field. Clear the
  // thinking flags first — enableThinking defaults true and would create
  // chat_template_kwargs on its own, making the kwargs-absence CHECK below
  // fail for the wrong reason (it must isolate the budget emitter).
  p.enableThinking = false;
  p.disableThinking = false;
  p.reasoningBudgetTokens = 16384;
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, false);
  CHECK(!req.HasMember("reasoning_budget"));
  CHECK(!req.HasMember("chat_template_kwargs"));

  // Value + param but GATE OFF (default): models without budget support
  // must not see the field AT ALL (glm-5.3 400s on it, verified live).
  p.reasoningBudgetParam = "reasoning_budget";
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, false);
  CHECK(!req.HasMember("reasoning_budget"));

  // Flat path: bare name ships top-level (gate on).
  p.sendReasoningBudget = true;
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, false);
  CHECK(req["reasoning_budget"].GetInt64() == 16384);

  // Dotted path: nests without clobbering enable_thinking (which may have
  // created the parent first — the GLM case: budget + thinking on).
  p.reasoningBudgetParam = "chat_template_kwargs.thinking_budget";
  p.enableThinking = true;
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, false);
  CHECK(req["chat_template_kwargs"]["thinking_budget"].GetInt64() == 16384);
  CHECK(req["chat_template_kwargs"]["enable_thinking"].GetBool() == true);
}

// clearThinking (GLM-5.x model card: "In the chat template clear_thinking
// defaults to false; chat scenarios should pass clear_thinking=true
// explicitly"). Ships as chat_template_kwargs.clear_thinking alongside
// enable_thinking; must not clobber the sibling kwarg.
static void test_clear_thinking() {
  // OPT-IN ONLY (operator ruling 2026-10-30): clear_thinking is a GLM-5.x
  // chat-template flag, so the default gate is OFF — even with the value
  // flag set, nothing ships unless the provider opts in.
  auto p = defaultProvider();
  p.clearThinking = true;
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                            rapidjson::Value{}, false);
  CHECK(!req.HasMember("chat_template_kwargs") ||
        !req["chat_template_kwargs"].HasMember("clear_thinking"));

  // The gate ON + the value ON: the kwarg ships, and it does not clobber
  // the sibling enable_thinking.
  auto q = defaultProvider();
  q.clearThinking = true;
  q.sendClearThinking = true;
  req = nexus::buildRequestBody(q, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, false);
  CHECK(req["chat_template_kwargs"]["clear_thinking"].GetBool() == true);
  CHECK(req["chat_template_kwargs"].HasMember("enable_thinking"));

  // Default off: the GLM template default (false) applies server-side.
  auto r = defaultProvider();
  req = nexus::buildRequestBody(r, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, false);
  CHECK(!req.HasMember("chat_template_kwargs") ||
        !req["chat_template_kwargs"].HasMember("clear_thinking"));

  // Gate OFF (per-provider escape hatch): value set but nothing ships.
  r.clearThinking = true;
  r.sendClearThinking = false;
  req = nexus::buildRequestBody(r, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, false);
  CHECK(!req.HasMember("chat_template_kwargs") ||
        !req["chat_template_kwargs"].HasMember("clear_thinking"));
}

// The output-budget clamp (2026-10-30): max_tokens is the OUTPUT budget and
// the prompt rides on top of it. NIM rejects a request whose total exceeds
// the context window (HTTP 400 "context_length": limit=262144,
// actual=262324) — a config that set max_tokens equal to the window
// 400'd every turn.
static void test_output_budget_clamp() {
  // Fits: unchanged.
  CHECK_EQ(nexus::clampOutputBudget(65536, 262144, 62310), 65536);
  // Too big: clamped to window - prompt - margin.
  CHECK_EQ(nexus::clampOutputBudget(262144, 262144, 62310), 262144 - 62310 - 2048);
  // An unresolved window means "unknown" -> untouched (the caller warns).
  CHECK_EQ(nexus::clampOutputBudget(262144, 0, 62310), 262144);
  // The prompt alone already overflows -> untouched (clamping to zero would
  // be a lie about the budget).
  CHECK_EQ(nexus::clampOutputBudget(262144, 1000, 5000), 262144);
  // A non-positive budget is left alone.
  CHECK_EQ(nexus::clampOutputBudget(0, 262144, 100), 0);
}

// THE PROMPT ESTIMATE (2026-12-11): the clamp's prompt occupancy must be
// the request's REAL wire occupancy. The old estimate summed only the
// message `content` strings (+ the tools array), so it missed every
// assistant message's tool_calls arguments — the measured gap was 13% of
// the whole prompt (estimate 113,105 vs the provider's 127,756 for the same
// request), which is SIX TIMES the clamp's 2048-token margin. The clamp
// therefore granted an output budget ~12,500 tokens larger than the window
// allowed, and NIM rejects that with HTTP 400 "context_length".
static void test_wire_prompt_estimate() {
  // A transcript whose assistant messages carry tool_calls with big
  // arguments — the shape that hid from the content-only estimate.
  rapidjson::Document msgs;
  msgs.SetArray();
  auto& a = msgs.GetAllocator();
  {
    rapidjson::Value m(rapidjson::kObjectType);
    m.AddMember("role", nexus::makeString("system", a), a);
    m.AddMember("content", nexus::makeString("you are a coding agent", a), a);
    msgs.PushBack(m, a);
  }
  {
    rapidjson::Value m(rapidjson::kObjectType);
    m.AddMember("role", nexus::makeString("user", a), a);
    m.AddMember("content", nexus::makeString("run the tests", a), a);
    msgs.PushBack(m, a);
  }
  {
    rapidjson::Value m(rapidjson::kObjectType);
    m.AddMember("role", nexus::makeString("assistant", a), a);
    m.AddMember("content", nexus::makeString("", a), a);
    rapidjson::Value calls(rapidjson::kArrayType);
    rapidjson::Value call(rapidjson::kObjectType);
    call.AddMember("id", nexus::makeString("call-1", a), a);
    call.AddMember("type", nexus::makeString("function", a), a);
    rapidjson::Value fn(rapidjson::kObjectType);
    fn.AddMember("name", nexus::makeString("shell", a), a);
    // 40 KB of arguments: the payload the content-only estimate never saw.
    fn.AddMember("arguments",
                 nexus::makeString(std::string(40000, 'x'), a), a);
    call.AddMember("function", fn, a);
    calls.PushBack(call, a);
    m.AddMember("tool_calls", calls, a);
    msgs.PushBack(m, a);
  }
  nexus::Provider p = defaultProvider();
  rapidjson::Document req = nexus::buildRequestBody(
      p, msgs, sampleTools(), rapidjson::Value{}, true);
  const std::string body = nexus::serializeRequestBody(req);

  // The estimate is the wire occupancy.
  const int wire = nexus::estimateWirePromptTokens(body);
  CHECK_EQ(wire, static_cast<int>(body.size() / 4));

  // The OLD estimate: the message contents only.
  int contentOnly = 0;
  for (const auto& m : msgs.GetArray()) {
    if (m.IsObject() && m.HasMember("content") && m["content"].IsString())
      contentOnly += static_cast<int>(std::string(m["content"].GetString()).size() / 4);
  }
  // The gap is the tool_calls arguments — and it is FAR larger than the
  // clamp's margin, which is why the content-only estimate was not safe.
  CHECK(wire > contentOnly + 2000);
  CHECK(wire - contentOnly > 2000);

  // The clamp that follows from the wire estimate leaves the whole request
  // (prompt + output + margin) inside the window.
  const int window = 262144;
  const int budget = nexus::clampOutputBudget(262144, window, wire);
  CHECK(static_cast<long long>(wire) + budget + 2048 <= window);
  // The content-only estimate would have granted MORE than the window
  // allows — the defect this estimate closes.
  const int budgetOld = nexus::clampOutputBudget(262144, window, contentOnly);
  CHECK(budgetOld > budget);
}

// THINKING OFF ⇒ NO REASONING KNOBS (2026-11-18 — the live distiller).
// A provider with `disable_thinking: true` must NOT ship `reasoning_effort`
// NOR a reasoning budget: the two contradict each other ("reason as hard as
// you can" + "do not think"), and the distiller's provider block inherits
// the rotation-wide `reasoning_effort: "max"` unless the body suppresses it.
// LIVE EVIDENCE (2026-11-18, NIM): the thinking model needs ~78s to answer
// "OK" even with enable_thinking=false (and ~3m20s with reasoning on) — the
// distiller's 300s raw-call budget is barely enough, so the reason knobs must
// not survive a thinking-off provider. The bot's distill provider ships
// neither (qt-irc-test's build_request_body.cpp has no reasoning_effort at
// all).
static void test_disable_thinking_suppresses_reasoning_knobs() {
  auto p = defaultProvider();
  p.disableThinking = true;
  p.reasoningEffort = "max";
  p.sendReasoningBudget = true;
  p.reasoningBudgetTokens = 16384;
  p.reasoningBudgetParam = "reasoning_budget";
  rapidjson::Document req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                            rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(req.HasMember("chat_template_kwargs"));
  CHECK_EQ(req["chat_template_kwargs"]["enable_thinking"].GetBool(), false);
  CHECK(!req.HasMember("reasoning_effort"));
  CHECK(!req.HasMember("reasoning_budget"));
  // The DOTTED budget path must not leak either (it nests under
  // chat_template_kwargs — the same object enable_thinking created).
  p.reasoningBudgetParam = "chat_template_kwargs.thinking_budget";
  req = nexus::buildRequestBody(p, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK(!req["chat_template_kwargs"].HasMember("thinking_budget"));
  // REGRESSION GUARD: thinking ON keeps the knobs exactly as before — the
  // suppression is scoped to the thinking-off provider, not a global change.
  auto q = defaultProvider();
  q.reasoningEffort = "max";
  q.sendReasoningBudget = true;
  q.reasoningBudgetTokens = 16384;
  q.reasoningBudgetParam = "reasoning_budget";
  req = nexus::buildRequestBody(q, sampleMessages(), rapidjson::Value{},
                                rapidjson::Value{}, /*sendToolChoice=*/false);
  CHECK_EQ(req["reasoning_effort"].GetString(), std::string("max"));
  CHECK_EQ(req["reasoning_budget"].GetInt64(), 16384);
}

int main() {
  test_default_provider_emits_all_fields();
  test_send_tool_choice_false_emits_none();
  test_no_tools_array_implies_no_tool_choice_field();
  test_native_tools_ships_tools_and_drops_envelope();
  test_native_tools_sendToolChoice_none();
  test_native_without_tools_array_drops_envelope();
  test_send_top_k_false_suppresses_top_k();
  test_send_repetition_penalty_false_suppresses_field();
  test_send_presence_penalty_false_suppresses_field();
  test_send_frequency_penalty_false_suppresses_field();
  test_frequency_penalty_value_propagates();
  test_send_seed_true_with_seed_set_emits_field();
  test_send_seed_true_but_seed_neg1_suppresses_field();
  test_max_tokens_param_completion_tokens();
  test_max_tokens_param_output_tokens();
  test_empty_max_tokens_param_falls_back_to_max_tokens();
  test_send_response_format_false_suppresses_field_even_when_provided();
  test_send_response_format_true_with_null_input_suppresses_field();
  test_response_format_ships_when_tools_present();
  test_response_format_ships_when_tools_present_choice_none();
  test_response_format_ships_when_no_tools_and_schema_active();
  test_response_format_ships_when_tools_array_is_empty();
  test_schema_mode_response_format_is_native_message_schema();
  test_send_tools_false_schema_mode_keeps_response_format();
  test_provider_model_propagates();
  test_stream_follows_param_and_provider_gate();
  test_send_tools_false_suppresses_fields();
  test_native_tools_on_emits_tools_and_auto_choice();
  test_native_tools_choice_false_means_none();
  test_native_tools_empty_tools_array_emits_nothing();
  test_knob_serialization_has_no_float_artifacts();
  test_disable_thinking_ships_chat_template_kwargs();
  test_reasoning_knobs();
  test_reasoning_content_always_rides();
  test_clear_thinking();
  test_output_budget_clamp();
  test_wire_prompt_estimate();
  test_disable_thinking_suppresses_reasoning_knobs();

  if (g_failures == 0) {
    std::printf("ALL BUILD-REQUEST-BODY TESTS PASSED\n");
    return 0;
  }
  std::fprintf(stderr, "%d build-request-body test(s) FAILED\n", g_failures);
  return 1;
}
