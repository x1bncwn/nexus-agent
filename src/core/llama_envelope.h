#ifndef NEXUS_LLAMA_ENVELOPE_H
#define NEXUS_LLAMA_ENVELOPE_H

#include <json/json.h>
#include <string>

namespace nexus {

/// The internal reply envelope: {"messages":[{"message":<text>}],"tool_calls":[]}.
/// One writer for every producer — the error envelope, the native prose
/// final, and the nudge's synth fallback — so the shape is defined once.
///
/// Serialized compactly (no indentation) to match the wire format the
/// engine has always shipped.
inline std::string envelopeOf(const std::string& message) {
  Json::Value env(Json::objectValue);
  env["messages"] = Json::Value(Json::arrayValue);
  Json::Value m(Json::objectValue);
  m["message"] = message;
  env["messages"].append(m);
  env["tool_calls"] = Json::Value(Json::arrayValue);
  Json::StreamWriterBuilder wb;
  wb["indentation"] = "";
  return Json::writeString(wb, env);
}

}  // namespace nexus

#endif  // NEXUS_LLAMA_ENVELOPE_H
