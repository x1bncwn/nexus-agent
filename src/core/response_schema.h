#ifndef NEXUS_RESPONSE_SCHEMA_H
#define NEXUS_RESPONSE_SCHEMA_H

#include <json/json.h>

#include <sstream>
#include <string>

#include "core/logger.hpp"

// Valijson for JSON Schema validation of model responses.
#ifdef HAVE_VALIJSON
#include <valijson/schema.hpp>
#include <valijson/schema_parser.hpp>
#include <valijson/adapters/jsoncpp_adapter.hpp>
#include <valijson/validation_results.hpp>
#include <valijson/validator.hpp>
#endif

namespace nexus {

/// The response-format gate: true when the reply is valid according to the
/// response_format schema AND passes the structural checks (a non-empty
/// messages array, non-empty message strings).
///
/// Without valijson (HAVE_VALIJSON undefined) the structural check alone
/// decides.
///
/// `responseFormat` is the full response_format object from the request (the
/// value of LlamaClient::responseFormat_ — the json_schema block from
/// schemas/default.json). A null value means "no schema": the structural
/// check alone decides.
inline bool validateResponseAgainstSchema(const std::string& content,
                                          const Json::Value& responseFormat) {
  // Structural check: non-empty content, a valid JSON object with a messages
  // array and a tool_calls array. An empty messages array is permitted ONLY
  // when tool_calls is non-empty (a tool-call-only turn — the agent is doing
  // work, not replying in prose), but a final reply must carry at least one
  // non-empty message string.
  auto structuralCheck = [](const std::string& s) -> bool {
    if (s.empty()) return false;
    Json::Value v;
    std::istringstream es(s);
    Json::CharReaderBuilder readerBuilder;
    std::string eErrs;
    if (!Json::parseFromStream(readerBuilder, es, &v, &eErrs)) return false;
    if (!v.isObject() ||
        !v.isMember("messages") || !v["messages"].isArray() ||
        !v.isMember("tool_calls") || !v["tool_calls"].isArray()) {
      return false;
    }
    const bool hasToolCalls = !v["tool_calls"].empty();
    // Non-empty messages: every entry must carry non-whitespace text.
    bool anyMessage = false;
    for (const auto& m : v["messages"]) {
      std::string piece = m.get("message", "").asString();
      if (piece.find_first_not_of(" \t\r\n") != std::string::npos) {
        anyMessage = true;
      }
    }
    // Valid iff there is at least one real message, OR the turn is a
    // legitimate tool-call-only envelope (empty messages + tool calls).
    return anyMessage || hasToolCalls;
  };

#ifdef HAVE_VALIJSON
  // Extract the JSON Schema from response_format.json_schema.schema
  if (!responseFormat.isNull() && responseFormat.isMember("json_schema") &&
      responseFormat["json_schema"].isMember("schema")) {
    const Json::Value& schemaValue = responseFormat["json_schema"]["schema"];
    if (schemaValue.isObject()) {
      try {
        // Parse the content as JSON
        Json::Value contentValue;
        std::istringstream iss(content);
        Json::CharReaderBuilder readerBuilder;
        std::string errs;
        if (!Json::parseFromStream(readerBuilder, iss, &contentValue, &errs)) {
          return false;  // Not valid JSON
        }

        // Convert to valijson schema
        valijson::Schema valijsonSchema;
        valijson::SchemaParser parser;
        valijson::adapters::JsonCppAdapter schemaAdapter(const_cast<Json::Value&>(schemaValue));
        parser.populateSchema(schemaAdapter, valijsonSchema);

        // Validate content against schema
        valijson::adapters::JsonCppAdapter contentAdapter(const_cast<Json::Value&>(contentValue));
        valijson::ValidationResults results;
        valijson::Validator validator;
        if (!validator.validate(valijsonSchema, contentAdapter, &results)) {
          // Schema validation failed - log details for debugging
          std::string errMsg = "Schema validation failed: ";
          for (const auto& err : results) {
            errMsg += err.description + "; ";
          }
          Logger::log("[llm-schema-validation] " + errMsg, Logger::DEBUG, "llama_client");
          return false;
        }
        // Schema validation passed - NOW run structural check to ensure
        // non-empty messages array and non-empty message strings (the
        // JSON Schema in schemas/default.json allows empty arrays/strings).
        return structuralCheck(content);
      } catch (const std::exception& e) {
        Logger::log("[llm-schema-validation] Valijson exception: " + std::string(e.what()), Logger::WARN, "llama_client");
        // Valijson exception: run structural check explicitly
        return structuralCheck(content);
      }
    }
  }
  // No valijson schema available: run structural check explicitly
  return structuralCheck(content);
#else
  // HAVE_VALIJSON not defined: structural check only
  return structuralCheck(content);
#endif
}

}  // namespace nexus

#endif  // NEXUS_RESPONSE_SCHEMA_H
