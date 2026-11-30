/**
 * Unit tests for src/core/llama_envelope.h — the internal reply envelope.
 *
 * The envelope's shape is the contract between the engine and every
 * consumer (history, the UI's reply extraction, the session fold). It used
 * to be written by four independent producers in llama_client.cpp; this
 * pins the one writer that replaced them.
 */
#include "core/llama_envelope.h"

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

/// The shape every consumer parses: an object with a `messages` array and a
/// `tool_calls` array.
void test_shape() {
  const std::string env = nexus::envelopeOf("hello");
  Json::Value v;
  std::istringstream is(env);
  std::string errs;
  CHECK(Json::parseFromStream(Json::CharReaderBuilder(), is, &v, &errs));
  CHECK(v.isObject());
  CHECK(v.isMember("messages") && v["messages"].isArray());
  CHECK(v["messages"].size() == 1);
  CHECK(v["messages"][0]["message"].asString() == "hello");
  CHECK(v.isMember("tool_calls") && v["tool_calls"].isArray());
  CHECK(v["tool_calls"].empty());
}

/// Compact serialization — the wire format the engine has always shipped.
void test_compact() {
  const std::string env = nexus::envelopeOf("hello");
  CHECK(env.find('\n') == std::string::npos);
  CHECK(env.find("tool_calls") != std::string::npos);
}

/// An empty message is still a well-formed envelope (the error paths use it).
void test_empty_message() {
  const std::string env = nexus::envelopeOf("");
  Json::Value v;
  std::istringstream is(env);
  std::string errs;
  CHECK(Json::parseFromStream(Json::CharReaderBuilder(), is, &v, &errs));
  CHECK(v["messages"].size() == 1);
  CHECK(v["messages"][0]["message"].asString().empty());
}

/// A message carrying JSON-looking text stays a plain string — the envelope
/// never re-interprets its payload.
void test_message_is_verbatim() {
  const std::string raw = R"({"messages":[{"message":"x"}]})";
  const std::string env = nexus::envelopeOf(raw);
  Json::Value v;
  std::istringstream is(env);
  std::string errs;
  CHECK(Json::parseFromStream(Json::CharReaderBuilder(), is, &v, &errs));
  CHECK(v["messages"][0]["message"].asString() == raw);
}

}  // namespace

int main() {
  test_shape();
  test_compact();
  test_empty_message();
  test_message_is_verbatim();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED: %d assertion(s) in test_llama_envelope\n",
                 g_failures);
    return 1;
  }
  std::printf("PASS: test_llama_envelope (4 suites)\n");
  return 0;
}
